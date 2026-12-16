#include "ipc/PipeClient.h"

#include <bcrypt.h>
#include <shellapi.h>
#include <cstdlib>
#include <cstdio>

#include "common/ErrorMap.h"
#include "common/Lang.h"
#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/PathResolver.h"
#include "core/Privilege.h"

namespace ul {
namespace {

std::wstring RandomHex(size_t chars) {
    static const wchar_t* kHex = L"0123456789abcdef";
    std::wstring out;
    out.reserve(chars);

    unsigned char raw[32]{};
    if (BCryptGenRandom(nullptr, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        // 极端情况下退回时间/计数器混合值：令牌只降低可见性，不当保密用
        const unsigned long long mix = GetTickCount64() ^ (static_cast<unsigned long long>(GetCurrentProcessId()) << 32);
        for (size_t i = 0; i < sizeof(raw); ++i) raw[i] = static_cast<unsigned char>((mix >> ((i % 8) * 8)) & 0xFF) ^ static_cast<unsigned char>(i * 37);
    }
    for (size_t i = 0; i < chars; ++i) {
        const unsigned char b = raw[(i / 2) % sizeof(raw)];
        out.push_back(kHex[(i % 2 == 0) ? (b & 0xF) : ((b >> 4) & 0xF)]);
    }
    return out;
}

}  // namespace

PipeClient::~PipeClient() { Cleanup(); }

std::wstring PipeClient::SelfExePath() { return PathResolver::SelfExePath(); }

std::wstring PipeClient::MakePipeName() {
    // 令牌嵌进管道名（128 位随机）；命令行里只出现这一处，日志里打码
    return L"\\\\.\\pipe\\Unlocker.W." + RandomHex(32);
}

HANDLE PipeClient::PipeHandle() const {
    std::lock_guard<std::mutex> lk(pipeMutex_);
    return pipe_;
}

bool PipeClient::Connected() const {
    std::lock_guard<std::mutex> lk(pipeMutex_);
    return pipe_ != nullptr && hello_;
}

void PipeClient::Cleanup() {
    {
        std::lock_guard<std::mutex> lk(pipeMutex_);
        if (pipe_) {
            CloseHandle(pipe_);
            pipe_ = nullptr;
        }
        if (proc_) {
            CloseHandle(proc_);
            proc_ = nullptr;
        }
        hello_ = false;
    }
    pipeName_.clear();
}

bool PipeClient::WorkerAlive() const {
    std::lock_guard<std::mutex> lk(pipeMutex_);
    if (!proc_) return false;
    return WaitForSingleObject(proc_, 0) == WAIT_TIMEOUT;
}

bool PipeClient::ReadyAndAlive() const {
    std::lock_guard<std::mutex> lk(pipeMutex_);
    if (!pipe_ || !hello_ || !proc_) return false;
    return WaitForSingleObject(proc_, 0) == WAIT_TIMEOUT;
}

DWORD PipeClient::WorkerPid() const {
    std::lock_guard<std::mutex> lk(pipeMutex_);
    return proc_ ? GetProcessId(proc_) : 0;
}

void PipeClient::Stop() {
    HANDLE h = nullptr;
    bool ready = false;
    {
        std::lock_guard<std::mutex> lk(pipeMutex_);
        h = pipe_;
        ready = (pipe_ != nullptr && hello_);
    }
    if (ready && h) {
        IpcRequest req;
        req.id = nextId_++;
        req.op = IpcOp::Shutdown;
        WriteFrame(h, EncodeRequest(req), 3000);
    }
    Cleanup();
}

void PipeClient::CancelActiveIo() {
    // 先置位 stopRequested_ 再加锁取消管道 I/O：与 Connect() 中「加锁检 stopRequested_ 再赋值 pipe_」
    // 形成严格顺序，杜绝关闭窗口与异步建连之间的竞态空窗。
    stopRequested_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lk(pipeMutex_);
    if (pipe_) CancelIoEx(pipe_, nullptr);
}

bool PipeClient::Connect(std::wstring* err) {
    // worker 启动 + UAC 确认需要时间；5 秒内连不上就杀掉重来（4.10.5）
    const ULONGLONG deadline = GetTickCount64() + 5000;
    DWORD lastErr = 0;
    while (GetTickCount64() < deadline) {
        if (stopRequested_.load(std::memory_order_acquire)) {
            if (err) *err = L"操作已取消";
            return false;
        }
        if (WaitNamedPipeW(pipeName_.c_str(), 250)) {
            if (stopRequested_.load(std::memory_order_acquire)) {
                if (err) *err = L"操作已取消";
                return false;
            }
            HANDLE h = CreateFileW(pipeName_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                // 协议已自带 4 字节长度前缀帧，统一使用字节流模式（无 ERROR_MORE_DATA 风险）
                DWORD mode = PIPE_READMODE_BYTE;
                SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
                {
                    std::lock_guard<std::mutex> lk(pipeMutex_);
                    if (stopRequested_.load(std::memory_order_acquire)) {
                        CloseHandle(h);
                        if (err) *err = L"操作已取消";
                        return false;
                    }
                    pipe_ = h;
                }
                return true;
            }
            lastErr = GetLastError();
        } else {
            lastErr = GetLastError();
        }
        {
            std::lock_guard<std::mutex> lk(pipeMutex_);
            if (proc_ && WaitForSingleObject(proc_, 0) == WAIT_OBJECT_0) {
                if (err) *err = L"执行组件启动后立即退出";
                return false;
            }
        }
        Sleep(100);
    }
    if (err) *err = L"执行组件启动失败（5 秒内未连上管道）：" + ErrorWithCode(lastErr);
    return false;
}

bool PipeClient::EnsureStarted(std::wstring* err) {
    if (stopRequested_.load(std::memory_order_acquire)) {
        if (err) *err = L"操作已取消";
        return false;
    }
    // 空闲 5 分钟后 worker 会自行退出：必须校验 WorkerAlive()，否则下次请求必撞 BROKEN_PIPE
    if (ReadyAndAlive()) return true;

    // 旧 worker 残留（例如升级后 exe 变过）：先关掉再重拉，不要直接报错给用户
    if (PipeHandle() || WorkerPid() != 0) {
        Stop();
        Sleep(100);
    }

    pipeName_ = MakePipeName();

    const std::wstring self = SelfExePath();
    if (self.empty()) {
        if (err) *err = L"无法获取自身路径";
        return false;
    }
    const std::wstring uiSid = CurrentUserSidString();

    std::wstring params = L"--worker --pipe=\"" + pipeName_ + L"\" --parent-pid=" +
                          std::to_wstring(GetCurrentProcessId());
    if (!uiSid.empty()) params += L" --ui-sid=" + uiSid;

    SHELLEXECUTEINFOW sei{};
    sei.cbSize       = sizeof(sei);
    sei.fMask        = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb       = L"runas";
    sei.lpFile       = self.c_str();      // 必须是绝对路径，用 argv[0] 从 Shell 扩展拉起会失败
    sei.lpParameters = params.c_str();
    sei.nShow        = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        const DWORD e = GetLastError();
        if (e == ERROR_CANCELLED) {
            if (err) *err = T(Str::ErrElevationCancelled);   // 正常路径，不当异常处理
        } else {
            if (err) *err = L"无法启动执行组件：" + ErrorWithCode(e);
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(pipeMutex_);
        proc_ = sei.hProcess;
    }
    LogI(L"已拉起 worker PID=" + std::to_wstring(WorkerPid()) + L" 管道 " + MaskSecret(pipeName_));

    // 若用户在 UAC 弹窗期间已关闭主窗口，立即清理刚拉起的 worker，绝不继续建连或发送指令
    if (stopRequested_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lk(pipeMutex_);
            if (proc_) {
                TerminateProcess(proc_, 1);
                CloseHandle(proc_);
                proc_ = nullptr;
            }
        }
        if (err) *err = L"操作已取消";
        return false;
    }

