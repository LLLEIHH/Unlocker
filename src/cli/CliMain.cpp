#include "cli/CliMain.h"

#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <string>
#include <vector>

#include "common/ErrorMap.h"
#include "common/Lang.h"
#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/FileOps.h"
#include "core/HandleScanner.h"
#include "core/PathResolver.h"
#include "core/PolicyGuard.h"
#include "core/Privilege.h"
#include "ipc/Json.h"
#include "ipc/PipeClient.h"
#include "ipc/Protocol.h"
#include "shell/ShellIntegration.h"

#ifndef UNLOCKER_VERSION_STR
#define UNLOCKER_VERSION_STR L"0.0.0"
#endif

namespace ul {
namespace {

// ---------------------------------------------------------------- 控制台输出
// 主程序是 GUI 子系统：先 AttachConsole 借用父进程控制台，拿不到就退回重定向句柄。
void EnsureConsole() {
    // 已经重定向到管道/文件时不要再抢 CONOUT$，否则脚本拿不到输出（--json 会静默丢数据）
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) {
        const DWORD type = GetFileType(out);
        if (type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK) return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
        freopen_s(&f, "CONIN$", "r", stdin);
    }
}

void Out(const std::wstring& s) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
        DWORD w = 0;
        WriteConsoleW(h, s.c_str(), static_cast<DWORD>(s.size()), &w, nullptr);
    } else {
        const std::string u8 = Utf16ToUtf8(s);
        DWORD w = 0;
        WriteFile(h, u8.data(), static_cast<DWORD>(u8.size()), &w, nullptr);
    }
}

// 已经是 UTF-8 的载荷（例如 JSON）直接原样写出
void Out(const std::string& s) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(h, s.data(), static_cast<DWORD>(s.size()), &w, nullptr);
}

void EmitError(bool asJson, int code, const std::wstring& msg, const std::wstring& rule = L"") {
    if (asJson) {
        json::Value root = json::Value::MakeObject();
        root.Set("ok", json::Value::MakeBool(false));
        root.Set("code", json::Value::MakeNumber(code));
        root.Set("msg", json::Value::MakeString(Utf16ToUtf8(msg)));
        if (!rule.empty()) root.Set("rule", json::Value::MakeString(Utf16ToUtf8(rule)));
        Out(json::Dump(root));
        Out(L"\n");
    } else {
        Out(msg + L"\n");
    }
}

std::wstring UsageText() {
    return std::wstring(L"Unlocker v") + UNLOCKER_VERSION_STR +
           L"\n用法: Unlocker.exe [选项] <路径...>\n\n"
           L"  /u            仅解锁（关句柄），不执行文件操作\n"
           L"  /d            解锁并删除\n"
           L"  /r <新名>     解锁并重命名\n"
           L"  /m <目标目录> 解锁并移动\n"
           L"  /c <目标目录> 解锁并复制\n"
           L"  --force       强制模式（允许终止进程；不能覆盖黑名单）\n"
           L"  --reboot      失败时排队到重启\n"
           L"  --list        只列出占用者，不做任何修改\n"
           L"  --json        机器可读输出\n"
           L"  --quiet       静默（且禁止任何 UAC 弹窗）\n"
           L"  --install     添加资源管理器右键菜单（当前用户，无需管理员）\n"
           L"  --uninstall   移除右键菜单（含旧版 COM 扩展的残留）\n\n"
           L"退出码: 0 成功 / 1 参数错误 / 2 未找到占用者 / 3 权限不足 / 4 被黑名单拦截\n"
           L"        5 解锁失败 / 6 需要重启 / 7 需要确认但 quiet / 8 需要提权但 quiet\n"
           L"不带动作参数时打开图形界面并载入这些路径。\n";
}

bool IsFlag(const std::wstring& a, const wchar_t* name) { return IEquals(a, name); }

bool IsKnownFlag(const std::wstring& a) {
    return IsFlag(a, L"/u") || IsFlag(a, L"/d") || IsFlag(a, L"/r") || IsFlag(a, L"/m") ||
           IsFlag(a, L"/c") || IsFlag(a, L"--force") || IsFlag(a, L"--reboot") ||
           IsFlag(a, L"--list") || IsFlag(a, L"--json") || IsFlag(a, L"--quiet") ||
           IsFlag(a, L"--help") || IsFlag(a, L"/?") || IsFlag(a, L"--install") ||
           IsFlag(a, L"--uninstall") || IsFlag(a, L"--version");
}

