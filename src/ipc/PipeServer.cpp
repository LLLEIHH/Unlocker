#include "ipc/PipeServer.h"

#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "common/ErrorMap.h"
#include "common/Lang.h"
#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/FileOps.h"
#include "core/HandleScanner.h"
#include "core/LockBreaker.h"
#include "core/PathResolver.h"
#include "core/PolicyGuard.h"
#include "core/Privilege.h"
#include "core/RebootScheduler.h"

namespace ul {
namespace {

constexpr DWORD kIdleTimeoutMs = 5 * 60 * 1000;   // 空闲 5 分钟自退
constexpr DWORD kHelloTimeoutMs = 15000;

bool g_testMode = false;

bool IsValidPipeName(const std::wstring& name) {
    // 不允许裸跑 worker：管道名必须是本程序生成的形态，否则 Unlocker.exe --worker 就是个 LOLBin
    if (!IStartsWith(name, L"\\\\?\\pipe\\") && !IStartsWith(name, L"\\\\.\\pipe\\")) return false;
    const std::wstring lower = ToLower(name);
    const std::wstring prefix = L"unlocker.w.";
    const size_t pos = lower.find(prefix);
    if (pos == std::wstring::npos) return false;
    const std::wstring token = lower.substr(pos + prefix.size());
    if (token.size() < 32 || token.size() > 64) return false;
    for (wchar_t c : token) {
        const bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
        if (!hex) return false;
    }
    return true;
}

bool IsValidSidString(const std::wstring& sidStr) {
    if (sidStr.empty()) return false;
    PSID sid = nullptr;
    if (!ConvertStringSidToSidW(sidStr.c_str(), &sid) || !sid) return false;
    const bool ok = IsValidSid(sid) != FALSE;
    LocalFree(sid);
    return ok;
}

HANDLE CreateServerPipe(const std::wstring& name, const std::wstring& sddl, DWORD* err) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        if (err) *err = GetLastError();
        return INVALID_HANDLE_VALUE;
    }
    SECURITY_ATTRIBUTES sa{ sizeof(sa), sd, FALSE };

    // 帧协议自带 4 字节长度前缀，统一使用字节流模式避免消息模式 ERROR_MORE_DATA 风险
    HANDLE pipe = CreateNamedPipeW(
        name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS | PIPE_WAIT,
        1, 64 * 1024, 64 * 1024, 0, &sa);
    if (err) *err = (pipe == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
    LocalFree(sd);
    return pipe;
}

bool ConnectServer(HANDLE pipe, DWORD timeoutMs) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;

    BOOL ok = ConnectNamedPipe(pipe, &ov);
    DWORD e = ok ? ERROR_SUCCESS : GetLastError();
    if (!ok && e == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeoutMs) != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            DWORD dummy = 0;
            GetOverlappedResult(pipe, &ov, &dummy, TRUE);
            CloseHandle(ov.hEvent);
            SetLastError(ERROR_TIMEOUT);
            return false;
        }
        DWORD got = 0;
        ok = GetOverlappedResult(pipe, &ov, &got, FALSE);
        e = ok ? ERROR_SUCCESS : GetLastError();
    }
    CloseHandle(ov.hEvent);
    // ERROR_PIPE_CONNECTED 表示客户端已在等待，属于成功
    return ok || e == ERROR_PIPE_CONNECTED;
}

std::wstring QueryImagePath(HANDLE h) {
    wchar_t stackBuf[512];
    DWORD len = static_cast<DWORD>(std::size(stackBuf));
    if (QueryFullProcessImageNameW(h, 0, stackBuf, &len)) {
        return std::wstring(stackBuf, len);
    }
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        std::wstring heap(32768, L'\0');
        DWORD len2 = static_cast<DWORD>(heap.size());
        if (QueryFullProcessImageNameW(h, 0, heap.data(), &len2)) {
            heap.resize(len2);
            return heap;
        }
    }
    return {};
}