    if (!Connect(err)) {
        {
            std::lock_guard<std::mutex> lk(pipeMutex_);
            if (proc_) {
                TerminateProcess(proc_, 1);
                CloseHandle(proc_);
                proc_ = nullptr;
            }
        }
        return false;
    }

    // hello 握手：版本不匹配就断连
    IpcRequest hello;
    hello.id = nextId_++;
    hello.op = IpcOp::Hello;
    json::Value hv = json::Value::MakeObject();
    hv.Set("id", json::Value::MakeNumber(static_cast<double>(hello.id)));
    hv.Set("op", json::Value::MakeString("hello"));
    hv.Set("ver", json::Value::MakeNumber(kProtocolVersion));

    HANDLE hPipe = PipeHandle();
    if (!hPipe || !WriteFrame(hPipe, json::Dump(hv), 15000)) {
        if (err) *err = L"握手发送失败";
        Cleanup();
        return false;
    }
    std::string frame;
    if (!ReadFrame(hPipe, &frame, 15000)) {
        if (err) *err = L"握手无响应（执行组件可能版本不匹配）";
        Cleanup();
        return false;
    }
    json::Value ack;
    std::string jerr;
    if (!json::Parse(frame, &ack, &jerr) || !ack.GetBool("ok", false)) {
        if (err) *err = L"握手失败：" + Utf8ToUtf16(ack.GetString("msg", jerr));
        Cleanup();
        return false;
    }
    const int ver = static_cast<int>(ack.GetNumber("ver", -1));
    if (ver != kProtocolVersion) {
        if (err) *err = L"执行组件版本不一致（v" + std::to_wstring(ver) + L" ≠ v" +
                        std::to_wstring(kProtocolVersion) + L"）";
        Cleanup();
        return false;
    }
    bool cancelledAfterHello = false;
    {
        std::lock_guard<std::mutex> lk(pipeMutex_);
        if (stopRequested_.load(std::memory_order_acquire)) {
            cancelledAfterHello = true;
        } else {
            hello_ = true;
        }
    }
    if (cancelledAfterHello) {
        Cleanup();
        if (err) *err = L"操作已取消";
        return false;
    }