void PrintItemHuman(const ItemResult& r) {
    std::wstring line = L"  ";
    line += r.skipped ? L"[跳过] " : (r.ok ? L"[成功] " : L"[失败] ");
    line += r.path;
    if (!r.rule.empty()) line += L"  规则=" + r.rule;
    if (r.level >= 0) line += L"  层级=L" + std::to_wstring(r.level);
    if (!r.message.empty()) line += L"\n         " + r.message;
    line += L"\n";
    Out(line);
}

int CliExitFromBatch(const BatchResult& b) {
    if (b.failCount == 0 && b.skipCount == 0) return b.anyReboot ? kExitRebootRequired : kExitOk;
    for (const auto& it : b.items) {
        if (it.policyDenied) return kExitPolicyDenied;
    }
    for (const auto& it : b.items) {
        if (it.needConfirm) return kExitNeedConfirm;
    }
    if (b.skipCount > 0) return kExitNeedConfirm;
    return kExitUnlockFailed;
}

// ---------------------------------------------------------------- 右键菜单注册
// 走 HKCU 的注册表 verb（路线 B）：不需要管理员、不加载 DLL、单文件版也能用。
int InstallShell(bool install, bool json) {
    if (install) {
        if (!shell::Install()) {
            EmitError(json, kExitAccessDenied, L"写入注册表失败，可能被安全软件拦截。");
            return kExitAccessDenied;
        }
        if (json) {
            json::Value o = json::Value::MakeObject();
            o.Set("ok", json::Value::MakeBool(true));
            o.Set("code", json::Value::MakeNumber(kExitOk));
            Out(json::Dump(o));
            Out(L"\n");
        } else {
            Out(L"右键菜单已添加（仅当前用户，无需管理员）。\n"
                L"Win11 请在右键菜单的「显示更多选项」中查看。\n");
        }
        return kExitOk;
    }

    shell::Uninstall();
    if (json) {
        json::Value o = json::Value::MakeObject();
        o.Set("ok", json::Value::MakeBool(true));
        o.Set("code", json::Value::MakeNumber(kExitOk));
        Out(json::Dump(o));
        Out(L"\n");
    } else {
        Out(L"右键菜单已移除（含旧版 COM 扩展的残留）。\n"
            L"资源管理器无需重启，菜单会立即刷新。\n");
    }
    return kExitOk;
}

