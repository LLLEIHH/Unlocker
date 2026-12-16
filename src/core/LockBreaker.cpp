#include "core/LockBreaker.h"

#include <algorithm>
#include <set>

#include "common/ErrorMap.h"
#include "common/Log.h"
#include "common/NtApi.h"
#include "common/StringUtil.h"
#include "core/HandleScanner.h"
#include "core/PathResolver.h"
#include "core/PolicyGuard.h"
#include "core/Privilege.h"

namespace ul {
namespace {

// 一档：绝对禁止，连确认入口都不给
const wchar_t* kHardDenyProc[] = {
    L"System", L"Registry", L"smss.exe", L"csrss.exe", L"wininit.exe",
    L"winlogon.exe", L"services.exe", L"lsass.exe", L"MsMpEng.exe",
    L"fontdrvhost.exe",
};

// 二档：高危但常见，降为「需确认」。svchost 恰恰是文件删不掉最常见的元凶，
// 一刀切禁止会让工具在最典型的场景失效。
const wchar_t* kConfirmProc[] = { L"svchost.exe", L"explorer.exe" };

std::wstring BaseName(const std::wstring& path) {
    const size_t pos = path.find_last_of(L'\\');
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

}  // namespace

bool LockBreaker::ClearReadOnly(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return false;
    if (!(attr & FILE_ATTRIBUTE_READONLY)) return true;
    return SetFileAttributesW(path.c_str(), attr & ~FILE_ATTRIBUTE_READONLY) != FALSE;
}

bool LockBreaker::PosixDelete(const std::wstring& path, DWORD* err) {
    HANDLE h = CreateFileW(path.c_str(),
                           DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = GetLastError();     // 真正的共享冲突在这里就挂了，POSIX 语义救不了
        return false;
    }

    FILE_DISPOSITION_INFO_EX_ di{};
    di.Flags = kDispositionDelete | kDispositionPosixSemantics | kDispositionIgnoreReadonly;
    const BOOL ok = SetFileInformationByHandle(h, static_cast<FILE_INFO_BY_HANDLE_CLASS>(kFileDispositionInfoEx),
                                               &di, sizeof(di));
    const DWORD e = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(h);
    if (err) *err = e;
    return ok != FALSE;
}

bool LockBreaker::CloseRemoteHandle(DWORD pid, HANDLE hRemote) {
    if (pid == 0 || pid == 4 || pid == GetCurrentProcessId()) return false;
    if (PolicyGuard::FailClosed()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }
    // 必须同时具备 PROCESS_QUERY_LIMITED_INFORMATION 才能核验关键进程标记与映像路径，
    // 绝不降级到仅 PROCESS_DUP_HANDLE（否则会绕过全部黑名单与蓝屏防护）。
    HANDLE hProc = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;

    // 防护关键系统进程：强关 csrss / lsass / services / BreakOnTermination 进程句柄可能导致蓝屏
    if (IsCriticalProcessHandle(hProc)) {
        CloseHandle(hProc);
        SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }
    const std::wstring img = QueryProcessImagePath(hProc);
    if (img.empty() || IsHardDenyProcessName(BaseName(img)) ||
        PolicyGuard::EvaluateProcess(img, pid).Denied()) {
        CloseHandle(hProc);
        SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }

    HANDLE dup = nullptr;
    // 关键：DUPLICATE_CLOSE_SOURCE —— 复制成功的同时源句柄被关闭。
    // 只关自己这份副本是错的：那只是减少引用计数，源进程依然持有 FILE_OBJECT，文件照样锁着。
    BOOL ok = DuplicateHandle(hProc, hRemote, GetCurrentProcess(), &dup,
                              0, FALSE, DUPLICATE_CLOSE_SOURCE);
    const DWORD e = ok ? ERROR_SUCCESS : GetLastError();
    if (ok && dup && dup != INVALID_HANDLE_VALUE) CloseHandle(dup);
    CloseHandle(hProc);
    if (!ok) SetLastError(e);
    return ok != FALSE;
}

int LockBreaker::CloseHandlesForPath(const std::wstring& path, int rounds,
                                     std::vector<DWORD>* touchedPids, DWORD* lastError,
                                     bool includeDescendants, std::atomic<bool>* cancel) {
    int closed = 0;
    if (lastError) *lastError = ERROR_SUCCESS;

    for (int round = 0; round < rounds; ++round) {
        if (cancel && cancel->load(std::memory_order_acquire)) break;
        std::vector<DWORD> skipped;
        auto owners = HandleScanner::FindOwners(path, &skipped, cancel, includeDescendants);
        if (owners.empty() || (cancel && cancel->load(std::memory_order_acquire))) break;

        int closedThisRound = 0;
        for (const auto& o : owners) {
            if (cancel && cancel->load(std::memory_order_acquire)) break;
            if (o.proc.pid == 0 || o.proc.pid == 4 || IsHardDenyProcessName(o.proc.name) ||
                (!o.proc.fullPath.empty() && PolicyGuard::EvaluateProcess(o.proc.fullPath, o.proc.pid).Denied())) {
                LogW(L"跳过受保护系统进程的句柄关闭：" + o.proc.name + L" (PID " + std::to_wstring(o.proc.pid) + L")");
                if (lastError && *lastError == ERROR_SUCCESS) *lastError = ERROR_ACCESS_DENIED;
                continue;
            }
            if (CloseRemoteHandle(o.proc.pid, o.handleValue)) {
                ++closedThisRound;
                ++closed;
                if (touchedPids) touchedPids->push_back(o.proc.pid);
            } else if (lastError) {
                *lastError = GetLastError();
            }
        }
        if (closedThisRound == 0) break;
        Sleep(80);   // 等 IRP 收尾，别用 0
    }
    return closed;
}

bool LockBreaker::IsHardDenyProcessName(const std::wstring& name) {
    for (const wchar_t* n : kHardDenyProc) {
        if (IEquals(name, n)) return true;
    }
    return false;
}

bool LockBreaker::IsConfirmProcessName(const std::wstring& name) {
    for (const wchar_t* n : kConfirmProc) {
        if (IEquals(name, n)) return true;
    }
    return false;
}

bool LockBreaker::IsCriticalProcessHandle(HANDLE hProc) {
    if (!hProc) return false;
    auto fn = nt::QueryInformationProcess();
    if (!fn) return false;
    ULONG isCritical = 0;
    ULONG ret = 0;
    NTSTATUS st = fn(hProc, kProcessBreakOnTermination, &isCritical, sizeof(isCritical), &ret);
    return NT_SUCCESS(st) && isCritical != 0;
}

std::wstring LockBreaker::ProcessBaseName(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    const std::wstring path = QueryProcessImagePath(h);
    CloseHandle(h);
    return path.empty() ? std::wstring() : BaseName(path);
}

std::vector<std::wstring> LockBreaker::DescribeProcesses(const std::vector<DWORD>& pids) {
    std::vector<std::wstring> out;
    std::set<DWORD> seen;
    for (DWORD pid : pids) {
        if (!seen.insert(pid).second) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) {
            out.push_back(L"PID " + std::to_wstring(pid) + L"（无法读取进程信息）");
            continue;
        }
        const std::wstring path = QueryProcessImagePath(h);
        CloseHandle(h);
        out.push_back((path.empty() ? std::wstring(L"[未知进程]") : BaseName(path)) +
                      L" (PID " + std::to_wstring(pid) + L")");
    }
    return out;
}

KillCheckResult LockBreaker::InspectProcessForKill(DWORD pid, const std::wstring& expectedImage) {
    KillCheckResult r;
    if (PolicyGuard::FailClosed()) {
        r.policyDenied = true;
        r.rule = L"FAIL-CLOSED";
        r.message = L"规则表自检失败：已进入保护模式，拒绝终止任何进程。";
        return r;
    }
    if (pid == 0 || pid == 4) {
        r.policyDenied = true;
        r.rule = L"SYSTEM-PROC";
        r.message = L"不能结束内核系统进程。";
        return r;
    }
    if (pid == GetCurrentProcessId()) {
        r.policyDenied = true;
        r.rule = L"BL-014";
        r.message = L"不能结束本程序自身。";
        return r;
    }

    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        const DWORD e = GetLastError();
        if (e == ERROR_INVALID_PARAMETER) {
            r.mismatch = true;
            r.message = L"目标进程已退出，请重新扫描。";
        } else {
            r.policyDenied = true;
            r.rule = L"PROTECTED-PROC";
            r.message = L"该进程受系统保护（无法读取映像路径），拒绝结束它。";
        }
        return r;
    }