// 三重校验，缺一不可（4.10.3(2)），使用同一进程句柄完成映像与创建时间核对
bool VerifyClient(HANDLE pipe, const WorkerContext& ctx, unsigned long long workerStart,
                  std::wstring* why) {
    if (g_testMode) return true;

    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &clientPid)) {
        if (why) *why = L"无法获取客户端 PID";
        return false;
    }

    // a. PID 必须等于启动参数里的 --parent-pid
    if (clientPid != ctx.expectedUiPid) {
        if (why) *why = L"客户端 PID 与 --parent-pid 不一致";
        return false;
    }

    // b & c. 同一句柄查询映像路径与创建时间，防 PID 复用竞态且失败一律从严拒绝
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid);
    if (!h) {
        if (why) *why = L"无法打开客户端进程";
        return false;
    }
    const std::wstring clientImage = QueryImagePath(h);
    FILETIME ct{}, et{}, kt{}, ut{};
    const bool gotTimes = GetProcessTimes(h, &ct, &et, &kt, &ut) != FALSE;
    CloseHandle(h);

    const std::wstring selfImage = PathResolver::SelfExePath();
    if (clientImage.empty() || !IEquals(PathResolver::Normalize(clientImage),
                                        PathResolver::Normalize(selfImage))) {
        if (why) *why = L"客户端映像路径不是本程序";
        return false;
    }

    if (!gotTimes) {
        if (why) *why = L"无法获取客户端创建时间";
        return false;
    }
    const unsigned long long clientStart =
        (static_cast<unsigned long long>(ct.dwHighDateTime) << 32) | ct.dwLowDateTime;
    if (clientStart >= workerStart) {
        if (why) *why = L"客户端创建时间晚于 worker（疑似 PID 复用）";
        return false;
    }
    return true;
}

std::wstring BuildSddl(const WorkerContext& ctx, std::wstring* err) {
    std::wstring uiSid = UserSidStringOfProcess(ctx.expectedUiPid);
    if (uiSid.empty() && IsValidSidString(ctx.uiUserSid)) {
        uiSid = ctx.uiUserSid;   // 仅在校验为合法 SID 格式时才兜底采用
    }

    std::wstring selfSid = CurrentUserSidString();
    if (!IsValidSidString(uiSid) || !IsValidSidString(selfSid)) {
        if (err) *err = L"无法读取合法用户 SID（UI 或 worker 令牌不可用）";
        return {};
    }

    // 跨用户提权（标准用户输入管理员凭据）时 worker 跑在管理员账户，
    // 只放行自己会让标准用户的 UI 连不上 —— 必须同时放行 UI 侧 SID。
    std::wstring sddl = L"D:(A;;GA;;;" + uiSid + L")";
    if (!IEquals(uiSid, selfSid)) sddl += L"(A;;GA;;;" + selfSid + L")";
    // SACL：把对象标签压到 Medium。少了这条，中完整性 UI 连不上高完整性 worker。
    sddl += L"S:(ML;;NW;;;ME)";
    return sddl;
}

bool ShowConfirmDialog(const ConfirmRequest& req) {
    std::wstring text;
    text += L"此操作需要管理员权限的再次确认。\r\n\r\n";
    text += L"命中规则：" + req.rule + L"\r\n";
    text += L"原因：" + req.reason + L"\r\n\r\n";
    text += L"将影响 " + std::to_wstring(req.paths.size()) + L" 个对象：\r\n";
    const size_t shown = std::min<size_t>(req.paths.size(), 8);
    for (size_t i = 0; i < shown; ++i) text += L"  " + req.paths[i] + L"\r\n";
    if (req.paths.size() > shown) {
        text += L"  …以及另外 " + std::to_wstring(req.paths.size() - shown) + L" 个\r\n";
    }
    text += L"\r\n确认继续吗？";

    const int r = MessageBoxW(nullptr, text.c_str(), L"Unlocker · 需要确认",
                              MB_YESNO | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND | MB_DEFBUTTON2);
    return r == IDYES;
}