// ---------------------------------------------------------------- 扫描输出
int RunList(const std::vector<std::wstring>& paths, bool json, bool quiet) {
    if (!paths.empty()) {
        const bool elevated = IsElevated();
        if (elevated) EnableWorkerPrivileges();

        if (!json) {
            Out(L"目标             状态        大小        占用者\n");
            Out(L"--------------------------------------------------------------\n");
        }

        auto reports = HandleScanner::ScanBatch(paths, ScanOptions{ elevated, true });
        json::Value arr = json::Value::MakeArray();
        bool anyIncomplete = false;

        for (size_t idx = 0; idx < paths.size() && idx < reports.size(); ++idx) {
            const FileReport& rep = reports[idx];
            PolicyResult pol = PolicyGuard::Evaluate(paths[idx]);
            if (rep.needElevation) anyIncomplete = true;

            json::Value o = proto::ReportToJson(rep);
            o.Set("verdict", json::Value::MakeNumber(static_cast<int>(pol.verdict)));
            o.Set("rule", json::Value::MakeString(Utf16ToUtf8(PolicyGuard::RuleName(pol.ruleId))));
            arr.arr.push_back(std::move(o));

            if (!json) {
                std::wstring owners;
                std::vector<DWORD> seen;
                for (const auto& ow : rep.owners) {
                    bool dup = false;
                    for (DWORD d : seen) if (d == ow.proc.pid) { dup = true; break; }
                    if (dup) continue;
                    seen.push_back(ow.proc.pid);
                    if (!owners.empty()) owners += L", ";
                    owners += ow.proc.name + L" (" + std::to_wstring(ow.proc.pid) + L")";
                    if (ow.proc.handleCount > 1) owners += L" ×" + std::to_wstring(ow.proc.handleCount);
                    if (!ow.viaPath.empty() && !rep.canonical.empty() &&
                        ow.viaPath.size() > rep.canonical.size() &&
                        _wcsnicmp(ow.viaPath.c_str(), rep.canonical.c_str(), rep.canonical.size()) == 0) {
                        std::wstring rel = ow.viaPath.substr(rep.canonical.size());
                        if (!rel.empty() && rel[0] == L'\\') rel = rel.substr(1);
                        owners += L" [子项 " + rel + L"]";
                    }
                }
                if (owners.empty()) owners = L"—";

                const bool inconclusive = rep.state == OccupancyState::Locked ||
                                          rep.state == OccupancyState::LockedByKernel ||
                                          rep.state == OccupancyState::AccessDenied;
                std::wstring line = rep.canonical + L"\n    " + OccupancyText(rep.state) + L"   " +
                                    FormatSize(rep.size) + L"   " + owners + L"\n";
                if (pol.Denied()) {
                    line += L"    [内置黑名单] " + PolicyGuard::RuleName(pol.ruleId) + L"：" + pol.reason + L"\n";
                } else if (pol.NeedsConfirm()) {
                    line += L"    [需确认] " + PolicyGuard::RuleName(pol.ruleId) + L"：" + pol.reason + L"\n";
                }
                if (rep.subtreeLocked) {
                    line += L"    目录内有 " + std::to_wstring(rep.descendantHandles) +
                            L" 个句柄指向子项：改名/删除会被系统拒绝（即便目录本身可打开）\n";
                }
                if (inconclusive && !rep.skippedPids.empty()) {
                    line += L"    另有 " + std::to_wstring(rep.skippedPids.size()) +
                            L" 个受保护进程无法检查（可能是系统进程或安全软件）\n";
                }
                if (rep.needElevation && !elevated) {
                    line += L"    需要管理员权限才能完整检查：以管理员身份重新运行，或使用 /u /d 等写操作触发提权\n";
                }
                Out(line);
            }
            if (!json && rep.error &&
                (rep.state == OccupancyState::Error || rep.state == OccupancyState::AccessDenied)) {
                Out(L"    错误: " + ErrorWithCode(rep.error) + L"\n");
            }
        }

        if (json) {
            json::Value root = json::Value::MakeObject();
            root.Set("ok", json::Value::MakeBool(true));
            root.Set("incomplete", json::Value::MakeBool(anyIncomplete));
            root.Set("elevated", json::Value::MakeBool(elevated));
            root.Set("items", std::move(arr));
            Out(json::Dump(root));
            Out(L"\n");
        } else {
            Out(L"\n");
            if (anyIncomplete && !quiet) {
                Out(L"提示：有进程需要管理员权限才能检查。以管理员身份运行可看到完整结果。\n");
            }
        }
    }
    return kExitOk;
}

bool BuildRequestFromArgs(IpcOp op, const std::vector<std::wstring>& paths, const std::wstring& arg,
                          bool force, bool reboot, bool quiet, IpcRequest* req) {
    req->op = op;
    req->items = paths;
    req->arg = arg;
    req->force = force;
    req->reboot = reboot;
    req->quiet = quiet;
    req->caller = "CLI";
    return true;
}

int RunViaWorker(const IpcRequest& req, bool json) {
    PipeClient client;
    std::wstring err;
    if (!client.EnsureStarted(&err)) {
        const bool cancelled = err.find(T(Str::ErrElevationCancelled)) != std::wstring::npos ||
                               err.find(L"已取消提权") != std::wstring::npos;
        const int rc = cancelled ? kExitAccessDenied : kExitUnlockFailed;
        EmitError(json, rc, L"无法启动执行组件：" + err);
        return rc;
    }

    json::Value finalResult;
    bool got = false;
    const bool ok = client.Request(req, [&](const json::Value& v) {
        if (v.GetString("evt") == "progress") {
            if (!json) {
                Out(L"\r  处理中 " + std::to_wstring(static_cast<int>(v.GetNumber("cur", 0))) + L"/" +
                    std::to_wstring(static_cast<int>(v.GetNumber("total", 0))) + L"   ");
            }
            return;
        }
        finalResult = v;
        got = true;
    }, &err, 300000);

    if (!json && got) Out(L"\n");
    if (!ok || !got) {
        EmitError(json, kExitUnlockFailed, L"执行失败：" + err);
        return kExitUnlockFailed;
    }

    if (json) {
        Out(json::Dump(finalResult));
        Out(L"\n");
    } else {
        const json::Value* results = finalResult.Find("results");
        if (results && results->type == json::Value::Type::Array) {
            for (const auto& it : results->arr) {
                ItemResult r;
                r.path = Utf8ToUtf16(it.GetString("path"));
                r.ok = it.GetBool("ok");
                r.skipped = it.GetBool("skipped");
                r.code = static_cast<DWORD>(it.GetNumber("code", 0));
                r.level = static_cast<int>(it.GetNumber("level", -1));
                r.rule = Utf8ToUtf16(it.GetString("rule"));
                r.message = Utf8ToUtf16(it.GetString("msg"));
                PrintItemHuman(r);
            }
        }
        Out(L"汇总：成功 " + std::to_wstring(static_cast<int>(finalResult.GetNumber("okCount", 0))) +
            L"，失败 " + std::to_wstring(static_cast<int>(finalResult.GetNumber("failCount", 0))) +
            L"，跳过 " + std::to_wstring(static_cast<int>(finalResult.GetNumber("skipCount", 0))) + L"\n");
    }
    return static_cast<int>(finalResult.GetNumber("code", kExitOk));
}