    DWORD exitCode = 0;
    if (GetExitCodeProcess(h, &exitCode) && exitCode != STILL_ACTIVE) {
        CloseHandle(h);
        r.mismatch = true;
        r.message = L"目标进程已退出，请重新扫描。";
        return r;
    }

    const std::wstring fullPath = QueryProcessImagePath(h);
    const bool isCritical = IsCriticalProcessHandle(h);
    CloseHandle(h);

    if (fullPath.empty()) {
        r.policyDenied = true;
        r.rule = L"PROTECTED-PROC";
        r.message = L"该进程受系统保护（无法读取映像路径），拒绝结束它。";
        return r;
    }

    r.fullPath = fullPath;
    r.name = BaseName(fullPath);

    if (!expectedImage.empty()) {
        const std::wstring normActual = PathResolver::Normalize(fullPath);
        const std::wstring normExpect = PathResolver::Normalize(expectedImage);
        if (!IEquals(normActual, normExpect)) {
            r.mismatch = true;
            r.message = L"目标进程映像已发生变化（疑似 PID 复用），已中止操作，请重新扫描。";
            return r;
        }
    }

    if (isCritical) {
        r.policyDenied = true;
        r.rule = L"CRITICAL-PROC";
        r.message = r.name + L" (PID " + std::to_wstring(pid) +
                    L") 已被系统标记为关键进程，结束它会立即导致系统蓝屏。此规则为内置保护，无法关闭。";
        return r;
    }