int MapExitCode(const BatchResult& batch) {
    if (batch.failCount == 0 && batch.skipCount == 0) {
        return batch.anyReboot ? kExitRebootRequired : kExitOk;
    }
    for (const auto& it : batch.items) {
        if (it.policyDenied) return kExitPolicyDenied;
    }
    for (const auto& it : batch.items) {
        if (it.needConfirm) return kExitNeedConfirm;
    }
    if (batch.okCount == 0 && batch.items.empty()) return kExitNoOwner;
    if (batch.skipCount > 0) return kExitNeedConfirm;
    return kExitUnlockFailed;
}

json::Value BatchToJson(uint64_t id, const BatchResult& batch, int exitCode) {
    json::Value root = json::Value::MakeObject();
    root.Set("id", json::Value::MakeNumber(static_cast<double>(id)));
    root.Set("ok", json::Value::MakeBool(batch.failCount == 0 && batch.skipCount == 0));
    root.Set("code", json::Value::MakeNumber(exitCode));
    root.Set("okCount", json::Value::MakeNumber(batch.okCount));
    root.Set("failCount", json::Value::MakeNumber(batch.failCount));
    root.Set("skipCount", json::Value::MakeNumber(batch.skipCount));
    root.Set("needConfirm", json::Value::MakeBool(batch.needConfirm));
    root.Set("reboot", json::Value::MakeBool(batch.anyReboot));

    json::Value results = json::Value::MakeArray();
    for (const auto& it : batch.items) results.arr.push_back(proto::ItemResultToJson(it));
    root.Set("results", std::move(results));
    return root;
}

struct SessionState {
    HANDLE            pipe = INVALID_HANDLE_VALUE;
    std::mutex        writeMu;
    std::atomic<bool> cancel{false};
    std::atomic<bool> disconnected{false};

    bool Send(const std::string& payload) {
        std::lock_guard<std::mutex> lk(writeMu);
        if (disconnected.load(std::memory_order_acquire)) return false;
        const bool ok = WriteFrame(pipe, payload);
        if (!ok) disconnected.store(true, std::memory_order_release);
        return ok;
    }
};

// 在长耗时写操作或等待确认弹窗期间每 10 秒发送一次保活进度帧，防止客户端误超时
class HeartbeatGuard {
public:
    HeartbeatGuard(SessionState* sess, uint64_t reqId, std::wstring stage)
        : sess_(sess), reqId_(reqId), stage_(std::move(stage)) {
        th_ = std::thread([this] {
            std::unique_lock<std::mutex> lk(mu_);
            while (!stop_) {
                if (cv_.wait_for(lk, std::chrono::seconds(10), [this] { return stop_; })) break;
                lk.unlock();
                if (!sess_->Send(json::Dump(proto::ProgressEvent(reqId_, 0, 0, stage_)))) {
                    return;
                }
                lk.lock();
            }
        });
    }
    ~HeartbeatGuard() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
    }
private:
    SessionState*           sess_;
    uint64_t                reqId_;
    std::wstring            stage_;
    std::mutex              mu_;
    std::condition_variable cv_;
    bool                    stop_ = false;
    std::thread             th_;
};