    // 空闲退出 5 分钟由 worker 自己管，这里只负责监控异常退出
    return true;
}

bool PipeClient::Request(const IpcRequest& reqIn, const ResponseFn& fn, std::wstring* err,
                         DWORD timeoutMs, bool allowSpawn) {
    if (stopRequested_.load(std::memory_order_acquire)) {
        if (err) *err = L"操作已取消";
        return false;
    }
    if (allowSpawn) {
        if (!EnsureStarted(err)) return false;
    } else if (!ReadyAndAlive()) {
        if (err) *err = L"执行组件未运行";
        return false;
    }
    if (stopRequested_.load(std::memory_order_acquire)) {
        if (err) *err = L"操作已取消";
        return false;
    }

    IpcRequest req = reqIn;
    if (req.id == 0) req.id = nextId_++;

    const std::string encoded = EncodeRequest(req);
    HANDLE hPipe = PipeHandle();
    if (!hPipe || !WriteFrame(hPipe, encoded, 15000)) {
        const DWORD we = hPipe ? GetLastError() : ERROR_PIPE_NOT_CONNECTED;
        if (stopRequested_.load(std::memory_order_acquire)) {
            if (err) *err = L"操作已取消";
            Cleanup();
            return false;
        }
        // worker 可能恰好在发帧瞬间空闲退出：仅 allowSpawn 时透明重拉并重试一次
        if (allowSpawn &&
            (we == ERROR_BROKEN_PIPE || we == ERROR_NO_DATA || we == ERROR_PIPE_NOT_CONNECTED)) {
            Cleanup();
            if (!EnsureStarted(err)) return false;
            hPipe = PipeHandle();
            if (!hPipe || !WriteFrame(hPipe, encoded, 15000)) {
                if (err) *err = L"发送请求失败：" + ErrorWithCode(GetLastError());
                Cleanup();
                return false;
            }
        } else {
            if (err) *err = L"发送请求失败：" + ErrorWithCode(we);
            Cleanup();
            return false;
        }
    }

    for (;;) {
        if (stopRequested_.load(std::memory_order_acquire)) {
            if (err) *err = L"操作已取消";
            Cleanup();
            return false;
        }
        std::string frame;
        if (!ReadFrame(hPipe, &frame, timeoutMs)) {
            if (err) {
                if (stopRequested_.load(std::memory_order_acquire)) {
                    *err = L"操作已取消";
                } else {
                    *err = (GetLastError() == ERROR_TIMEOUT) ? L"执行组件响应超时"
                                                             : L"读取响应失败：" + ErrorWithCode(GetLastError());
                }
            }
            Cleanup();
            return false;
        }
        json::Value v;
        std::string jerr;
        if (!json::Parse(frame, &v, &jerr)) {
            if (err) *err = L"响应不是合法 JSON：" + Utf8ToUtf16(jerr);
            Cleanup();
            return false;
        }
        const double respId = v.GetNumber("id", -1.0);
        if (respId < 0.0 || static_cast<uint64_t>(respId) != req.id) continue;
        if (fn) fn(v);
        if (v.GetString("evt") == "progress") continue;
        return true;
    }
}

}  // namespace ul