    PolicyResult policy = PolicyGuard::EvaluateProcess(fullPath, pid);
    if (policy.Denied()) {
        r.policyDenied = true;
        r.rule = PolicyGuard::RuleName(policy.ruleId);
        r.message = PolicyGuard::ThreePartMessage(policy);
        return r;
    }

    if (IsHardDenyProcessName(r.name)) {
        r.policyDenied = true;
        r.rule = L"CRITICAL-PROC";
        r.message = r.name + L" 属于系统关键进程，结束它会导致系统蓝屏或立即重启。此规则为内置保护，无法关闭。";
        return r;
    }

    // svchost/explorer 或 Windows 系统目录下的进程（BL-016 / 无法解析真身）统一列为高危确认进程；
    // Program Files 下的常规第三方应用（BL-017）是文件删改规则，不当作系统进程。
    const std::wstring ruleName = PolicyGuard::RuleName(policy.ruleId);
    const bool policyConfirmProc = policy.NeedsConfirm() && ruleName != L"BL-017";
    r.highRiskProc = IsConfirmProcessName(r.name) || policyConfirmProc;
    if (policyConfirmProc) r.rule = ruleName;
    r.allowed = true;
    return r;
}

bool LockBreaker::KillProcessVerified(DWORD pid, const std::wstring& expectedImage,
                                      bool confirmed, std::wstring* message,
                                      bool* policyDenied) {
    if (policyDenied) *policyDenied = false;

    if (PolicyGuard::FailClosed()) {
        if (policyDenied) *policyDenied = true;
        if (message) *message = L"规则表自检失败：已进入保护模式，拒绝终止任何进程。";
        return false;
    }
    if (pid == 0 || pid == 4) {
        if (policyDenied) *policyDenied = true;
        if (message) *message = L"不能结束内核系统进程。";
        return false;
    }
    if (pid == GetCurrentProcessId()) {
        if (policyDenied) *policyDenied = true;
        if (message) *message = L"不能结束本程序自身。";
        return false;
    }

    // 单句柄完成「映像核验 + 关键进程检查 + 黑名单复核 + 终止」，彻底消除 PID 复用竞态
    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE, pid);
    if (!h) {
        const DWORD openErr = GetLastError();
        if (openErr == ERROR_INVALID_PARAMETER) {
            if (message) *message = L"目标进程已退出。";
            return false;
        }
        HANDLE probe = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!probe) {
            if (policyDenied) *policyDenied = true;
            if (message) *message = L"该进程受系统保护（无法读取映像路径），拒绝结束它。";
            return false;
        }
        const std::wstring name = BaseName(QueryProcessImagePath(probe));
        CloseHandle(probe);
        if (message) {
            *message = (name.empty() ? L"无法打开进程" : (name + L" 无法打开")) +
                       L"（" + ErrorWithCode(openErr) + L"）";
        }
        return false;
    }

    const std::wstring fullPath = QueryProcessImagePath(h);
    if (fullPath.empty()) {
        CloseHandle(h);
        if (policyDenied) *policyDenied = true;
        if (message) *message = L"该进程受系统保护（无法读取映像路径），拒绝结束它。";
        return false;
    }

    if (!expectedImage.empty()) {
        const std::wstring normActual = PathResolver::Normalize(fullPath);
        const std::wstring normExpect = PathResolver::Normalize(expectedImage);
        if (!IEquals(normActual, normExpect)) {
            CloseHandle(h);
            if (message) *message = L"目标进程映像已发生变化（疑似 PID 复用），已拒绝终止，请重新扫描。";
            return false;
        }
    }

    const std::wstring name = BaseName(fullPath);
    if (IsCriticalProcessHandle(h)) {
        CloseHandle(h);
        if (policyDenied) *policyDenied = true;
        if (message) {
            *message = name + L" (PID " + std::to_wstring(pid) +
                       L") 已被系统标记为关键进程，结束它会立即导致系统蓝屏。此规则为内置保护，无法关闭。";
        }
        LogAudit(L"DENY", L"CRITICAL-PROC", fullPath, fullPath, L"KillProcess", L"worker");
        return false;
    }

    PolicyResult policy = PolicyGuard::EvaluateProcess(fullPath, pid);
    if (policy.Denied()) {
        CloseHandle(h);
        if (policyDenied) *policyDenied = true;
        if (message) *message = PolicyGuard::ThreePartMessage(policy);
        LogAudit(L"DENY", PolicyGuard::RuleName(policy.ruleId), fullPath, policy.canonical,
                 L"KillProcess", L"worker");
        return false;
    }

    if (IsHardDenyProcessName(name)) {
        CloseHandle(h);
        if (policyDenied) *policyDenied = true;
        if (message) {
            *message = name + L" 属于系统关键进程，结束它会导致系统蓝屏或立即重启。此规则为内置保护，无法关闭。";
        }
        LogAudit(L"DENY", L"CRITICAL-PROC", fullPath, fullPath, L"KillProcess", L"worker");
        return false;
    }

    if (!confirmed) {
        CloseHandle(h);
        if (message) *message = L"终止进程需要用户确认。";
        return false;
    }

    const BOOL ok = TerminateProcess(h, 1);
    const DWORD e = ok ? ERROR_SUCCESS : GetLastError();
    if (ok) WaitForSingleObject(h, 3000);
    CloseHandle(h);

    if (!ok) {
        LogAudit(L"FAIL", L"KILL-PROC", fullPath, fullPath, L"KillProcess", L"worker");
        if (message) *message = name + L" 终止失败：" + ErrorWithCode(e);
        return false;
    }
    LogI(L"已终止进程 " + name + L" (PID " + std::to_wstring(pid) + L")");
    LogAudit(L"ALLOW", L"KILL-PROC", fullPath, fullPath, L"KillProcess", L"worker");
    if (message) *message = L"已终止 " + name + L" (PID " + std::to_wstring(pid) + L")";
    return true;
}