void HandleScan(SessionState* sess, const IpcRequest& req, const WorkerContext& ctx) {
    json::Value results = json::Value::MakeArray();
    const int total = static_cast<int>(req.items.size());

    sess->Send(json::Dump(proto::ProgressEvent(req.id, 0, total, L"扫描占用进程")));

    // 批量一次枚举句柄表匹配全部路径，大幅降低深扫耗时
    const bool elevated = IsElevated();
    auto reports = HandleScanner::ScanBatch(
        req.items, ScanOptions{ elevated, true },
        [&](const std::wstring& stage, int cur, int tot) {
            sess->Send(json::Dump(proto::ProgressEvent(req.id, cur, tot ? tot : total, stage)));
        },
        &sess->cancel);

    for (size_t i = 0; i < req.items.size() && i < reports.size(); ++i) {
        if (sess->cancel.load(std::memory_order_acquire)) break;
        PolicyResult pol = PolicyGuard::Evaluate(req.items[i]);
        json::Value item = proto::ReportToJson(reports[i]);
        item.Set("verdict", json::Value::MakeNumber(static_cast<int>(pol.verdict)));
        item.Set("rule", json::Value::MakeString(Utf16ToUtf8(PolicyGuard::RuleName(pol.ruleId))));
        item.Set("reason", json::Value::MakeString(Utf16ToUtf8(pol.reason)));
        item.Set("canonical", json::Value::MakeString(Utf16ToUtf8(pol.canonical)));
        results.arr.push_back(std::move(item));
    }

    json::Value root = json::Value::MakeObject();
    root.Set("id", json::Value::MakeNumber(static_cast<double>(req.id)));
    root.Set("ok", json::Value::MakeBool(true));
    root.Set("evt", json::Value::MakeString("scan"));
    root.Set("results", std::move(results));
    root.Set("quiet", json::Value::MakeBool(ctx.quiet));
    sess->Send(json::Dump(root));
}

void HandleFileOp(SessionState* sess, const IpcRequest& req, const WorkerContext& ctx) {
    ApplyOptions opts;
    opts.force       = req.force;
    opts.allowReboot = req.reboot || req.op == IpcOp::Reboot;
    opts.quiet       = ctx.quiet || req.quiet;
    opts.elevated    = IsElevated();
    opts.caller      = req.caller.empty() ? std::wstring(L"worker") : Utf8ToUtf16(req.caller);

    ConfirmFn confirm;
    if (!opts.quiet) {
        confirm = [sess](const ConfirmRequest& cr) -> bool {
            if (sess->disconnected.load(std::memory_order_acquire) ||
                sess->cancel.load(std::memory_order_acquire)) {
                return false;
            }
            const bool yes = ShowConfirmDialog(cr);
            // 若弹窗期间客户端已断开或取消，不得继续执行破坏性操作
            if (sess->disconnected.load(std::memory_order_acquire) ||
                sess->cancel.load(std::memory_order_acquire)) {
                return false;
            }
            return yes;
        };
    }

    BatchResult batch;
    {
        HeartbeatGuard hb(sess, req.id, L"执行文件操作");
        switch (req.op) {
            case IpcOp::Scan:
                break;
            case IpcOp::Unlock:
                batch = FileOps::Unlock(req.items, opts, confirm);
                break;
            case IpcOp::Delete:
            case IpcOp::Reboot:
                batch = FileOps::Delete(req.items, opts, confirm);
                break;
            case IpcOp::Rename: {
                if (req.items.empty()) break;
                batch = FileOps::Rename(req.items.front(), req.arg, opts, confirm);
                break;
            }
            case IpcOp::Move:
                batch = FileOps::Move(req.items, req.arg, opts, confirm);
                break;
            case IpcOp::Copy:
                batch = FileOps::Copy(req.items, req.arg, opts, confirm);
                break;
            default:
                break;
        }
    }

    const int code = MapExitCode(batch);
    sess->Send(json::Dump(BatchToJson(req.id, batch, code)));

    for (const auto& it : batch.items) {
        if (!it.ok && !it.skipped) {
            LogE(L"操作失败 " + it.path + L"：" + it.message);
        }
    }
}