int RunLocally(IpcOp op, const std::vector<std::wstring>& paths, const std::wstring& arg,
               bool force, bool reboot, bool quiet, bool json) {
    // 管理员终端下直接本地执行时必须显式启用 Debug/Backup/Restore 特权，否则行为劣于提权 worker
    EnableWorkerPrivileges();

    ApplyOptions opts;
    opts.force = force;
    opts.allowReboot = reboot;
    opts.quiet = quiet;
    opts.elevated = IsElevated();
    opts.caller = L"CLI";

    ConfirmFn confirm;
    if (!quiet) {
        confirm = [](const ConfirmRequest& cr) -> bool {
            std::wstring text = L"需要确认：" + cr.rule + L"\n" + cr.reason + L"\n\n";
            text += L"将影响 " + std::to_wstring(cr.paths.size()) + L" 个对象。继续吗？";
            return MessageBoxW(nullptr, text.c_str(), L"Unlocker 确认",
                               MB_YESNO | MB_ICONWARNING | MB_TOPMOST | MB_DEFBUTTON2) == IDYES;
        };
    }

    BatchResult batch;
    switch (op) {
        case IpcOp::Unlock: batch = FileOps::Unlock(paths, opts, confirm); break;
        case IpcOp::Delete: batch = FileOps::Delete(paths, opts, confirm); break;
        case IpcOp::Rename: batch = FileOps::Rename(paths.front(), arg, opts, confirm); break;
        case IpcOp::Move:   batch = FileOps::Move(paths, arg, opts, confirm); break;
        case IpcOp::Copy:   batch = FileOps::Copy(paths, arg, opts, confirm); break;
        default:            return kExitBadArgs;
    }

    const int exitCode = CliExitFromBatch(batch);
    if (json) {
        // 与 PipeServer::BatchToJson 保持完全一致的字段结构
        json::Value root = json::Value::MakeObject();
        root.Set("ok", json::Value::MakeBool(batch.failCount == 0 && batch.skipCount == 0));
        root.Set("code", json::Value::MakeNumber(exitCode));
        root.Set("okCount", json::Value::MakeNumber(batch.okCount));
        root.Set("failCount", json::Value::MakeNumber(batch.failCount));
        root.Set("skipCount", json::Value::MakeNumber(batch.skipCount));
        root.Set("needConfirm", json::Value::MakeBool(batch.needConfirm));
        root.Set("reboot", json::Value::MakeBool(batch.anyReboot));
        json::Value arr = json::Value::MakeArray();
        for (const auto& it : batch.items) arr.arr.push_back(proto::ItemResultToJson(it));
        root.Set("results", std::move(arr));
        Out(json::Dump(root));
        Out(L"\n");
    } else {
        for (const auto& it : batch.items) PrintItemHuman(it);
        Out(L"汇总：成功 " + std::to_wstring(batch.okCount) + L"，失败 " +
            std::to_wstring(batch.failCount) + L"，跳过 " + std::to_wstring(batch.skipCount) + L"\n");
    }
    return exitCode;
}

}  // namespace

bool CliHasActionFlag(int argc, wchar_t** argv) {
    for (int i = 1; i < argc; ++i) {
        if (IsKnownFlag(argv[i])) return true;
    }
    return false;
}

