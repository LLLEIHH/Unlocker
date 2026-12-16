#include "core/FileOps.h"

#include <algorithm>
#include <map>
#include <set>

#include "common/ErrorMap.h"
#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/HandleScanner.h"
#include "core/LockBreaker.h"
#include "core/PathResolver.h"
#include "core/PolicyGuard.h"
#include "core/RebootScheduler.h"

namespace ul {
namespace {

constexpr size_t kMaxPlanItems      = 200000;
constexpr size_t kBatchConfirmLimit = 500;
constexpr wchar_t kBatchConfirmRule[]   = L"BL-018";
constexpr wchar_t kBatchConfirmReason[] = L"本次批量操作对象超过 500 个，请确认不是误拖了整个目录";

struct PlanItem {
    std::wstring path;
    bool         dir     = false;
    bool         deny    = false;
    bool         confirm = false;
    std::wstring rule;
    std::wstring reason;
};

std::wstring BaseName(const std::wstring& path) {
    const size_t pos = path.find_last_of(L'\\');
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (dir.back() == L'\\') return dir + name;
    return dir + L"\\" + name;
}

bool IsValidFileName(const std::wstring& name) {
    if (name.empty() || name == L"." || name == L"..") return false;
    for (wchar_t c : name) {
        if (c < 0x20 || c == L'\\' || c == L'/' || c == L':' || c == L'*' ||
            c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            return false;
        }
    }
    return true;
}

bool IsSameOrDescendant(const std::wstring& candidate, const std::wstring& root) {
    const std::wstring c = ToUpper(PathResolver::Normalize(candidate));
    const std::wstring r = ToUpper(PathResolver::Normalize(root));
    if (c.empty() || r.empty()) return false;
    if (c == r) return true;
    const std::wstring prefix = (r.back() == L'\\') ? r : (r + L'\\');
    return c.size() > prefix.size() && c.compare(0, prefix.size(), prefix) == 0;
}

bool IsLockError(DWORD err) {
    return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION || err == ERROR_ACCESS_DENIED;
}

std::set<DWORD> CollectOwnerPids(const std::wstring& path, bool isDir) {
    std::set<DWORD> pids;
    std::vector<DWORD> skipped;
    for (const auto& o : HandleScanner::FindOwners(path, &skipped, nullptr, isDir)) {
        pids.insert(o.proc.pid);
    }
    if (!isDir) {
        bool resolved = false;
        std::wstring canon = PathResolver::CanonicalPath(path, &resolved);
        if (canon.empty()) canon = PathResolver::Normalize(path);
        for (DWORD pid : HandleScanner::FindImageMappers(canon)) {
            pids.insert(pid);
        }
    }
    return pids;
}

// 真正兑现 kConfirmProc（svchost.exe / explorer.exe）的二次确认，不再硬编码 confirmed = true
bool KillPidsWithConfirm(const std::set<DWORD>& pids, const ApplyOptions& opts,
                         const ConfirmFn& confirm, const wchar_t* opName,
                         std::vector<std::wstring>* ownersOut) {
    if (pids.empty()) return false;

    std::vector<DWORD> needConfirmPids;
    std::vector<std::wstring> confirmNames;
    for (DWORD pid : pids) {
        const std::wstring name = LockBreaker::ProcessBaseName(pid);
        if (!name.empty() && LockBreaker::IsConfirmProcessName(name)) {
            needConfirmPids.push_back(pid);
            confirmNames.push_back(name + L" (PID " + std::to_wstring(pid) + L")");
        }
    }

    bool confirmHighRiskProc = false;
    if (!needConfirmPids.empty() && confirm && !opts.quiet) {
        ConfirmRequest req;
        req.paths  = confirmNames;
        req.rule   = L"PROC-CONFIRM";
        req.reason = L"终止 svchost.exe / explorer.exe 会影响系统服务或桌面外壳，请确认是否继续";
        req.batch  = needConfirmPids.size() > 1;
        req.op     = opName;
        confirmHighRiskProc = confirm(req);
        LogAudit(confirmHighRiskProc ? L"CONFIRM-YES" : L"CONFIRM-NO", req.rule,
                 confirmNames.front(), L"", opName, opts.caller);
    }

    bool killedAny = false;
    for (DWORD pid : pids) {
        std::wstring msg;
        if (LockBreaker::KillProcess(pid, confirmHighRiskProc, &msg)) killedAny = true;
        if (ownersOut && !msg.empty()) ownersOut->push_back(std::move(msg));
    }
    return killedAny;
}

void BuildPlan(const std::wstring& path, std::vector<PlanItem>& plan, size_t& count,
               const std::wstring& caller) {
    if (count >= kMaxPlanItems) return;

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const bool exists = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) != FALSE;
    const bool isDir = exists && (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    const bool reparse = exists && (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);

    PolicyResult pol = PolicyGuard::Evaluate(path);

    PlanItem item;
    item.path = path;
    item.dir  = isDir;
    if (pol.Denied()) {
        item.deny = true;
        item.rule = PolicyGuard::RuleName(pol.ruleId);
        item.reason = pol.reason;
        plan.push_back(item);
        LogAudit(L"DENY", item.rule, path, pol.canonical, L"DeletePlan", caller);
        return;   // 整棵子树都不动
    }
    if (pol.NeedsConfirm()) {
        item.confirm = true;
        item.rule = PolicyGuard::RuleName(pol.ruleId);
        item.reason = pol.reason;
    }

    if (isDir && !reparse) {
        WIN32_FIND_DATAW fd{};
        HANDLE find = FindFirstFileW(JoinPath(path, L"*").c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                if (count >= kMaxPlanItems) break;
                BuildPlan(JoinPath(path, fd.cFileName), plan, count, caller);
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
    }

    plan.push_back(item);   // 目录本身排在子项之后
    ++count;
}

struct DeleteOutcome {
    bool         ok = false;
    int          level = -1;
    bool         reboot = false;
    DWORD        code = 0;
    std::wstring message;
    std::vector<std::wstring> owners;
};

DeleteOutcome DeleteOne(const std::wstring& path, bool isDir, const ApplyOptions& opts,
                        const ConfirmFn& confirm) {
    DeleteOutcome out;
    DWORD lastErr = 0;

    auto tryRemove = [&](bool clearReadonly) -> bool {
        if (clearReadonly) LockBreaker::ClearReadOnly(path);
        BOOL ok = isDir ? RemoveDirectoryW(path.c_str()) : DeleteFileW(path.c_str());
        if (!ok) lastErr = GetLastError();
        return ok != FALSE;
    };

    // Level 0：正常删除
    if (tryRemove(false)) { out.ok = true; out.level = 0; return out; }
    if (lastErr == ERROR_ACCESS_DENIED) {
        if (tryRemove(true)) { out.ok = true; out.level = 0; return out; }
    }
    out.code = lastErr;

    // Level 1：POSIX 语义删除（只读属性 + 假性占用）
    if (!isDir) {
        DWORD posixErr = 0;
        if (LockBreaker::PosixDelete(path, &posixErr)) { out.ok = true; out.level = 1; return out; }
        if (posixErr) out.code = posixErr;
    }

    // Level 2：关闭远程句柄后重试
    {
        std::vector<DWORD> pids;
        DWORD closeErr = 0;
        int closed = LockBreaker::CloseHandlesForPath(path, 3, &pids, &closeErr, isDir);
        if (closed > 0) {
            for (auto& s : LockBreaker::DescribeProcesses(pids)) out.owners.push_back(std::move(s));
            if (tryRemove(true)) { out.ok = true; out.level = 2; return out; }
            if (!isDir) {
                DWORD e2 = 0;
                if (LockBreaker::PosixDelete(path, &e2)) { out.ok = true; out.level = 2; return out; }
                if (e2) out.code = e2;
            } else {
                out.code = lastErr;
            }
        } else {
            if (closeErr) out.code = closeErr;
        }
    }

    // Level 4：终止持有进程（含仅映像映射的 EXE/DLL；对高危系统服务进程二次确认）
    if (opts.force) {
        std::set<DWORD> pids = CollectOwnerPids(path, isDir);
        if (KillPidsWithConfirm(pids, opts, confirm, L"Delete", &out.owners)) {
            Sleep(100);
            if (tryRemove(true)) { out.ok = true; out.level = 4; return out; }
            if (!isDir) {
                DWORD e3 = 0;
                if (LockBreaker::PosixDelete(path, &e3)) { out.ok = true; out.level = 4; return out; }
                if (e3) out.code = e3;
            } else {
                out.code = lastErr;
            }
        }
    }

    // Level 5：重启兜底（同样要过黑名单，前面已经过完）
    if (opts.allowReboot) {
        DWORD rebootErr = 0;
        if (RebootScheduler::ScheduleDelete(path, &rebootErr)) {
            out.ok = true;
            out.level = 5;
            out.reboot = true;
            out.message = RebootScheduler::Explain();
            return out;
        }
        if (rebootErr) out.code = rebootErr;
    }

    out.ok = false;
    out.message = ErrorWithCode(out.code);
    if (out.code == ERROR_SHARING_VIOLATION) {
        out.message += L"。文件仍被占用；可尝试强制模式，或排队到重启后删除。";
    } else if (out.code == ERROR_ACCESS_DENIED) {
        out.message += L"。需要管理员权限，或该文件受系统保护。";
    } else if (isDir && out.code == ERROR_DIR_NOT_EMPTY) {
        out.message += L"。目录内还有未能删除的项目。";
    }
    return out;
}

enum class ConfirmStatus { NotNeeded, Approved, NeedInteractive, Cancelled };

// 统一预检：把所有 Confirm 项聚合成一次确认请求
ConfirmStatus AskConfirmList(const std::vector<std::wstring>& paths,
                             const std::wstring& rule, const std::wstring& reason,
                             const ConfirmFn& confirm, const ApplyOptions& opts,
                             const wchar_t* opName) {
    if (paths.empty()) return ConfirmStatus::NotNeeded;
    if (!confirm || opts.quiet) return ConfirmStatus::NeedInteractive;

    ConfirmRequest req;
    req.paths  = paths;
    req.rule   = rule;
    req.reason = reason;
    req.batch  = paths.size() > 1;
    req.op     = opName;

    const bool yes = confirm(req);
    LogAudit(yes ? L"CONFIRM-YES" : L"CONFIRM-NO", rule, paths.front(), L"", opName, opts.caller);
    return yes ? ConfirmStatus::Approved : ConfirmStatus::Cancelled;
}

void Tally(BatchResult& batch) {
    batch.okCount = 0;
    batch.failCount = 0;
    batch.skipCount = 0;
    for (const auto& it : batch.items) {
        if (it.skipped) ++batch.skipCount;
        else if (it.ok) ++batch.okCount;
        else ++batch.failCount;
        if (it.rebootRequired) batch.anyReboot = true;
    }
}

BatchResult DoDelete(const std::vector<std::wstring>& paths, const ApplyOptions& opts,
                     const ConfirmFn& confirm, bool skipConfirm = false) {
    BatchResult batch;

    std::vector<PlanItem> plan;
    size_t count = 0;
    for (const auto& p : paths) BuildPlan(p, plan, count, opts.caller);

    size_t operableCount = 0;
    for (const auto& it : plan) {
        if (!it.deny) ++operableCount;
    }
    if (!skipConfirm && operableCount > kBatchConfirmLimit) {
        for (auto& it : plan) {
            if (!it.deny && !it.confirm) {
                it.confirm = true;
                it.rule = kBatchConfirmRule;
                it.reason = kBatchConfirmReason;
            }
        }
    }

    std::vector<std::wstring> confirmPaths;
    std::wstring confirmRule, confirmReason;
    if (!skipConfirm) {
        for (const auto& it : plan) {
            if (!it.confirm) continue;
            confirmPaths.push_back(it.path);
            if (confirmRule.empty()) confirmRule = it.rule;
            if (confirmReason.empty()) confirmReason = it.reason;
        }
    }

    const ConfirmStatus cs = skipConfirm
                                 ? ConfirmStatus::Approved
                                 : AskConfirmList(confirmPaths, confirmRule, confirmReason,
                                                  confirm, opts, L"Delete");
    if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
    if (cs == ConfirmStatus::Cancelled) batch.cancelled = true;
    const bool confirmed = (cs == ConfirmStatus::NotNeeded || cs == ConfirmStatus::Approved);

    for (const auto& it : plan) {
        ItemResult r;
        r.path = it.path;
        if (it.deny) {
            r.skipped = true;
            r.policyDenied = true;
            r.code = kExitPolicyDenied;
            r.rule = it.rule;
            r.message = it.reason;
            batch.items.push_back(r);
            continue;
        }
        if (it.confirm && !confirmed) {
            r.skipped = true;
            r.needConfirm = true;
            r.code = kExitNeedConfirm;
            r.rule = it.rule;
            r.message = (cs == ConfirmStatus::Cancelled)
                            ? L"用户取消了确认"
                            : L"需要二次确认，但当前无人可确认（quiet 模式）";
            batch.items.push_back(r);
            continue;
        }

        DeleteOutcome o = DeleteOne(it.path, it.dir, opts, confirm);
        r.ok             = o.ok;
        r.level          = o.level;
        r.code           = o.ok ? 0 : o.code;
        r.rule           = it.rule;
        r.message        = o.ok ? (o.reboot ? o.message : L"已删除") : o.message;
        r.rebootRequired = o.reboot;
        r.owners         = std::move(o.owners);
        batch.items.push_back(std::move(r));
    }

    Tally(batch);
    return batch;
}

// ---------------------------------------------------------------- 复制
bool EnsureCopyPolicyAllowed(const PolicyResult& pol, const std::wstring& path,
                             const wchar_t* tag, bool isDst,
                             const ApplyOptions& opts, const ConfirmFn& confirm,
                             bool* confirmApproved, DWORD* outErr, std::wstring* msg) {
    if (pol.Denied()) {
        LogAudit(L"DENY", PolicyGuard::RuleName(pol.ruleId), path, pol.canonical, tag, opts.caller);
        if (outErr) *outErr = ERROR_ACCESS_DENIED;
        if (msg) {
            *msg = (isDst ? L"目标路径受内置黑名单保护：" : L"源路径受内置黑名单保护：") + pol.reason;
        }
        return false;
    }
    if (pol.NeedsConfirm() && (!confirmApproved || !*confirmApproved)) {
        const ConfirmStatus cs = AskConfirmList({path}, PolicyGuard::RuleName(pol.ruleId),
                                                pol.reason, confirm, opts, tag);
        if (cs != ConfirmStatus::Approved && cs != ConfirmStatus::NotNeeded) {
            if (outErr) *outErr = ERROR_CANCELLED;
            if (msg) {
                *msg = (cs == ConfirmStatus::Cancelled)
                           ? L"用户取消了确认"
                           : L"需要二次确认，但当前无人可确认";
            }
            return false;
        }
        if (confirmApproved) *confirmApproved = true;
    }
    return true;
}

bool CopyOne(const std::wstring& src, const std::wstring& dst, const ApplyOptions& opts,
             const ConfirmFn& confirm, bool* confirmApproved, DWORD* outErr, std::wstring* msg) {
    if (outErr) *outErr = ERROR_SUCCESS;

    // 源与目标都必须过策略检查（防止复制覆盖受保护系统文件）
    PolicyResult dstPol = PolicyGuard::EvaluateDestination(dst);
    if (!EnsureCopyPolicyAllowed(dstPol, dst, L"CopyDst", true, opts, confirm,
                                 confirmApproved, outErr, msg)) {
        return false;
    }

    auto doCopy = [&]() -> bool {
        if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
        if (GetLastError() == ERROR_ACCESS_DENIED) {
            LockBreaker::ClearReadOnly(dst);
            if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
        }
        return false;
    };

    if (!doCopy()) {
        DWORD e = GetLastError();
        if (IsLockError(e)) {
            LockBreaker::CloseHandlesForPath(src, 3, nullptr, nullptr, false);
            if (!doCopy()) {
                e = GetLastError();
                if (opts.force && IsLockError(e)) {
                    std::set<DWORD> pids = CollectOwnerPids(src, false);
                    if (KillPidsWithConfirm(pids, opts, confirm, L"Copy", nullptr)) {
                        Sleep(100);
                        if (doCopy()) e = ERROR_SUCCESS;
                        else e = GetLastError();
                    }
                }
            } else {
                e = ERROR_SUCCESS;
            }
        }
        if (e != ERROR_SUCCESS) {
            if (outErr) *outErr = e;
            if (msg) *msg = L"复制失败：" + ErrorWithCode(e);
            return false;
        }
    }

    // 保留时间戳与属性（清除只读后再写时间戳，避免已存在的只读目标无法 SetFileTime）
    LockBreaker::ClearReadOnly(dst);
    HANDLE hs = CreateFileW(src.c_str(), FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (hs != INVALID_HANDLE_VALUE) {
        FILETIME c, a, w;
        if (GetFileTime(hs, &c, &a, &w)) {
            HANDLE hd = CreateFileW(dst.c_str(), FILE_WRITE_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (hd != INVALID_HANDLE_VALUE) {
                SetFileTime(hd, &c, &a, &w);
                CloseHandle(hd);
            }
        }
        CloseHandle(hs);
    }
    DWORD attr = GetFileAttributesW(src.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        constexpr DWORD kCopyableAttrs = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                                         FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE;
        SetFileAttributesW(dst.c_str(), attr & kCopyableAttrs);
    }
    return true;
}

bool CopyTree(const std::wstring& src, const std::wstring& dst, const ApplyOptions& opts,
              const ConfirmFn& confirm, bool* confirmApproved, DWORD* outErr, std::wstring* msg) {
    if (outErr) *outErr = ERROR_SUCCESS;

    if (IsSameOrDescendant(dst, src)) {
        if (outErr) *outErr = ERROR_INVALID_PARAMETER;
        if (msg) *msg = L"不能将目录复制到自身或其子目录中";
        return false;
    }

    PolicyResult srcPol = PolicyGuard::Evaluate(src);
    if (!EnsureCopyPolicyAllowed(srcPol, src, L"CopyTree", false, opts, confirm,
                                 confirmApproved, outErr, msg)) {
        return false;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fad)) {
        const DWORD e = GetLastError();
        if (outErr) *outErr = e;
        if (msg) *msg = L"源路径不存在（" + ErrorWithCode(e) + L"）";
        return false;
    }
    const bool isDir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool reparse = (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

    if (isDir && reparse) {
        // 不跟踪目录符号链接/联接点（避免跨卷循环或绕过黑名单），也不对其误调 CopyFileW
        if (outErr) *outErr = ERROR_NOT_SUPPORTED;
        if (msg) *msg = L"不支持复制目录符号链接或联接点";
        return false;
    }
    if (!isDir) return CopyOne(src, dst, opts, confirm, confirmApproved, outErr, msg);

    PolicyResult dstPol = PolicyGuard::EvaluateDestination(dst);
    if (!EnsureCopyPolicyAllowed(dstPol, dst, L"CopyDst", true, opts, confirm,
                                 confirmApproved, outErr, msg)) {
        return false;
    }

    if (!CreateDirectoryW(dst.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        const DWORD e = GetLastError();
        if (outErr) *outErr = e;
        if (msg) *msg = L"创建目录失败：" + ErrorWithCode(e);
        return false;
    }
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(JoinPath(src, L"*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return true;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (!CopyTree(JoinPath(src, fd.cFileName), JoinPath(dst, fd.cFileName),
                      opts, confirm, confirmApproved, outErr, msg)) {
            FindClose(find);
            return false;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return true;
}

struct EvaluatedEntry {
    std::wstring path;
    std::wstring dst;
    PolicyResult pol;
    PolicyResult dstPol;
    bool         hasDst       = false;
    bool         batchConfirm = false;
};

void ApplyBatchCountConfirm(std::vector<EvaluatedEntry>& entries,
                            std::vector<std::wstring>& confirmPaths,
                            std::wstring& confirmRule,
                            std::wstring& confirmReason) {
    size_t operableCount = 0;
    for (const auto& e : entries) {
        const bool denied = e.pol.Denied() || (e.hasDst && e.dstPol.Denied());
        if (!denied) ++operableCount;
    }
    if (operableCount <= kBatchConfirmLimit) return;

    for (auto& e : entries) {
        const bool denied = e.pol.Denied() || (e.hasDst && e.dstPol.Denied());
        if (denied) continue;
        const bool alreadyConfirm = e.pol.NeedsConfirm() || (e.hasDst && e.dstPol.NeedsConfirm());
        if (!alreadyConfirm) {
            e.batchConfirm = true;
            confirmPaths.push_back(e.path);
        }
    }
    if (confirmRule.empty()) {
        confirmRule = kBatchConfirmRule;
        confirmReason = kBatchConfirmReason;
    }
}

}  // namespace

BatchResult FileOps::Unlock(const std::vector<std::wstring>& paths, const ApplyOptions& opts,
                            const ConfirmFn& confirm) {
    BatchResult batch;
    std::vector<EvaluatedEntry> entries;
    entries.reserve(paths.size());
    std::vector<std::wstring> confirmPaths;
    std::wstring confirmRule, confirmReason;

    for (const auto& p : paths) {
        EvaluatedEntry e;
        e.path = p;
        e.pol = PolicyGuard::Evaluate(p);
        if (e.pol.NeedsConfirm()) {
            confirmPaths.push_back(p);
            if (confirmRule.empty()) confirmRule = PolicyGuard::RuleName(e.pol.ruleId);
            if (confirmReason.empty()) confirmReason = e.pol.reason;
        }
        entries.push_back(std::move(e));
    }

    ApplyBatchCountConfirm(entries, confirmPaths, confirmRule, confirmReason);

    const ConfirmStatus cs = AskConfirmList(confirmPaths, confirmRule, confirmReason,
                                            confirm, opts, L"Unlock");
    if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
    if (cs == ConfirmStatus::Cancelled) batch.cancelled = true;
    const bool confirmed = (cs == ConfirmStatus::NotNeeded || cs == ConfirmStatus::Approved);

    for (const auto& e : entries) {
        ItemResult r;
        r.path = e.path;

        if (e.pol.Denied()) {
            r.code = kExitPolicyDenied;
            r.policyDenied = true;
            r.rule = PolicyGuard::RuleName(e.pol.ruleId);
            r.message = e.pol.reason;
            r.skipped = true;
            LogAudit(L"DENY", r.rule, e.path, e.pol.canonical, L"Unlock", opts.caller);
            batch.items.push_back(std::move(r));
            continue;
        }
        if ((e.pol.NeedsConfirm() || e.batchConfirm) && !confirmed) {
            r.skipped = true;
            r.needConfirm = true;
            r.code = kExitNeedConfirm;
            r.rule = e.pol.NeedsConfirm() ? PolicyGuard::RuleName(e.pol.ruleId) : kBatchConfirmRule;
            r.message = (cs == ConfirmStatus::Cancelled) ? L"用户取消了确认"
                                                         : L"需要二次确认，但当前无人可确认";
            batch.items.push_back(std::move(r));
            continue;
        }

        std::vector<DWORD> pids;
        DWORD err = ERROR_SUCCESS;
        const DWORD uAttr = GetFileAttributesW(e.path.c_str());
        const bool  uIsDir = uAttr != INVALID_FILE_ATTRIBUTES && (uAttr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        int closed = LockBreaker::CloseHandlesForPath(e.path, 3, &pids, &err, uIsDir);
        r.closedHandles = closed;
        for (auto& s : LockBreaker::DescribeProcesses(pids)) r.owners.push_back(std::move(s));

        bool killedAny = false;
        if (opts.force) {
            std::set<DWORD> remain = CollectOwnerPids(e.path, uIsDir);
            if (!remain.empty()) {
                killedAny = KillPidsWithConfirm(remain, opts, confirm, L"Unlock", &r.owners);
            }
        }

        if (killedAny) {
            r.ok = true;
            r.level = 4;
            r.message = closed > 0
                            ? (L"已关闭 " + std::to_wstring(closed) + L" 个句柄并终止残留占用进程")
                            : L"已终止占用进程";
        } else if (closed > 0) {
            r.ok = true;
            r.level = 2;
            r.message = L"已关闭 " + std::to_wstring(closed) + L" 个句柄";
            if (uIsDir) r.message += L"（含目录内的子项）";
        } else if (err != ERROR_SUCCESS) {
            r.ok = false;
            r.level = 2;
            r.code = err;
            r.message = L"解锁失败：" + ErrorWithCode(err);
        } else {
            r.ok = true;
            r.level = 2;
            r.message = L"没有找到可关闭的句柄";
        }
        batch.items.push_back(std::move(r));
    }
    Tally(batch);
    return batch;
}

BatchResult FileOps::Delete(const std::vector<std::wstring>& paths, const ApplyOptions& opts,
                            const ConfirmFn& confirm) {
    return DoDelete(paths, opts, confirm);
}

BatchResult FileOps::Rename(const std::wstring& path, const std::wstring& newName,
                            const ApplyOptions& opts, const ConfirmFn& confirm) {
    BatchResult batch;
    ItemResult r;
    r.path = path;

    if (!IsValidFileName(newName)) {
        r.code = ERROR_INVALID_NAME;
        r.message = L"新名称非法：不能为空、不能为 . / ..，也不能包含路径分隔符或非法字符";
        batch.items.push_back(std::move(r));
        Tally(batch);
        return batch;
    }

    const std::wstring norm = PathResolver::Normalize(path);
    const size_t slash = norm.find_last_of(L'\\');
    const std::wstring dest = (slash == std::wstring::npos ? std::wstring() : norm.substr(0, slash + 1)) + newName;

    PolicyResult pol = PolicyGuard::Evaluate(path);
    PolicyResult dstPol = PolicyGuard::EvaluateDestination(dest);
    if (pol.Denied() || dstPol.Denied()) {
        const PolicyResult& hit = pol.Denied() ? pol : dstPol;
        r.skipped = true;
        r.policyDenied = true;
        r.code = kExitPolicyDenied;
        r.rule = PolicyGuard::RuleName(hit.ruleId);
        r.message = hit.reason;
        LogAudit(L"DENY", r.rule, hit.target, hit.canonical, L"Rename", opts.caller);
        batch.items.push_back(std::move(r));
        Tally(batch);
        return batch;
    }
    if (pol.NeedsConfirm() || dstPol.NeedsConfirm()) {
        const PolicyResult& hit = pol.NeedsConfirm() ? pol : dstPol;
        const ConfirmStatus cs = AskConfirmList({path}, PolicyGuard::RuleName(hit.ruleId),
                                                hit.reason, confirm, opts, L"Rename");
        if (cs != ConfirmStatus::Approved && cs != ConfirmStatus::NotNeeded) {
            r.skipped = true;
            r.needConfirm = true;
            r.code = kExitNeedConfirm;
            r.rule = PolicyGuard::RuleName(hit.ruleId);
            if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
            else batch.cancelled = true;
            r.message = (cs == ConfirmStatus::Cancelled) ? L"用户取消了确认"
                                                         : L"需要二次确认，但当前无人可确认";
            batch.items.push_back(std::move(r));
            Tally(batch);
            return batch;
        }
    }

    // 目录改名会连带检查整棵子树：子项里有任何打开的对象都会被拒，所以这里必须走子树模式
    const DWORD attr = GetFileAttributesW(norm.c_str());
    const bool  isDir = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;

    auto describeOwners = [&r](const std::vector<HandleOwner>& owners) {
        std::vector<DWORD> pids;
        for (const auto& o : owners) pids.push_back(o.proc.pid);
        for (auto& s : LockBreaker::DescribeProcesses(pids)) r.owners.push_back(std::move(s));
    };

    DWORD lastErr = 0;
    int usedLevel = 0;

    // Level 0：直接改名
    if (MoveFileExW(norm.c_str(), dest.c_str(), 0)) {
        r.ok = true;
        r.level = 0;
        r.message = L"已重命名为 " + newName;
    } else {
        lastErr = GetLastError();
        // Level 2：仅在锁/访问冲突时关闭句柄后重试
        if (IsLockError(lastErr)) {
            std::vector<DWORD> pids;
            r.closedHandles = LockBreaker::CloseHandlesForPath(norm, 3, &pids, nullptr, isDir);
            if (r.closedHandles > 0) {
                for (auto& s : LockBreaker::DescribeProcesses(pids)) r.owners.push_back(std::move(s));
            }
            usedLevel = 2;
            Sleep(80);
            if (MoveFileExW(norm.c_str(), dest.c_str(), 0)) {
                r.ok = true;
                r.level = 2;
                r.message = L"已重命名为 " + newName;
            } else {
                lastErr = GetLastError();
            }
        }
        // Level 4：强制模式终止占用进程（按 PID 去重并走高危进程确认）
        if (!r.ok && opts.force && IsLockError(lastErr)) {
            std::set<DWORD> pids = CollectOwnerPids(norm, isDir);
            if (KillPidsWithConfirm(pids, opts, confirm, L"Rename", &r.owners)) {
                usedLevel = 4;
                Sleep(100);
                if (MoveFileExW(norm.c_str(), dest.c_str(), 0)) {
                    r.ok = true;
                    r.level = 4;
                    r.message = L"已重命名为 " + newName;
                } else {
                    lastErr = GetLastError();
                }
            }
        }
    }

    if (!r.ok) {
        if (opts.allowReboot && RebootScheduler::ScheduleMove(norm, dest, nullptr)) {
            r.ok = true;
            r.rebootRequired = true;
            r.level = 5;
            r.message = L"改名已排队到重启后执行";
        } else {
            r.code = lastErr;
            r.level = usedLevel;
            r.message = L"改名失败：" + ErrorWithCode(lastErr);
            if (r.owners.empty()) describeOwners(HandleScanner::FindOwners(norm, nullptr, nullptr, isDir));
            if (isDir && lastErr == ERROR_ACCESS_DENIED && !r.owners.empty()) {
                r.message += L"。目录内的子项仍被占用，改名会连带失败，请先释放上面列出的进程";
            } else if (isDir && lastErr == ERROR_ACCESS_DENIED) {
                r.message += L"。目录本身没有被占用，可能是 ACL 或文件系统过滤驱动拦截";
            }
        }
    }
    batch.items.push_back(std::move(r));
    Tally(batch);
    return batch;
}

BatchResult FileOps::Move(const std::vector<std::wstring>& paths, const std::wstring& destDir,
                          const ApplyOptions& opts, const ConfirmFn& confirm) {
    BatchResult batch;
    const std::wstring normDestDir = PathResolver::Normalize(destDir);

    std::vector<EvaluatedEntry> entries;
    entries.reserve(paths.size());
    std::vector<std::wstring> confirmPaths;
    std::wstring confirmRule, confirmReason;

    for (const auto& p : paths) {
        EvaluatedEntry e;
        e.path = p;
        const std::wstring src = PathResolver::Normalize(p);
        e.dst = JoinPath(normDestDir, BaseName(src));
        e.hasDst = true;
        e.pol = PolicyGuard::Evaluate(p);
        e.dstPol = PolicyGuard::EvaluateDestination(e.dst);
        if (!e.pol.Denied() && !e.dstPol.Denied() && (e.pol.NeedsConfirm() || e.dstPol.NeedsConfirm())) {
            const PolicyResult& hit = e.pol.NeedsConfirm() ? e.pol : e.dstPol;
            confirmPaths.push_back(p);
            if (confirmRule.empty()) confirmRule = PolicyGuard::RuleName(hit.ruleId);
            if (confirmReason.empty()) confirmReason = hit.reason;
        }
        entries.push_back(std::move(e));
    }

    ApplyBatchCountConfirm(entries, confirmPaths, confirmRule, confirmReason);

    const ConfirmStatus cs = AskConfirmList(confirmPaths, confirmRule, confirmReason,
                                            confirm, opts, L"Move");
    if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
    if (cs == ConfirmStatus::Cancelled) batch.cancelled = true;
    const bool confirmed = (cs == ConfirmStatus::NotNeeded || cs == ConfirmStatus::Approved);

    for (const auto& e : entries) {
        ItemResult r;
        r.path = e.path;

        if (e.pol.Denied() || e.dstPol.Denied()) {
            const PolicyResult& hit = e.pol.Denied() ? e.pol : e.dstPol;
            r.skipped = true;
            r.policyDenied = true;
            r.code = kExitPolicyDenied;
            r.rule = PolicyGuard::RuleName(hit.ruleId);
            r.message = hit.reason;
            LogAudit(L"DENY", r.rule, hit.target, hit.canonical, L"Move", opts.caller);
            batch.items.push_back(std::move(r));
            continue;
        }
        if ((e.pol.NeedsConfirm() || e.dstPol.NeedsConfirm() || e.batchConfirm) && !confirmed) {
            r.skipped = true;
            r.needConfirm = true;
            r.code = kExitNeedConfirm;
            r.rule = e.pol.NeedsConfirm()
                         ? PolicyGuard::RuleName(e.pol.ruleId)
                         : (e.dstPol.NeedsConfirm() ? PolicyGuard::RuleName(e.dstPol.ruleId)
                                                    : kBatchConfirmRule);
            r.message = (cs == ConfirmStatus::Cancelled) ? L"用户取消了确认"
                                                         : L"需要二次确认，但当前无人可确认";
            batch.items.push_back(std::move(r));
            continue;
        }

        const std::wstring src = PathResolver::Normalize(e.path);
        const std::wstring& dst = e.dst;
        if (IsSameOrDescendant(dst, src)) {
            r.code = ERROR_INVALID_PARAMETER;
            r.message = L"不能将目录移动到自身或其子目录中";
            batch.items.push_back(std::move(r));
            continue;
        }

        const DWORD srcAttr = GetFileAttributesW(src.c_str());
        const bool  srcIsDir = srcAttr != INVALID_FILE_ATTRIBUTES && (srcAttr & FILE_ATTRIBUTE_DIRECTORY) != 0;

        bool moved = MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED) != FALSE;
        DWORD lastErr = moved ? 0 : GetLastError();
        bool crossVolumeDir = false;
        std::wstring crossVolumeMsg;

        // 跨卷移动目录：Windows 的 MoveFileExW(MOVEFILE_COPY_ALLOWED) 不支持目录跨卷，
        // 必须直接回退为 CopyTree + Delete（跳过重复确认），且绝不落入同卷 MoveFileExW 重试。
        if (!moved && srcIsDir && lastErr == ERROR_NOT_SAME_DEVICE) {
            crossVolumeDir = true;
            DWORD copyErr = 0;
            std::wstring copyMsg;
            bool subConfirmed = (cs == ConfirmStatus::Approved);
            if (CopyTree(src, dst, opts, confirm, &subConfirmed, &copyErr, &copyMsg)) {
                BatchResult delRes = DoDelete({src}, opts, confirm, true);
                if (delRes.failCount == 0 && delRes.skipCount == 0) {
                    moved = true;
                    r.level = 2;
                    r.rebootRequired = delRes.anyReboot;
                } else {
                    DWORD delErr = ERROR_ACCESS_DENIED;
                    for (const auto& di : delRes.items) {
                        if (!di.ok || di.skipped) {
                            if (di.code != 0) delErr = di.code;
                            if (!di.message.empty() && crossVolumeMsg.empty()) crossVolumeMsg = di.message;
                            if (di.code != 0) break;
                        }
                    }
                    lastErr = delErr;
                    if (crossVolumeMsg.empty()) {
                        crossVolumeMsg = L"已复制到目标卷，但清理源目录失败：" + ErrorWithCode(lastErr);
                    } else {
                        crossVolumeMsg = L"已复制到目标卷，但清理源目录失败：" + crossVolumeMsg;
                    }
                }
            } else {
                lastErr = copyErr ? copyErr : ERROR_NOT_SAME_DEVICE;
                crossVolumeMsg = copyMsg;
            }
        }

        if (!moved && !crossVolumeDir && IsLockError(lastErr)) {
            std::vector<DWORD> pids;
            r.closedHandles = LockBreaker::CloseHandlesForPath(src, 3, &pids, nullptr, srcIsDir);
            if (!pids.empty()) {
                for (auto& s : LockBreaker::DescribeProcesses(pids)) r.owners.push_back(std::move(s));
            }
            moved = MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED) != FALSE;
            if (moved) r.level = 2;
            else lastErr = GetLastError();
        }
        if (!moved && !crossVolumeDir && opts.force && IsLockError(lastErr)) {
            std::set<DWORD> pids = CollectOwnerPids(src, srcIsDir);
            if (KillPidsWithConfirm(pids, opts, confirm, L"Move", &r.owners)) {
                Sleep(100);
                moved = MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED) != FALSE;
                if (moved) r.level = 4;
                else lastErr = GetLastError();
            }
        }
        if (!moved && !crossVolumeDir && opts.allowReboot) {
            if (RebootScheduler::ScheduleMove(src, dst, nullptr)) {
                r.ok = true;
                r.rebootRequired = true;
                r.level = 5;
                r.message = L"移动已排队到重启后执行";
                batch.items.push_back(std::move(r));
                continue;
            }
        }

        if (moved) {
            r.ok = true;
            r.level = r.level < 0 ? 0 : r.level;
            r.message = L"已移动到 " + dst;
        } else {
            r.code = lastErr;
            r.message = !crossVolumeMsg.empty() ? crossVolumeMsg : (L"移动失败：" + ErrorWithCode(lastErr));
            if (srcIsDir && r.owners.empty()) {
                std::vector<DWORD> pids;
                for (const auto& o : HandleScanner::FindOwners(src, nullptr, nullptr, true)) {
                    pids.push_back(o.proc.pid);
                }
                if (!pids.empty()) {
                    r.message += L"。目录内的子项仍被占用";
                    for (auto& s : LockBreaker::DescribeProcesses(pids)) r.owners.push_back(std::move(s));
                }
            }
        }
        batch.items.push_back(std::move(r));
    }
    Tally(batch);
    return batch;
}

BatchResult FileOps::Copy(const std::vector<std::wstring>& paths, const std::wstring& destDir,
                          const ApplyOptions& opts, const ConfirmFn& confirm) {
    BatchResult batch;
    const std::wstring normDestDir = PathResolver::Normalize(destDir);

    std::vector<EvaluatedEntry> entries;
    entries.reserve(paths.size());
    std::vector<std::wstring> confirmPaths;
    std::wstring confirmRule, confirmReason;

    for (const auto& p : paths) {
        EvaluatedEntry e;
        e.path = p;
        const std::wstring src = PathResolver::Normalize(p);
        e.dst = JoinPath(normDestDir, BaseName(src));
        e.hasDst = true;
        e.pol = PolicyGuard::Evaluate(p);
        e.dstPol = PolicyGuard::EvaluateDestination(e.dst);
        if (!e.pol.Denied() && !e.dstPol.Denied() && (e.pol.NeedsConfirm() || e.dstPol.NeedsConfirm())) {
            const PolicyResult& hit = e.pol.NeedsConfirm() ? e.pol : e.dstPol;
            confirmPaths.push_back(p);
            if (confirmRule.empty()) confirmRule = PolicyGuard::RuleName(hit.ruleId);
            if (confirmReason.empty()) confirmReason = hit.reason;
        }
        entries.push_back(std::move(e));
    }

    ApplyBatchCountConfirm(entries, confirmPaths, confirmRule, confirmReason);

    const ConfirmStatus cs = AskConfirmList(confirmPaths, confirmRule, confirmReason,
                                            confirm, opts, L"Copy");
    if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
    if (cs == ConfirmStatus::Cancelled) batch.cancelled = true;
    const bool confirmed = (cs == ConfirmStatus::NotNeeded || cs == ConfirmStatus::Approved);

    for (const auto& e : entries) {
        ItemResult r;
        r.path = e.path;

        if (e.pol.Denied() || e.dstPol.Denied()) {
            const PolicyResult& hit = e.pol.Denied() ? e.pol : e.dstPol;
            r.skipped = true;
            r.policyDenied = true;
            r.code = kExitPolicyDenied;
            r.rule = PolicyGuard::RuleName(hit.ruleId);
            r.message = hit.reason;
            LogAudit(L"DENY", r.rule, hit.target, hit.canonical, L"Copy", opts.caller);
            batch.items.push_back(std::move(r));
            continue;
        }
        if ((e.pol.NeedsConfirm() || e.dstPol.NeedsConfirm() || e.batchConfirm) && !confirmed) {
            r.skipped = true;
            r.needConfirm = true;
            r.code = kExitNeedConfirm;
            r.rule = e.pol.NeedsConfirm()
                         ? PolicyGuard::RuleName(e.pol.ruleId)
                         : (e.dstPol.NeedsConfirm() ? PolicyGuard::RuleName(e.dstPol.ruleId)
                                                    : kBatchConfirmRule);
            r.message = (cs == ConfirmStatus::Cancelled) ? L"用户取消了确认"
                                                         : L"需要二次确认，但当前无人可确认";
            batch.items.push_back(std::move(r));
            continue;
        }

        const std::wstring src = PathResolver::Normalize(e.path);
        DWORD copyErr = 0;
        std::wstring msg;
        bool subConfirmed = (cs == ConfirmStatus::Approved);
        if (CopyTree(src, e.dst, opts, confirm, &subConfirmed, &copyErr, &msg)) {
            r.ok = true;
            r.level = 0;
            r.message = L"已复制到 " + e.dst;
        } else {
            r.code = copyErr ? copyErr : ERROR_GEN_FAILURE;
            r.message = msg.empty() ? (L"复制失败：" + ErrorWithCode(r.code)) : msg;
        }
        batch.items.push_back(std::move(r));
    }
    Tally(batch);
    return batch;
}

}  // namespace ul