void HandleKill(SessionState* sess, const IpcRequest& req, const WorkerContext& ctx) {
    const std::wstring caller = req.caller.empty() ? std::wstring(L"worker") : Utf8ToUtf16(req.caller);
    const bool quiet = ctx.quiet || req.quiet;

    BatchResult batch;
    ItemResult it;
    it.path = !req.expectedImage.empty() ? req.expectedImage : (L"PID " + std::to_wstring(req.pid));

    auto finish = [&]() {
        batch.items.push_back(std::move(it));
        const int code = MapExitCode(batch);
        sess->Send(json::Dump(BatchToJson(req.id, batch, code)));
    };

    if (PolicyGuard::FailClosed()) {
        it.skipped = true;
        it.policyDenied = true;
        it.rule = L"FAIL-CLOSED";
        it.message = L"规则表自检失败：已进入保护模式，拒绝终止任何进程。";
        batch.skipCount = 1;
        LogAudit(L"DENY", it.rule, it.path, it.path, L"KillProcess", caller);
        finish();
        return;
    }

    if (req.pid == 0 || req.pid == 4 || req.pid == GetCurrentProcessId() || req.pid == ctx.expectedUiPid) {
        it.skipped = true;
        it.policyDenied = true;
        it.rule = (req.pid == 0 || req.pid == 4) ? L"SYSTEM-PROC" : L"BL-014";
        it.message = (req.pid == 0 || req.pid == 4) ? L"不能结束内核系统进程。" : L"不能结束本程序自身或界面进程。";
        batch.skipCount = 1;
        LogAudit(L"DENY", it.rule, it.path, it.path, L"KillProcess", caller);
        finish();
        return;
    }

    {
        HeartbeatGuard hb(sess, req.id, L"终止占用进程");
        KillCheckResult chk = LockBreaker::InspectProcessForKill(req.pid, req.expectedImage);
        if (!chk.fullPath.empty()) it.path = chk.fullPath;

        if (!chk.allowed) {
            if (chk.policyDenied) {
                it.skipped = true;
                it.policyDenied = true;
                it.rule = chk.rule;
                it.message = chk.message;
                batch.skipCount = 1;
                LogAudit(L"DENY", it.rule, it.path, it.path, L"KillProcess", caller);
            } else {
                it.ok = false;
                it.code = chk.mismatch ? ERROR_INVALID_PARAMETER : ERROR_ACCESS_DENIED;
                it.message = chk.message;
                batch.failCount = 1;
            }
            finish();
            return;
        }

        const std::wstring procLabel = chk.name + L" (PID " + std::to_wstring(req.pid) + L")";
        it.owners.push_back(procLabel);

        // 单进程终止始终走 worker 端权威二次确认（不可关闭），--quiet 下直接返回 NeedConfirm
        if (quiet) {
            it.skipped = true;
            it.needConfirm = true;
            it.rule = chk.highRiskProc ? L"HIGH-RISK-PROC" : L"KILL-PROC";
            it.message = L"终止进程需要用户确认（--quiet 模式已跳过）。";
            batch.skipCount = 1;
            batch.needConfirm = true;
            finish();
            return;
        }

        ConfirmRequest cr;
        cr.op = L"kill";
        cr.rule = chk.highRiskProc ? L"HIGH-RISK-PROC" : L"KILL-PROC";
        cr.reason = chk.highRiskProc ? T(Str::KillHighRiskWarning) : T(Str::KillConfirmReason);
        cr.paths.push_back(procLabel + L" — " + chk.fullPath);
        const size_t maxCtx = std::min<size_t>(req.items.size(), 4);
        for (size_t i = 0; i < maxCtx; ++i) {
            cr.paths.push_back(L"[占用] " + req.items[i]);
        }

        bool confirmed = false;
        if (!sess->disconnected.load(std::memory_order_acquire) &&
            !sess->cancel.load(std::memory_order_acquire)) {
            confirmed = ShowConfirmDialog(cr);
            if (sess->disconnected.load(std::memory_order_acquire) ||
                sess->cancel.load(std::memory_order_acquire)) {
                confirmed = false;
            }
        }
        if (!confirmed) {
            it.skipped = true;
            it.needConfirm = true;
            it.rule = cr.rule;
            it.message = T(Str::DlgKillCancelled);
            batch.skipCount = 1;
            batch.needConfirm = true;
            LogAudit(L"CANCEL", cr.rule, chk.fullPath, chk.fullPath, L"KillProcess", caller);
            finish();
            return;
        }

        std::wstring msg;
        bool polDenied = false;
        const bool ok = LockBreaker::KillProcessVerified(req.pid, chk.fullPath, true, &msg, &polDenied);
        it.level = 4;
        it.message = msg;
        if (ok) {
            it.ok = true;
            batch.okCount = 1;
        } else if (polDenied) {
            it.skipped = true;
            it.policyDenied = true;
            it.rule = L"POLICY-DENY";
            batch.skipCount = 1;
        } else {
            it.ok = false;
            it.code = ERROR_ACCESS_DENIED;
            batch.failCount = 1;
            LogE(L"终止进程失败 " + procLabel + L"：" + msg);
        }
    }
    finish();
}

}  // namespace