int CliMain(int argc, wchar_t** argv) {
    EnsureConsole();
    LogInit(L"Unlocker");
    LoadLangPreference();

    IpcOp op = IpcOp::Invalid;
    std::wstring arg;
    std::vector<std::wstring> paths;
    bool force = false, reboot = false, list = false, json = false, quiet = false;
    bool install = false, uninstall = false;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (IsFlag(a, L"/u")) { op = IpcOp::Unlock; }
        else if (IsFlag(a, L"/d")) { op = IpcOp::Delete; }
        else if (IsFlag(a, L"/r")) {
            op = IpcOp::Rename;
            if (i + 1 < argc && !IsKnownFlag(argv[i + 1])) arg = argv[++i];
        } else if (IsFlag(a, L"/m")) {
            op = IpcOp::Move;
            if (i + 1 < argc && !IsKnownFlag(argv[i + 1])) arg = argv[++i];
        } else if (IsFlag(a, L"/c")) {
            op = IpcOp::Copy;
            if (i + 1 < argc && !IsKnownFlag(argv[i + 1])) arg = argv[++i];
        }
        else if (IsFlag(a, L"--force")) { force = true; }
        else if (IsFlag(a, L"--reboot")) { reboot = true; }
        else if (IsFlag(a, L"--list")) { list = true; }
        else if (IsFlag(a, L"--json")) { json = true; }
        else if (IsFlag(a, L"--quiet")) { quiet = true; }
        else if (IsFlag(a, L"--install")) { install = true; }
        else if (IsFlag(a, L"--uninstall")) { uninstall = true; }
        else if (IsFlag(a, L"--help") || IsFlag(a, L"/?")) { Out(UsageText()); return kExitOk; }
        else if (IsFlag(a, L"--version")) {
            Out(std::wstring(L"Unlocker v") + UNLOCKER_VERSION_STR + L" (x64, protocol v" +
                std::to_wstring(kProtocolVersion) + L")\n");
            return kExitOk;
        }
        else paths.push_back(a);
    }

    if (install || uninstall) return InstallShell(install, json);

    if (list && op == IpcOp::Invalid) {
        if (paths.empty()) {
            EmitError(json, kExitBadArgs, json ? L"缺少路径参数" : UsageText());
            return kExitBadArgs;
        }
        PathResolver::Init();
        std::wstring perr;
        PolicyGuard::Init(&perr);
        HandleScanner::Init(nullptr);
        return RunList(paths, json, quiet);
    }
    if (op == IpcOp::Invalid) {
        EmitError(json, kExitBadArgs, json ? L"未指定动作参数" : UsageText());
        return kExitBadArgs;
    }
    if (paths.empty()) {
        EmitError(json, kExitBadArgs, L"缺少路径参数。");
        return kExitBadArgs;
    }
    if ((op == IpcOp::Rename || op == IpcOp::Move || op == IpcOp::Copy) && arg.empty()) {
        EmitError(json, kExitBadArgs, L"缺少目标参数（/r 新名、/m 目标目录、/c 目标目录）。");
        return kExitBadArgs;
    }

    // 初始化与前置裁决
    PathResolver::Init();
    std::wstring perr;
    if (!PolicyGuard::Init(&perr) || PolicyGuard::FailClosed()) {
        EmitError(json, kExitPolicyDenied, L"内置规则表自检失败，已进入保护模式，所有操作拒绝。");
        return kExitPolicyDenied;
    }
    HandleScanner::Init(nullptr);

    if (list) {
        // --list 只读：先 L1，不要求提权
        return RunList(paths, json, quiet);
    }

    PolicyResult batchPolicy = PolicyGuard::EvaluateBatch(paths);
    if (batchPolicy.Denied()) {
        const std::wstring rule = PolicyGuard::RuleName(batchPolicy.ruleId);
        EmitError(json, kExitPolicyDenied,
                  json ? batchPolicy.reason : PolicyGuard::ThreePartMessage(batchPolicy), rule);
        LogAudit(L"DENY", rule,
                 batchPolicy.target.empty() ? paths.front() : batchPolicy.target,
                 batchPolicy.canonical, Utf8ToUtf16(OpName(op)), L"CLI");
        return kExitPolicyDenied;   // --force 也不能覆盖
    }

    const bool elevated = IsElevated();

    if (!elevated && quiet) {
        // --quiet 禁止任何形式的 UAC：否则脚本会卡在一个没人点的弹窗上
        EmitError(json, kExitNeedElevation,
                  L"需要管理员权限，但 --quiet 下不允许弹出 UAC。请用管理员终端运行。");
        return kExitNeedElevation;
    }

    if (elevated) return RunLocally(op, paths, arg, force, reboot, quiet, json);

    IpcRequest req;
    BuildRequestFromArgs(op, paths, arg, force, reboot, quiet, &req);
    return RunViaWorker(req, json);
}

}  // namespace ul
