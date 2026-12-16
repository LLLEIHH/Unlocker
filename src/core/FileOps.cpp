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

bool IsReservedDeviceName(const std::wstring& name) {
    const size_t dot = name.find(L'.');
    const std::wstring stem = ToUpper(dot == std::wstring::npos ? name : name.substr(0, dot));
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL") return true;
    if (stem.size() == 4 &&
        (stem.compare(0, 3, L"COM") == 0 || stem.compare(0, 3, L"LPT") == 0) &&
        stem[3] >= L'1' && stem[3] <= L'9') {
        return true;
    }
    return false;
}

bool IsValidFileName(const std::wstring& name) {
    if (name.empty() || name == L"." || name == L"..") return false;
    if (name.back() == L' ' || name.back() == L'.') return false;
    for (wchar_t c : name) {
        if (c < 0x20 || c == L'\\' || c == L'/' || c == L':' || c == L'*' ||
            c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            return false;
        }
    }
    if (IsReservedDeviceName(name)) return false;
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

bool IsCancelled(const ApplyOptions& opts) {
    return opts.cancel && opts.cancel->load(std::memory_order_acquire);
}

std::map<DWORD, std::wstring> CollectOwnerTargets(const std::wstring& path, bool isDir,
                                                  std::atomic<bool>* cancel) {
    std::map<DWORD, std::wstring> targets;
    if (cancel && cancel->load(std::memory_order_acquire)) return targets;
    std::vector<DWORD> skipped;
    for (const auto& o : HandleScanner::FindOwners(path, &skipped, cancel, isDir)) {
        auto it = targets.find(o.proc.pid);
        if (it == targets.end()) {
            targets.emplace(o.proc.pid, o.proc.fullPath);
        } else if (it->second.empty() && !o.proc.fullPath.empty()) {
            it->second = o.proc.fullPath;
        }
    }
    if (!isDir && !(cancel && cancel->load(std::memory_order_acquire))) {
        bool resolved = false;
        std::wstring canon = PathResolver::CanonicalPath(path, &resolved);
        if (canon.empty()) canon = PathResolver::Normalize(path);
        for (DWORD pid : HandleScanner::FindImageMappers(canon, cancel)) {
            if (targets.find(pid) == targets.end()) {
                KillCheckResult chk = LockBreaker::InspectProcessForKill(pid, L"");
                targets.emplace(pid, chk.fullPath);
            }
        }
    }
    return targets;
}

// 统一复用 InspectProcessForKill + KillProcessVerified：
// 1) 记录并核对完整映像路径，杜绝用户思考确认期间的 PID 复用误杀；
// 2) 对 svchost/explorer 及全部 Windows 系统目录进程（BL-016）强制二次确认（quiet 下绝不静默强杀）。
bool KillPidsWithConfirm(const std::map<DWORD, std::wstring>& targets, const ApplyOptions& opts,
                         const ConfirmFn& confirm, const wchar_t* opName,
                         std::vector<std::wstring>* ownersOut) {
    if (targets.empty() || IsCancelled(opts)) return false;

    struct KillCandidate {
        DWORD        pid = 0;
        std::wstring name;
        std::wstring fullPath;
        bool         highRisk = false;
    };

    std::vector<KillCandidate> candidates;
    std::vector<std::wstring> confirmNames;
    for (const auto& [pid, expectedImage] : targets) {
        if (IsCancelled(opts)) return false;
        KillCheckResult chk = LockBreaker::InspectProcessForKill(pid, expectedImage);
        if (!chk.allowed) {
            if (ownersOut && !chk.message.empty()) ownersOut->push_back(chk.message);
            continue;
        }
        KillCandidate cand{ pid, chk.name, chk.fullPath, chk.highRiskProc };
        if (cand.highRisk) {
            confirmNames.push_back(cand.name + L" (PID " + std::to_wstring(pid) + L") — " + cand.fullPath);
        }
        candidates.push_back(std::move(cand));
    }

    if (candidates.empty() || IsCancelled(opts)) return false;

    bool confirmHighRiskProc = false;
    if (!confirmNames.empty() && confirm && !opts.quiet) {
        ConfirmRequest req;
        req.paths  = confirmNames;
        req.rule   = L"PROC-CONFIRM";
        req.reason = L"终止系统进程（svchost.exe / explorer.exe 或 Windows 目录下的进程）可能影响系统服务或桌面外壳，请确认是否继续";
        req.batch  = confirmNames.size() > 1;
        req.op     = opName;
        confirmHighRiskProc = confirm(req);
        LogAudit(confirmHighRiskProc ? L"CONFIRM-YES" : L"CONFIRM-NO", req.rule,
                 confirmNames.front(), L"", opName, opts.caller);
    }

    bool killedAny = false;
    for (const auto& cand : candidates) {
        if (IsCancelled(opts)) break;
        if (cand.highRisk && !confirmHighRiskProc) {
            if (ownersOut) {
                ownersOut->push_back(cand.name + L" (PID " + std::to_wstring(cand.pid) +
                                     L") 属于系统进程，未获确认已跳过");
            }
            continue;
        }
        std::wstring msg;
        bool polDenied = false;
        if (LockBreaker::KillProcessVerified(cand.pid, cand.fullPath, true, &msg, &polDenied)) {
            killedAny = true;
        }
        if (ownersOut && !msg.empty()) ownersOut->push_back(std::move(msg));
    }
    return killedAny;
}

void BuildPlan(const std::wstring& path, std::vector<PlanItem>& plan, size_t& count,
               bool& truncated, const ApplyOptions& opts) {
    if (IsCancelled(opts)) return;
    if (count >= kMaxPlanItems) {
        truncated = true;
        return;
    }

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
        LogAudit(L"DENY", item.rule, path, pol.canonical, L"DeletePlan", opts.caller);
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
                if (IsCancelled(opts)) break;
                if (count >= kMaxPlanItems) {
                    truncated = true;
                    break;
                }
                BuildPlan(JoinPath(path, fd.cFileName), plan, count, truncated, opts);
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
    }

    if (IsCancelled(opts)) return;
    if (count >= kMaxPlanItems) {
        truncated = true;
        return;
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
                        const ConfirmFn& confirm, bool allowDirRebootIfNotEmpty = false) {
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

    // 不存在的目标不再做全系统句柄扫描或排重启
    if (lastErr == ERROR_FILE_NOT_FOUND || lastErr == ERROR_PATH_NOT_FOUND) {
        out.ok = false;
        out.message = ErrorWithCode(out.code);
        return out;
    }

    // 目录非空（子项被黑名单跳过、失败或待重启）：关句柄/杀进程无法清空目录，
    // 仅当全部遗留子项都已排队重启删除时，才把父目录顺次排进重启队列（SMSS 按 FIFO 依次删空后删目录）。
    if (isDir && lastErr == ERROR_DIR_NOT_EMPTY) {
        if (opts.allowReboot && allowDirRebootIfNotEmpty && !IsCancelled(opts)) {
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
        out.message = ErrorWithCode(out.code) + L"。目录内还有未能删除的项目。";
        return out;
    }

    // Level 1：POSIX 语义删除（只读属性 + 假性占用）
    if (!isDir && IsLockError(lastErr)) {
        DWORD posixErr = 0;
        if (LockBreaker::PosixDelete(path, &posixErr)) { out.ok = true; out.level = 1; return out; }
        if (posixErr) out.code = posixErr;
    }

    // Level 2：仅在锁/访问冲突时关闭远程句柄后重试
    if (IsLockError(out.code) && !IsCancelled(opts)) {
        std::vector<DWORD> pids;
        DWORD closeErr = 0;
        int closed = LockBreaker::CloseHandlesForPath(path, 3, &pids, &closeErr, isDir, opts.cancel);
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

    // Level 4：终止持有进程（含仅映像映射的 EXE/DLL；按映像核验防 PID 复用，系统进程二次确认）
    if (opts.force && IsLockError(out.code) && !IsCancelled(opts)) {
        auto targets = CollectOwnerTargets(path, isDir, opts.cancel);
        if (KillPidsWithConfirm(targets, opts, confirm, L"Delete", &out.owners)) {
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

    // Level 5：重启兜底（仅对锁/访问冲突生效，不对非锁错误误排重启）
    if (opts.allowReboot && IsLockError(out.code) && !IsCancelled(opts)) {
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
    if (IsCancelled(opts)) return ConfirmStatus::Cancelled;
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

struct ConfirmCollector {
    std::vector<std::wstring> paths;
    std::vector<std::wstring> rules;
    std::vector<std::wstring> reasons;

    void AddRule(const std::wstring& rule, const std::wstring& reason) {
        if (!rule.empty() && std::find(rules.begin(), rules.end(), rule) == rules.end()) {
            rules.push_back(rule);
        }
        if (!reason.empty() && std::find(reasons.begin(), reasons.end(), reason) == reasons.end()) {
            reasons.push_back(reason);
        }
    }

    void Add(const std::wstring& path, const std::wstring& rule, const std::wstring& reason) {
        paths.push_back(path);
        AddRule(rule, reason);
    }

    std::wstring JoinedRules() const {
        std::wstring out;
        for (size_t i = 0; i < rules.size(); ++i) {
            if (i) out += L" + ";
            out += rules[i];
        }
        return out;
    }

    std::wstring JoinedReasons() const {
        std::wstring out;
        for (size_t i = 0; i < reasons.size(); ++i) {
            if (i) out += L"；";
            out += reasons[i];
        }
        return out;
    }
};

BatchResult DoDelete(const std::vector<std::wstring>& paths, const ApplyOptions& opts,
                     const ConfirmFn& confirm, bool skipConfirm = false) {
    BatchResult batch;

    std::vector<PlanItem> plan;
    size_t count = 0;
    bool planTruncated = false;
    for (const auto& p : paths) {
        if (IsCancelled(opts)) {
            batch.cancelled = true;
            return batch;
        }
        BuildPlan(p, plan, count, planTruncated, opts);
    }
    if (IsCancelled(opts)) {
        batch.cancelled = true;
        return batch;
    }

    size_t operableCount = 0;
    for (const auto& it : plan) {
        if (!it.deny) ++operableCount;
    }
    const bool overBatchLimit = !skipConfirm && operableCount > kBatchConfirmLimit;
    if (overBatchLimit) {
        for (auto& it : plan) {
            if (!it.deny && !it.confirm) {
                it.confirm = true;
                it.rule = kBatchConfirmRule;
                it.reason = kBatchConfirmReason;
            }
        }
    }

    ConfirmCollector cc;
    if (!skipConfirm) {
        for (const auto& it : plan) {
            if (!it.confirm) continue;
            cc.Add(it.path, it.rule, it.reason);
        }
        if (overBatchLimit) cc.AddRule(kBatchConfirmRule, kBatchConfirmReason);
    }

    const ConfirmStatus cs = skipConfirm
                                 ? ConfirmStatus::Approved
                                 : AskConfirmList(cc.paths, cc.JoinedRules(), cc.JoinedReasons(),
                                                  confirm, opts, L"Delete");
    if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
    if (cs == ConfirmStatus::Cancelled) batch.cancelled = true;
    const bool confirmed = (cs == ConfirmStatus::NotNeeded || cs == ConfirmStatus::Approved);

    for (const auto& it : plan) {
        if (IsCancelled(opts)) {
            batch.cancelled = true;
            break;
        }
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

        bool allowDirReboot = false;
        if (it.dir && opts.allowReboot) {
            const std::wstring dirPrefix =
                (!it.path.empty() && it.path.back() == L'\\') ? it.path : (it.path + L"\\");
            bool hasRebootChild = false;
            bool hasUnsolvedChild = false;
            for (const auto& prev : batch.items) {
                if (IStartsWith(prev.path, dirPrefix)) {
                    if (prev.rebootRequired) hasRebootChild = true;
                    if (!prev.ok || prev.skipped) hasUnsolvedChild = true;
                }
            }
            allowDirReboot = hasRebootChild && !hasUnsolvedChild;
        }

        DeleteOutcome o = DeleteOne(it.path, it.dir, opts, confirm, allowDirReboot);
        r.ok             = o.ok;
        r.level          = o.level;
        r.code           = o.ok ? 0 : o.code;
        r.rule           = it.rule;
        r.message        = o.ok ? (o.reboot ? o.message : L"已删除") : o.message;
        r.rebootRequired = o.reboot;
        r.owners         = std::move(o.owners);
        batch.items.push_back(std::move(r));
    }

    if (planTruncated && !batch.cancelled) {
        LogW(L"删除计划超过单批上限（200000 项），剩余目录子项未展开");
        ItemResult trunc;
        trunc.path = paths.empty() ? std::wstring() : paths.front();
        trunc.ok = false;
        trunc.code = ERROR_INSUFFICIENT_BUFFER;
        trunc.message = L"目录子项数量超过单批上限（200000），剩余项目未删除，请分批或再次执行";
        batch.items.push_back(std::move(trunc));
    }

    Tally(batch);
    return batch;
}

// ---------------------------------------------------------------- 复制
struct CopyOutcome {
    bool         ok           = false;
    bool         policyDenied = false;
    bool         needConfirm  = false;
    bool         cancelled    = false;
    DWORD        code         = ERROR_SUCCESS;
    std::wstring rule;
    std::wstring message;
};

bool EnsureCopyPolicyAllowed(const PolicyResult& pol, const std::wstring& path,
                             const wchar_t* tag, bool isDst,
                             const ApplyOptions& opts, const ConfirmFn& confirm,
                             bool* confirmApproved, CopyOutcome& out) {
    if (IsCancelled(opts)) {
        out.cancelled = true;
        out.code = ERROR_CANCELLED;
        out.message = L"操作已取消";
        return false;
    }
    if (pol.Denied()) {
        const std::wstring rule = PolicyGuard::RuleName(pol.ruleId);
        LogAudit(L"DENY", rule, path, pol.canonical, tag, opts.caller);
        out.policyDenied = true;
        out.code = kExitPolicyDenied;
        out.rule = rule;
        out.message = (isDst ? L"目标路径受内置黑名单保护：" : L"源路径受内置黑名单保护：") + pol.reason;
        return false;
    }
    if (pol.NeedsConfirm() && (!confirmApproved || !*confirmApproved)) {
        const std::wstring rule = PolicyGuard::RuleName(pol.ruleId);
        const ConfirmStatus cs = AskConfirmList({path}, rule, pol.reason, confirm, opts, tag);
        if (cs != ConfirmStatus::Approved && cs != ConfirmStatus::NotNeeded) {
            out.needConfirm = true;
            out.cancelled = (cs == ConfirmStatus::Cancelled);
            out.code = kExitNeedConfirm;
            out.rule = rule;
            out.message = (cs == ConfirmStatus::Cancelled)
                              ? L"用户取消了确认"
                              : L"需要二次确认，但当前无人可确认";
            return false;
        }
        if (confirmApproved) *confirmApproved = true;
    }
    return true;
}

bool CopyOne(const std::wstring& src, const std::wstring& dst, const ApplyOptions& opts,
             const ConfirmFn& confirm, bool* confirmApproved, bool failIfExists, CopyOutcome& out) {
    out = CopyOutcome{};
    if (IsCancelled(opts)) {
        out.cancelled = true;
        out.code = ERROR_CANCELLED;
        out.message = L"操作已取消";
        return false;
    }

    // 源与目标都必须过策略检查（防止复制覆盖受保护系统文件）
    PolicyResult dstPol = PolicyGuard::EvaluateDestination(dst);
    if (!EnsureCopyPolicyAllowed(dstPol, dst, L"CopyDst", true, opts, confirm, confirmApproved, out)) {
        return false;
    }

    const BOOL bFailIfExists = failIfExists ? TRUE : FALSE;
    auto doCopy = [&]() -> bool {
        if (CopyFileW(src.c_str(), dst.c_str(), bFailIfExists)) return true;
        if (!failIfExists && GetLastError() == ERROR_ACCESS_DENIED) {
            LockBreaker::ClearReadOnly(dst);
            if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
        }
        return false;
    };

    if (!doCopy()) {
        DWORD e = GetLastError();
        if (IsLockError(e) && !IsCancelled(opts)) {
            LockBreaker::CloseHandlesForPath(src, 3, nullptr, nullptr, false, opts.cancel);
            if (!doCopy()) {
                e = GetLastError();
                if (opts.force && IsLockError(e) && !IsCancelled(opts)) {
                    auto targets = CollectOwnerTargets(src, false, opts.cancel);
                    if (KillPidsWithConfirm(targets, opts, confirm, L"Copy", nullptr)) {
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
            out.code = e;
            out.message = L"复制失败：" + ErrorWithCode(e);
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
    out.ok = true;
    return true;
}

bool CopyTree(const std::wstring& src, const std::wstring& dst, const ApplyOptions& opts,
              const ConfirmFn& confirm, bool* confirmApproved, bool failIfExists, CopyOutcome& out) {
    out = CopyOutcome{};
    if (IsCancelled(opts)) {
        out.cancelled = true;
        out.code = ERROR_CANCELLED;
        out.message = L"操作已取消";
        return false;
    }

    if (IsSameOrDescendant(dst, src)) {
        out.code = ERROR_INVALID_PARAMETER;
        out.message = L"不能将目录复制到自身或其子目录中";
        return false;
    }

    PolicyResult srcPol = PolicyGuard::Evaluate(src);
    if (!EnsureCopyPolicyAllowed(srcPol, src, L"CopyTree", false, opts, confirm, confirmApproved, out)) {
        return false;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fad)) {
        const DWORD e = GetLastError();
        out.code = e;
        out.message = L"源路径不存在（" + ErrorWithCode(e) + L"）";
        return false;
    }
    const bool isDir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool reparse = (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

    if (isDir && reparse) {
        // 不跟踪目录符号链接/联接点（避免跨卷循环或绕过黑名单），也不对其误调 CopyFileW
        out.code = ERROR_NOT_SUPPORTED;
        out.message = L"不支持复制目录符号链接或联接点";
        return false;
    }
    if (!isDir) return CopyOne(src, dst, opts, confirm, confirmApproved, failIfExists, out);

    PolicyResult dstPol = PolicyGuard::EvaluateDestination(dst);
    if (!EnsureCopyPolicyAllowed(dstPol, dst, L"CopyDst", true, opts, confirm, confirmApproved, out)) {
        return false;
    }

    if (!CreateDirectoryW(dst.c_str(), nullptr)) {
        const DWORD e = GetLastError();
        if (failIfExists || e != ERROR_ALREADY_EXISTS) {
            out.code = e;
            out.message = L"创建目录失败：" + ErrorWithCode(e);
            return false;
        }
    }
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(JoinPath(src, L"*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        // 仅允许空目录/无匹配项返回成功；ACCESS_DENIED 或路径错误必须报错，防止跨卷移动误删源目录
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_NO_MORE_FILES) {
            out.ok = true;
            return true;
        }
        out.code = e;
        out.message = L"无法枚举源目录内容：" + ErrorWithCode(e);
        return false;
    }

    BOOL hasMore = TRUE;
    do {
        if (IsCancelled(opts)) {
            FindClose(find);
            out.cancelled = true;
            out.code = ERROR_CANCELLED;
            out.message = L"操作已取消";
            return false;
        }
        if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
            if (!CopyTree(JoinPath(src, fd.cFileName), JoinPath(dst, fd.cFileName),
                          opts, confirm, confirmApproved, failIfExists, out)) {
                FindClose(find);
                return false;
            }
        }
        hasMore = FindNextFileW(find, &fd);
    } while (hasMore);

    const DWORD findErr = GetLastError();
    FindClose(find);
    if (findErr != ERROR_NO_MORE_FILES) {
        out.code = findErr;
        out.message = L"枚举源目录中断：" + ErrorWithCode(findErr);
        return false;
    }
    out.ok = true;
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

void ApplyBatchCountConfirm(std::vector<EvaluatedEntry>& entries, ConfirmCollector& cc) {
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
            cc.Add(e.path, kBatchConfirmRule, kBatchConfirmReason);
        }
    }
    cc.AddRule(kBatchConfirmRule, kBatchConfirmReason);
}

}  // namespace

BatchResult FileOps::Unlock(const std::vector<std::wstring>& paths, const ApplyOptions& opts,
                            const ConfirmFn& confirm) {
    BatchResult batch;
    std::vector<EvaluatedEntry> entries;
    entries.reserve(paths.size());
    ConfirmCollector cc;

    for (const auto& p : paths) {
        EvaluatedEntry e;
        e.path = p;
        e.pol = PolicyGuard::Evaluate(p);
        if (e.pol.NeedsConfirm()) {
            cc.Add(p, PolicyGuard::RuleName(e.pol.ruleId), e.pol.reason);
        }
        entries.push_back(std::move(e));
    }

    ApplyBatchCountConfirm(entries, cc);

    const ConfirmStatus cs = AskConfirmList(cc.paths, cc.JoinedRules(), cc.JoinedReasons(),
                                            confirm, opts, L"Unlock");
    if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
    if (cs == ConfirmStatus::Cancelled) batch.cancelled = true;
    const bool confirmed = (cs == ConfirmStatus::NotNeeded || cs == ConfirmStatus::Approved);

    for (const auto& e : entries) {
        if (IsCancelled(opts)) {
            batch.cancelled = true;
            break;
        }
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
        int closed = LockBreaker::CloseHandlesForPath(e.path, 3, &pids, &err, uIsDir, opts.cancel);
        r.closedHandles = closed;
        for (auto& s : LockBreaker::DescribeProcesses(pids)) r.owners.push_back(std::move(s));

        bool killedAny = false;
        if (opts.force && !IsCancelled(opts)) {
            auto remain = CollectOwnerTargets(e.path, uIsDir, opts.cancel);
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
            // 运行中的 EXE/DLL 没有普通文件句柄，但仍被进程作为映像映射占用：
            // 不得在无 --force 时误报「成功（没有找到可关闭的句柄）」
            std::vector<DWORD> imageMappers;
            if (!uIsDir && !IsCancelled(opts)) {
                bool resolved = false;
                std::wstring canon = PathResolver::CanonicalPath(e.path, &resolved);
                if (canon.empty()) canon = PathResolver::Normalize(e.path);
                imageMappers = HandleScanner::FindImageMappers(canon, opts.cancel);
            }
            if (!imageMappers.empty()) {
                for (auto& s : LockBreaker::DescribeProcesses(imageMappers)) {
                    r.owners.push_back(std::move(s));
                }
                r.ok = false;
                r.level = 2;
                r.code = ERROR_SHARING_VIOLATION;
                r.message = L"该文件正作为可执行映像被进程加载（无普通文件句柄可关闭），请开启强制模式或右键终止占用进程";
            } else {
                r.ok = true;
                r.level = 2;
                r.message = L"没有找到可关闭的句柄";
            }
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
    if (IsCancelled(opts)) {
        batch.cancelled = true;
        return batch;
    }
    if (MoveFileExW(norm.c_str(), dest.c_str(), 0)) {
        r.ok = true;
        r.level = 0;
        r.message = L"已重命名为 " + newName;
    } else {
        lastErr = GetLastError();
        // Level 2：仅在锁/访问冲突时关闭句柄后重试
        if (IsLockError(lastErr) && !IsCancelled(opts)) {
            std::vector<DWORD> pids;
            r.closedHandles = LockBreaker::CloseHandlesForPath(norm, 3, &pids, nullptr, isDir, opts.cancel);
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
        // Level 4：强制模式终止占用进程（按映像校验防 PID 复用，系统进程二次确认）
        if (!r.ok && opts.force && IsLockError(lastErr) && !IsCancelled(opts)) {
            auto targets = CollectOwnerTargets(norm, isDir, opts.cancel);
            if (KillPidsWithConfirm(targets, opts, confirm, L"Rename", &r.owners)) {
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
        if (IsCancelled(opts)) {
            batch.cancelled = true;
            r.code = ERROR_CANCELLED;
            r.level = usedLevel;
            r.message = L"操作已取消";
        } else if (opts.allowReboot && IsLockError(lastErr) && RebootScheduler::ScheduleMove(norm, dest, nullptr)) {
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
    ConfirmCollector cc;

    for (const auto& p : paths) {
        EvaluatedEntry e;
        e.path = p;
        const std::wstring src = PathResolver::Normalize(p);
        e.dst = JoinPath(normDestDir, BaseName(src));
        e.hasDst = true;
        e.pol = PolicyGuard::Evaluate(p);
        e.dstPol = PolicyGuard::EvaluateDestination(e.dst);
        if (!e.pol.Denied() && !e.dstPol.Denied() && (e.pol.NeedsConfirm() || e.dstPol.NeedsConfirm())) {
            if (e.pol.NeedsConfirm()) {
                cc.Add(p, PolicyGuard::RuleName(e.pol.ruleId), e.pol.reason);
                if (e.dstPol.NeedsConfirm()) {
                    cc.AddRule(PolicyGuard::RuleName(e.dstPol.ruleId), e.dstPol.reason);
                }
            } else {
                cc.Add(p, PolicyGuard::RuleName(e.dstPol.ruleId), e.dstPol.reason);
            }
        }
        entries.push_back(std::move(e));
    }

    ApplyBatchCountConfirm(entries, cc);

    const ConfirmStatus cs = AskConfirmList(cc.paths, cc.JoinedRules(), cc.JoinedReasons(),
                                            confirm, opts, L"Move");
    if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
    if (cs == ConfirmStatus::Cancelled) batch.cancelled = true;
    const bool confirmed = (cs == ConfirmStatus::NotNeeded || cs == ConfirmStatus::Approved);

    for (const auto& e : entries) {
        if (IsCancelled(opts)) {
            batch.cancelled = true;
            break;
        }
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
        // 必须直接回退为非覆写 CopyTree + Delete（跳过重复确认），且绝不落入同卷 MoveFileExW 重试。
        if (!moved && srcIsDir && lastErr == ERROR_NOT_SAME_DEVICE) {
            crossVolumeDir = true;
            CopyOutcome copyOut;
            bool subConfirmed = (cs == ConfirmStatus::Approved);
            if (CopyTree(src, dst, opts, confirm, &subConfirmed, /*failIfExists=*/true, copyOut)) {
                BatchResult delRes = DoDelete({src}, opts, confirm, true);
                if (delRes.failCount == 0 && delRes.skipCount == 0 && !delRes.cancelled) {
                    moved = true;
                    r.level = 2;
                    r.rebootRequired = delRes.anyReboot;
                } else {
                    DWORD delErr = ERROR_ACCESS_DENIED;
                    for (const auto& di : delRes.items) {
                        if (!di.ok || di.skipped) {
                            if (di.policyDenied) {
                                r.skipped = true;
                                r.policyDenied = true;
                                r.rule = di.rule;
                            }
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
                if (copyOut.policyDenied) {
                    r.skipped = true;
                    r.policyDenied = true;
                    r.rule = copyOut.rule;
                    lastErr = kExitPolicyDenied;
                } else if (copyOut.needConfirm) {
                    r.skipped = true;
                    r.needConfirm = true;
                    r.rule = copyOut.rule;
                    if (copyOut.cancelled) batch.cancelled = true;
                    else batch.needConfirm = true;
                    lastErr = kExitNeedConfirm;
                } else {
                    if (copyOut.cancelled) batch.cancelled = true;
                    lastErr = copyOut.code ? copyOut.code : ERROR_NOT_SAME_DEVICE;
                }
                crossVolumeMsg = copyOut.message;
            }
        }

        if (!moved && !crossVolumeDir && IsLockError(lastErr) && !IsCancelled(opts)) {
            std::vector<DWORD> pids;
            r.closedHandles = LockBreaker::CloseHandlesForPath(src, 3, &pids, nullptr, srcIsDir, opts.cancel);
            if (!pids.empty()) {
                for (auto& s : LockBreaker::DescribeProcesses(pids)) r.owners.push_back(std::move(s));
            }
            moved = MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED) != FALSE;
            if (moved) r.level = 2;
            else lastErr = GetLastError();
        }
        if (!moved && !crossVolumeDir && opts.force && IsLockError(lastErr) && !IsCancelled(opts)) {
            auto targets = CollectOwnerTargets(src, srcIsDir, opts.cancel);
            if (KillPidsWithConfirm(targets, opts, confirm, L"Move", &r.owners)) {
                Sleep(100);
                moved = MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED) != FALSE;
                if (moved) r.level = 4;
                else lastErr = GetLastError();
            }
        }
        if (!moved && !crossVolumeDir && opts.allowReboot && IsLockError(lastErr) && !IsCancelled(opts)) {
            DWORD rebootErr = 0;
            if (RebootScheduler::ScheduleMove(src, dst, &rebootErr)) {
                r.ok = true;
                r.rebootRequired = true;
                r.level = 5;
                r.message = L"移动已排队到重启后执行";
                batch.items.push_back(std::move(r));
                continue;
            }
            // 单文件跨卷排队重启：SMSS 不支持跨卷移动，若源文件可读则先非覆写复制到目标卷再排源删除
            if (!srcIsDir && rebootErr == ERROR_NOT_SAME_DEVICE) {
                CopyOutcome copyOut;
                bool subConfirmed = (cs == ConfirmStatus::Approved);
                if (CopyOne(src, dst, opts, confirm, &subConfirmed, /*failIfExists=*/true, copyOut)) {
                    DWORD delRebootErr = 0;
                    if (RebootScheduler::ScheduleDelete(src, &delRebootErr)) {
                        r.ok = true;
                        r.rebootRequired = true;
                        r.level = 5;
                        r.message = L"已复制到目标卷，源文件已排队到重启后删除";
                        batch.items.push_back(std::move(r));
                        continue;
                    }
                    crossVolumeMsg = L"已复制到目标卷，但排队删除源文件失败：" + ErrorWithCode(delRebootErr);
                    lastErr = delRebootErr;
                } else {
                    crossVolumeMsg = L"无法排队跨卷移动：Windows 重启后移动仅支持同卷，且源文件无法读取（" +
                                     (copyOut.message.empty() ? ErrorWithCode(copyOut.code) : copyOut.message) + L"）";
                    if (copyOut.code) lastErr = copyOut.code;
                }
            }
        }

        if (moved) {
            r.ok = true;
            r.level = r.level < 0 ? 0 : r.level;
            r.message = L"已移动到 " + dst;
            if (r.rebootRequired) r.message += L"（源目录已排队到重启后清理）";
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
    ConfirmCollector cc;

    for (const auto& p : paths) {
        EvaluatedEntry e;
        e.path = p;
        const std::wstring src = PathResolver::Normalize(p);
        e.dst = JoinPath(normDestDir, BaseName(src));
        e.hasDst = true;
        e.pol = PolicyGuard::Evaluate(p);
        e.dstPol = PolicyGuard::EvaluateDestination(e.dst);
        if (!e.pol.Denied() && !e.dstPol.Denied() && (e.pol.NeedsConfirm() || e.dstPol.NeedsConfirm())) {
            if (e.pol.NeedsConfirm()) {
                cc.Add(p, PolicyGuard::RuleName(e.pol.ruleId), e.pol.reason);
                if (e.dstPol.NeedsConfirm()) {
                    cc.AddRule(PolicyGuard::RuleName(e.dstPol.ruleId), e.dstPol.reason);
                }
            } else {
                cc.Add(p, PolicyGuard::RuleName(e.dstPol.ruleId), e.dstPol.reason);
            }
        }
        entries.push_back(std::move(e));
    }

    ApplyBatchCountConfirm(entries, cc);

    const ConfirmStatus cs = AskConfirmList(cc.paths, cc.JoinedRules(), cc.JoinedReasons(),
                                            confirm, opts, L"Copy");
    if (cs == ConfirmStatus::NeedInteractive) batch.needConfirm = true;
    if (cs == ConfirmStatus::Cancelled) batch.cancelled = true;
    const bool confirmed = (cs == ConfirmStatus::NotNeeded || cs == ConfirmStatus::Approved);

    for (const auto& e : entries) {
        if (IsCancelled(opts)) {
            batch.cancelled = true;
            break;
        }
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
        CopyOutcome copyOut;
        bool subConfirmed = (cs == ConfirmStatus::Approved);
        if (CopyTree(src, e.dst, opts, confirm, &subConfirmed, /*failIfExists=*/false, copyOut)) {
            r.ok = true;
            r.level = 0;
            r.message = L"已复制到 " + e.dst;
        } else if (copyOut.policyDenied) {
            r.skipped = true;
            r.policyDenied = true;
            r.code = kExitPolicyDenied;
            r.rule = copyOut.rule;
            r.message = copyOut.message;
        } else if (copyOut.needConfirm) {
            r.skipped = true;
            r.needConfirm = true;
            r.code = kExitNeedConfirm;
            r.rule = copyOut.rule;
            r.message = copyOut.message;
            if (copyOut.cancelled) batch.cancelled = true;
            else batch.needConfirm = true;
        } else {
            if (copyOut.cancelled) batch.cancelled = true;
            r.code = copyOut.code ? copyOut.code : ERROR_GEN_FAILURE;
            r.message = copyOut.message.empty() ? (L"复制失败：" + ErrorWithCode(r.code)) : copyOut.message;
        }
        batch.items.push_back(std::move(r));
    }
    Tally(batch);
    return batch;
}

}  // namespace ul