void PipeServer::SetTestMode(bool on) { g_testMode = on; }

int PipeServer::Run(const WorkerContext& ctx) {
    if (!IsValidPipeName(ctx.pipeName) || ctx.expectedUiPid == 0) {
        LogE(L"worker 参数非法：缺少 --pipe 或 --parent-pid（拒绝进入交互模式）");
        return 2;
    }

    unsigned long long workerStart = 0;
    GetProcessCreationTime(GetCurrentProcessId(), &workerStart);

    std::wstring sddlErr;
    const std::wstring sddl = BuildSddl(ctx, &sddlErr);
    if (sddl.empty()) {
        LogE(L"构建管道 SDDL 失败：" + sddlErr);
        return 3;
    }

    DWORD createErr = 0;
    HANDLE pipe = CreateServerPipe(ctx.pipeName, sddl, &createErr);
    if (pipe == INVALID_HANDLE_VALUE) {
        LogE(L"创建命名管道失败：" + ErrorWithCode(createErr));
        return 3;
    }
    LogI(L"worker 已就绪，管道 " + MaskSecret(ctx.pipeName) + L"，等待 UI 连接");

    if (!ConnectServer(pipe, 60000)) {
        LogE(L"60 秒内没有客户端连接，worker 退出");
        CloseHandle(pipe);
        return 3;
    }

    std::wstring why;
    if (!VerifyClient(pipe, ctx, workerStart, &why)) {
        LogE(L"客户端身份校验失败，断连：" + why);
        CloseHandle(pipe);
        return 3;
    }

    // 首帧必须是 hello（不是 ping）
    std::string frame;
    if (!ReadFrame(pipe, &frame, kHelloTimeoutMs)) {
        LogE(L"握手超时：第一帧不是 hello");
        CloseHandle(pipe);
        return 3;
    }
    IpcRequest hello;
    std::string jerr;
    if (!DecodeRequest(frame, &hello, &jerr) || hello.op != IpcOp::Hello) {
        LogE(L"首帧不是 hello，断连");
        CloseHandle(pipe);
        return 3;
    }
    json::Value hv;
    if (!json::Parse(frame, &hv, nullptr)) {
        CloseHandle(pipe);
        return 3;
    }
    const int ver = static_cast<int>(hv.GetNumber("ver", -1));
    if (ver != kProtocolVersion) {
        json::Value err = proto::ErrorResponse(hello.id, kExitUnlockFailed,
            L"执行组件版本不一致（协议 v" + std::to_wstring(ver) + L"，期望 v" +
            std::to_wstring(kProtocolVersion) + L"），请重启程序。");
        WriteFrame(pipe, json::Dump(err));
        LogE(L"协议版本不匹配：" + std::to_wstring(ver));
        CloseHandle(pipe);
        return 3;
    }
    {
        json::Value ack = json::Value::MakeObject();
        ack.Set("id", json::Value::MakeNumber(static_cast<double>(hello.id)));
        ack.Set("ok", json::Value::MakeBool(true));
        ack.Set("ver", json::Value::MakeNumber(kProtocolVersion));
        WriteFrame(pipe, json::Dump(ack));
    }
    LogI(L"握手完成，协议版本 " + std::to_wstring(kProtocolVersion));

    SessionState sess;
    sess.pipe = pipe;

    // 独立执行线程：主读帧线程在任务运行期间仍可实时收到 IpcOp::Cancel 与断连事件
    std::thread execThread;
    auto joinExec = [&execThread]() {
        if (execThread.joinable()) execThread.join();
    };

    int exitCode = 0;
    for (;;) {
        frame.clear();
        if (!ReadFrame(pipe, &frame, kIdleTimeoutMs)) {
            const DWORD e = GetLastError();
            sess.disconnected.store(true, std::memory_order_release);
            sess.cancel.store(true, std::memory_order_release);
            if (e == ERROR_TIMEOUT) {
                LogI(L"空闲超过 5 分钟，worker 自行退出");
            } else {
                LogI(L"管道读失败，worker 退出：" + ErrorWithCode(e));
            }
            break;
        }

        IpcRequest req;
        if (!DecodeRequest(frame, &req, &jerr)) {
            LogE(L"请求解析失败：" + Utf8ToUtf16(jerr));
            sess.Send(json::Dump(proto::ErrorResponse(0, kExitBadArgs, L"请求格式非法")));
            break;
        }
        if (req.op == IpcOp::Invalid) {
            // 未知 op 一律拒绝并断连，不存在 exec 类入口
            LogE(L"未知 op，拒绝并断连");
            sess.Send(json::Dump(proto::ErrorResponse(req.id, kExitBadArgs, L"未知操作")));
            break;
        }

        if (req.op == IpcOp::Cancel) {
            sess.cancel.store(true, std::memory_order_release);
            sess.Send(json::Dump(proto::ErrorResponse(req.id, kExitOk, L"已请求取消")));
            continue;
        }

        if (req.op == IpcOp::Shutdown) {
            sess.cancel.store(true, std::memory_order_release);
            joinExec();
            json::Value ack = json::Value::MakeObject();
            ack.Set("id", json::Value::MakeNumber(static_cast<double>(req.id)));
            ack.Set("ok", json::Value::MakeBool(true));
            sess.Send(json::Dump(ack));
            CloseHandle(pipe);
            return 0;
        }

        // 等待上一条常规任务完成后再派发新任务
        joinExec();
        sess.cancel.store(false, std::memory_order_release);

        LogI(L"收到请求 op=" + Utf8ToUtf16(OpName(req.op)) + L" items=" +
             std::to_wstring(req.items.size()));

        switch (req.op) {
            case IpcOp::Hello:
            case IpcOp::Ping: {
                json::Value ack = json::Value::MakeObject();
                ack.Set("id", json::Value::MakeNumber(static_cast<double>(req.id)));
                ack.Set("ok", json::Value::MakeBool(true));
                ack.Set("ver", json::Value::MakeNumber(kProtocolVersion));
                ack.Set("evt", json::Value::MakeString("pong"));
                sess.Send(json::Dump(ack));
                break;
            }
            case IpcOp::Scan:
                execThread = std::thread([&sess, req, ctx] { HandleScan(&sess, req, ctx); });
                break;
            case IpcOp::Unlock:
            case IpcOp::Delete:
            case IpcOp::Rename:
            case IpcOp::Move:
            case IpcOp::Copy:
            case IpcOp::Reboot:
                execThread = std::thread([&sess, req, ctx] { HandleFileOp(&sess, req, ctx); });
                break;
            case IpcOp::Kill:
                execThread = std::thread([&sess, req, ctx] { HandleKill(&sess, req, ctx); });
                break;
            default:
                sess.Send(json::Dump(proto::ErrorResponse(req.id, kExitBadArgs, L"不支持的操作")));
                break;
        }
    }

    joinExec();
    CloseHandle(pipe);
    return exitCode;
}

}  // namespace ul