bool LockBreaker::KillProcess(DWORD pid, bool confirmed, std::wstring* message) {
    if (PolicyGuard::FailClosed()) {
        if (message) *message = L"规则表自检失败：已进入保护模式，拒绝终止任何进程。";
        return false;
    }
    if (pid == 0 || pid == 4) {
        if (message) *message = L"不能结束内核系统进程。";
        return false;
    }
    if (pid == GetCurrentProcessId()) {
        if (message) *message = L"不能结束本程序自身。";
        return false;
    }

    // 一次打开同一句柄用于「身份校验 + 关键进程检查 + 终止」，消除两次 OpenProcess 间的 PID 复用竞态
    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE, pid);
    if (!h) {
        const DWORD openErr = GetLastError();
        HANDLE probe = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!probe) {
            if (message) *message = L"该进程受系统保护（无法读取映像路径），拒绝结束它。";
            return false;
        }
        const std::wstring name = BaseName(QueryProcessImagePath(probe));
        CloseHandle(probe);
        if (message) {
            *message = (name.empty() ? L"无法打开进程" : (name + L" 无法打开")) +
                       L"（" + ErrorWithCode(openErr) + L"）";
        }
        return false;
    }

    const std::wstring fullPath = QueryProcessImagePath(h);
    if (fullPath.empty()) {
        CloseHandle(h);
        if (message) *message = L"该进程受系统保护（无法读取映像路径），拒绝结束它。";
        return false;
    }

    // 关键进程标记（ProcessBreakOnTermination）：例如承载 DcomLaunch/RpcSs 的 svchost，杀掉必蓝屏
    if (IsCriticalProcessHandle(h)) {
        const std::wstring name = BaseName(fullPath);
        CloseHandle(h);
        if (message) {
            *message = name + L" (PID " + std::to_wstring(pid) +
                       L") 已被系统标记为关键进程，结束它会立即导致系统蓝屏。此规则为内置保护，无法关闭。";
        }
        LogAudit(L"DENY", L"CRITICAL-PROC", fullPath, fullPath, L"KillProcess", L"core");
        return false;
    }

    PolicyResult policy = PolicyGuard::EvaluateProcess(fullPath, pid);
    if (policy.Denied()) {
        CloseHandle(h);
        if (message) *message = PolicyGuard::ThreePartMessage(policy);
        LogAudit(L"DENY", PolicyGuard::RuleName(policy.ruleId), fullPath, policy.canonical,
                 L"KillProcess", L"worker");
        return false;
    }

    const std::wstring name = BaseName(fullPath);
    if (IsHardDenyProcessName(name)) {
        CloseHandle(h);
        if (message) {
            *message = name + L" 属于系统关键进程，结束它会导致系统蓝屏或立即重启。此规则为内置保护，无法关闭。";
        }
        LogAudit(L"DENY", L"CRITICAL-PROC", fullPath, fullPath, L"KillProcess", L"core");
        return false;
    }

    const bool requiresConfirm =
        IsConfirmProcessName(name) ||
        (policy.NeedsConfirm() && PolicyGuard::RuleName(policy.ruleId) != L"BL-017");
    if (requiresConfirm && !confirmed) {
        CloseHandle(h);
        if (message) {
            *message = name + L" 属于系统服务、桌面外壳或系统目录进程，结束它可能影响系统稳定。请确认后重试。";
        }
        return false;
    }

    const BOOL ok = TerminateProcess(h, 1);
    const DWORD e = ok ? ERROR_SUCCESS : GetLastError();
    if (ok) WaitForSingleObject(h, 3000);
    CloseHandle(h);

    if (!ok) {
        LogAudit(L"FAIL", L"KILL-PROC", fullPath, fullPath, L"KillProcess", L"core");
        if (message) *message = name + L" 终止失败：" + ErrorWithCode(e);
        return false;
    }
    LogI(L"已终止进程 " + name + L" (PID " + std::to_wstring(pid) + L")");
    LogAudit(L"ALLOW", L"KILL-PROC", fullPath, fullPath, L"KillProcess", L"core");
    if (message) *message = L"已终止 " + name + L" (PID " + std::to_wstring(pid) + L")";
    return true;
}

}  // namespace ul
