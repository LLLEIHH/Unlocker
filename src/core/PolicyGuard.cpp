#include "core/PolicyGuard.h"

#include <shlobj.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>

#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/PathResolver.h"
#include "core/rules/BlacklistTable.h"

#if __has_include("BlacklistCrc.h")
#include "BlacklistCrc.h"
#endif

#ifndef UNLOCKER_RULES_CRC
#define UNLOCKER_RULES_CRC 0u
#define UNLOCKER_RULES_CRC_VALID 0
#endif

namespace ul {
namespace {

// EFI 系统分区 / MSR 保留分区（winioctl.h 没导出这两个 GUID，按官方值声明）
const GUID kPartitionSystemGuid = {
    0xC12A7328, 0xF81F, 0x11D2, { 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B }
};
const GUID kPartitionMsrGuid = {
    0xE3C9E316, 0x0B5C, 0x4DB8, { 0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE }
};

struct State {
    bool        ready      = false;
    bool        failClosed = false;
    bool        crcOk      = true;
    bool        testBadCrc = false;
    DWORD       driveMask  = 0;
    std::wstring windowsDir;
    std::wstring programFiles;
    std::wstring programFilesX86;
    std::wstring selfExeKey;
    std::wstring selfDirKey;
    std::vector<std::wstring> volumeRoots;   // "C:\" 大写
    std::set<std::wstring>    hardDeniedIds; // FILE_ID 集合
    std::vector<std::wstring> expanded;      // 与 kRules 一一对应的展开模式（大写）
    // 按盘符缓存分区保护检查（-1 未查 / 0 非保护 / 1 保护分区），热插拔卷时自动失效
    std::array<std::atomic<int>, 26> partCache{};
};

std::shared_mutex g_mutex;
State             g_state;
std::atomic<bool> g_readyAtomic{false};
std::atomic<bool> g_failClosedAtomic{false};

std::wstring GetKnownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p)) && p) {
        out = p;
        CoTaskMemFree(p);
    }
    return out;
}

std::wstring UpperSeparators(std::wstring p) {
    for (auto& c : p) if (c == L'/') c = L'\\';
    return ToUpper(p);
}

void ResetPartCache() {
    for (auto& slot : g_state.partCache) slot.store(-1, std::memory_order_relaxed);
}

void RefreshVolumesLocked() {
    g_state.volumeRoots.clear();
    g_state.driveMask = GetLogicalDrives();
    wchar_t drives[512]{};
    DWORD n = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(drives)), drives);
    if (n > 0 && n < std::size(drives)) {
        for (wchar_t* p = drives; *p; p += wcslen(p) + 1) g_state.volumeRoots.emplace_back(UpperSeparators(p));
    }
    ResetPartCache();
}

std::wstring ExpandPattern(const std::wstring& pattern) {
    std::wstring p = pattern;
    auto replaceAll = [](std::wstring& s, const std::wstring& from, const std::wstring& to) {
        if (from.empty()) return;
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::wstring::npos) {
            s.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replaceAll(p, L"<Windows>",         g_state.windowsDir);
    replaceAll(p, L"<ProgramFilesX86>", g_state.programFilesX86);
    replaceAll(p, L"<ProgramFiles>",    g_state.programFiles);
    // <AnyVolumeRoot> 在匹配期逐卷展开，这里保留标记
    return UpperSeparators(p);
}

bool PatternHasValidRoot(const std::wstring& pattern) {
    if (pattern.empty()) return false;
    if (pattern == L"*") return true;
    if (IStartsWith(pattern, L"<WINDOWS>") || IStartsWith(pattern, L"<PROGRAMFILES>") ||
        IStartsWith(pattern, L"<PROGRAMFILESX86>") || IStartsWith(pattern, L"<ANYVOLUMEROOT>"))
        return true;
    if (pattern.size() >= 3 && pattern[1] == L':' && pattern[2] == L'\\') return true;
    if (pattern.size() >= 2 && pattern[0] == L'\\') return true;   // System Volume Information 一类
    return false;
}

bool WildcardMatch(const std::wstring& text, const std::wstring& pat) {
    // 仅支持 * 与 ?，不支持 **（4.6.3）
    size_t ti = 0, pi = 0, star = std::wstring::npos, mark = 0;
    while (ti < text.size()) {
        if (pi < pat.size() && (pat[pi] == L'?' || pat[pi] == text[ti])) {
            ++ti; ++pi;
        } else if (pi < pat.size() && pat[pi] == L'*') {
            star = pi++;
            mark = ti;
        } else if (star != std::wstring::npos) {
            pi = star + 1;
            ti = ++mark;
        } else {
            return false;
        }
    }
    while (pi < pat.size() && pat[pi] == L'*') ++pi;
    return pi == pat.size();
}

bool PrefixMatch(const std::wstring& cand, const std::wstring& pat) {
    if (pat.empty()) return false;

    std::wstring trimmedPat = pat;
    while (!trimmedPat.empty() && trimmedPat.back() == L'\\') trimmedPat.pop_back();
    if (trimmedPat.empty()) return false;

    // 以单个反斜杠开头的模式表示「卷根之后的固定片段」，例如 \System Volume Information\
    // 必须同时命中目录本身（C:\System Volume Information）及其子项，且遵循路径分隔符边界
    if (pat.size() >= 2 && pat[0] == L'\\' && pat[1] != L'\\') {
        size_t pos = 0;
        while ((pos = cand.find(trimmedPat, pos)) != std::wstring::npos) {
            const bool startsAtRoot = (pos == 0 || cand[pos - 1] == L':');
            const size_t end = pos + trimmedPat.size();
            const bool endsAtBoundary = (end == cand.size() || cand[end] == L'\\');
            if (startsAtRoot && endsAtBoundary) return true;
            ++pos;
        }
        return false;
    }

    // 目录本身也要命中：C:\WINDOWS\SYSTEM32\DRIVERS
    if (cand == trimmedPat) return true;
    if (cand.size() < pat.size()) return false;
    if (cand.compare(0, pat.size(), pat) != 0) return false;
    if (pat.back() == L'\\') return true;
    // 分隔符处切分：\Windows\System 不能匹配 \Windows\System32X
    return cand[pat.size()] == L'\\';
}

// 判断 cand 是否是 targetPat 的严格祖先目录（例如 C:\WINDOWS 或 C:\WINDOWS\SYSTEM32 是
// C:\WINDOWS\SYSTEM32\DRIVERS\ 的祖先目录），防止对包含硬禁子项的父目录直接改名/移动/删除
bool IsStrictAncestorOf(const std::wstring& cand, const std::wstring& targetPat) {
    if (cand.empty() || targetPat.empty()) return false;
    std::wstring c = cand;
    while (c.size() > 3 && c.back() == L'\\') c.pop_back();
    std::wstring t = targetPat;
    while (t.size() > 3 && t.back() == L'\\') t.pop_back();

    if (c.size() < 3 || c[1] != L':' || c[2] != L'\\') return false;
    if (c.size() == 3) return false;   // 卷根交由 BL-007 精确处理
    if (c.size() >= t.size()) return false;
    return t.compare(0, c.size(), c) == 0 && t[c.size()] == L'\\';
}

bool GlobMatch(const std::wstring& cand, const std::wstring& pat) {
    size_t cp = cand.find_last_of(L'\\');
    size_t pp = pat.find_last_of(L'\\');
    if (cp == std::wstring::npos || pp == std::wstring::npos) return false;
    if (cand.compare(0, cp, pat, 0, pp) != 0) return false;
    return WildcardMatch(cand.substr(cp + 1), pat.substr(pp + 1));
}

bool QueryProtectedPartitionUncached(wchar_t driveLetter) {
    const std::wstring volume = std::wstring(L"\\\\.\\") + driveLetter + L":";
    HANDLE h = CreateFileW(volume.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    PARTITION_INFORMATION_EX pie{};
    DWORD ret = 0;
    bool deny = false;
    if (DeviceIoControl(h, IOCTL_DISK_GET_PARTITION_INFO_EX, nullptr, 0, &pie, sizeof(pie), &ret, nullptr)) {
        if (pie.PartitionStyle == PARTITION_STYLE_GPT) {
            GUID t = pie.Gpt.PartitionType;
            deny = IsEqualGUID(t, kPartitionSystemGuid) ||
                   IsEqualGUID(t, kPartitionMsrGuid);
        } else if (pie.PartitionStyle == PARTITION_STYLE_MBR) {
            deny = pie.Mbr.PartitionType == 0x27 || pie.Mbr.PartitionType == 0x12;
        }
    }
    CloseHandle(h);
    return deny;
}

bool IsProtectedPartition(const std::wstring& path) {
    if (path.size() < 2 || path[1] != L':') return false;
    wchar_t ch = path[0];
    if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
    if (ch < L'A' || ch > L'Z') return false;
    const size_t idx = static_cast<size_t>(ch - L'A');
    const int cached = g_state.partCache[idx].load(std::memory_order_relaxed);
    if (cached >= 0) return cached != 0;
    const bool deny = QueryProtectedPartitionUncached(ch);
    g_state.partCache[idx].store(deny ? 1 : 0, std::memory_order_relaxed);
    return deny;
}

struct Accum {
    bool         deny = false;
    RuleId       denyId{};
    Severity     denySeverity = Severity::Crit;
    std::wstring denyReason;

    bool         ancestorDeny = false;
    RuleId       ancestorDenyId{};
    std::wstring ancestorDenyReason;

    bool         allowExplicit = false;
    RuleId       allowId{};
    std::wstring allowReason;

    bool         confirm = false;
    RuleId       confirmId{};
    Severity     confirmSeverity = Severity::High;
    std::wstring confirmReason;
};

// 剥离 NTFS 备用数据流（ADS）后缀（例如 ntoskrnl.exe::$DATA、pagefile.sys:stream），
// 仅检查最后一个路径分隔符之后的冒号，避免影响盘符 "C:"。
std::wstring StripNtfsStreamSuffix(std::wstring cand) {
    if (cand.empty()) return cand;
    const size_t slash = cand.find_last_of(L'\\');
    const size_t searchFrom = (slash == std::wstring::npos)
                                  ? ((cand.size() >= 2 && cand[1] == L':') ? 2u : 0u)
                                  : (slash + 1);
    const size_t colon = cand.find(L':', searchFrom);
    if (colon != std::wstring::npos) {
        cand.resize(colon);
        // 剥离流名后继续清理尾随空格与小数点（如 "ntoskrnl.exe :$DATA"）
        const size_t cut = (slash == std::wstring::npos) ? 0u : (slash + 1);
        if (cand.size() > cut) {
            std::wstring tail = TrimRightDotsSpaces(cand.substr(cut));
            cand.replace(cut, cand.size() - cut, tail);
        }
        cand = NormalizeSeparators(std::move(cand));
    }
    return cand;
}

void ResolveAccumToResult(const Accum& acc, PolicyResult& r) {
    if (acc.deny) {
        r.verdict = Verdict::Deny;
        r.ruleId = acc.denyId;
        r.severity = acc.denySeverity;
        r.reason = acc.denyReason;
        return;
    }
    if (acc.ancestorDeny) {
        r.verdict = Verdict::Deny;
        r.ruleId = acc.ancestorDenyId;
        r.severity = Severity::Crit;
        r.reason = acc.ancestorDenyReason;
        return;
    }
    if (acc.allowExplicit) {
        // 显式放行优先于「通用 Confirm」，但永远不能覆盖 Deny（BL-030/031/032）
        r.verdict = Verdict::Allow;
        r.ruleId = acc.allowId;
        r.severity = Severity::Info;
        r.reason = acc.allowReason;
        return;
    }
    if (acc.confirm) {
        r.verdict = Verdict::Confirm;
        r.ruleId = acc.confirmId;
        r.severity = acc.confirmSeverity;
        r.reason = acc.confirmReason;
        return;
    }
    r.verdict = Verdict::Allow;
    r.ruleId = RuleId::BL_NONE;
    r.severity = Severity::Info;
    r.reason.clear();
}

void MatchCandidate(const std::wstring& candIn, Accum& acc) {
    const std::wstring cand = StripNtfsStreamSuffix(candIn);
    if (cand.empty()) return;

    for (size_t i = 0; i < kRuleCount; ++i) {
        const RuleRow& row = kRules[i];
        const std::wstring& pat = g_state.expanded[i];
        bool hit = false;
        bool ancestorHit = false;

        switch (row.type) {
            case MatchType::Exact: {
                if (pat.find(L"<ANYVOLUMEROOT>") != std::wstring::npos) {
                    std::wstring suffix = pat.substr(std::wstring(L"<ANYVOLUMEROOT>").size());
                    for (const auto& root : g_state.volumeRoots) {
                        std::wstring tail = suffix;
                        if (!root.empty() && root.back() == L'\\' && !tail.empty() && tail.front() == L'\\') {
                            tail.erase(tail.begin());
                        }
                        const std::wstring full = root + tail;
                        if (cand == full) { hit = true; break; }
                        if (row.verdict == Verdict::Deny && IsStrictAncestorOf(cand, full)) {
                            // 仅当该卷上确实存在（或无权限确认不存在）对应受保护文件时，才把祖先目录升级为 Deny，
                            // 避免非系统盘普通的 D:\Boot 目录被误判为包含 Boot\BCD 而永久拦截。
                            const DWORD attr = GetFileAttributesW(full.c_str());
                            const DWORD err  = attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
                            const bool definitelyAbsent =
                                attr == INVALID_FILE_ATTRIBUTES &&
                                (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ||
                                 err == ERROR_NOT_READY || err == ERROR_INVALID_DRIVE);
                            if (!definitelyAbsent) {
                                ancestorHit = true;
                            }
                        }
                    }
                } else {
                    hit = (cand == pat);
                    if (!hit && row.verdict == Verdict::Deny && IsStrictAncestorOf(cand, pat)) {
                        ancestorHit = true;
                    }
                }
                break;
            }
            case MatchType::Prefix:
                hit = PrefixMatch(cand, pat);
                if (!hit && row.verdict == Verdict::Deny && IsStrictAncestorOf(cand, pat)) {
                    ancestorHit = true;
                }
                break;
            case MatchType::Glob:
                hit = GlobMatch(cand, pat);
                if (!hit && row.verdict == Verdict::Deny) {
                    const size_t slash = pat.find_last_of(L'\\');
                    if (slash != std::wstring::npos) {
                        const std::wstring dirPat = pat.substr(0, slash);
                        if (cand == dirPat || IsStrictAncestorOf(cand, dirPat)) {
                            ancestorHit = true;
                        }
                    }
                }
                break;
            case MatchType::VolumeRoot:
                hit = IsVolumeRoot(cand);
                break;
            case MatchType::Volume:
                hit = IsProtectedPartition(cand);
                break;
            case MatchType::Self:
                // 仅保护本程序自身 exe 及其所在目录本身（与严格祖先目录），
                // 绝不把同目录下的兄弟文件/子目录（例如单文件版放在桌面或下载目录时的用户文件）一并封锁。
                hit = (!g_state.selfExeKey.empty() && cand == g_state.selfExeKey) ||
                      (!g_state.selfDirKey.empty() && cand == g_state.selfDirKey);
                if (!hit && !g_state.selfDirKey.empty() && IsStrictAncestorOf(cand, g_state.selfDirKey)) {
                    ancestorHit = true;
                }
                break;
            case MatchType::FileId:
            case MatchType::Count:
                hit = false;
                break;
        }

        if (!hit) {
            if (ancestorHit && !acc.ancestorDeny) {
                acc.ancestorDeny = true;
                acc.ancestorDenyId = row.id;
                acc.ancestorDenyReason = std::wstring(L"该目录包含受保护的关键路径（") + row.reason + L"），禁止操作整个目录";
            }
            continue;
        }

        switch (row.verdict) {
            case Verdict::Deny:
                if (!acc.deny) {
                    acc.deny = true;
                    acc.denyId = row.id;
                    acc.denySeverity = row.severity;
                    acc.denyReason = row.reason;
                }
                break;
            case Verdict::Allow:
                if (!acc.allowExplicit) {
                    acc.allowExplicit = true;
                    acc.allowId = row.id;
                    acc.allowReason = row.reason;
                }
                break;
            case Verdict::Confirm:
                if (!acc.confirm) {
                    acc.confirm = true;
                    acc.confirmId = row.id;
                    acc.confirmSeverity = row.severity;
                    acc.confirmReason = row.reason;
                }
                break;
        }
    }
}

PolicyResult FailClosedResult(const std::wstring& raw, const std::wstring& why) {
    PolicyResult r;
    r.verdict = Verdict::Deny;
    r.ruleId = RuleId::BL_NONE;
    r.severity = Severity::Crit;
    r.target = raw;
    r.canonical = raw;
    r.reason = why;
    return r;
}

bool BuildFileIdTable() {
    g_state.hardDeniedIds.clear();
    for (size_t i = 0; i < kRuleCount; ++i) {
        const RuleRow& row = kRules[i];
        if (row.verdict != Verdict::Deny) continue;
        if (row.type != MatchType::Exact && row.type != MatchType::Glob) continue;

        const std::wstring& pat = g_state.expanded[i];
        if (pat.find(L'*') != std::wstring::npos || pat.find(L'?') != std::wstring::npos) continue;
        if (pat.find(L"<ANYVOLUMEROOT>") != std::wstring::npos) continue;

        std::wstring key;
        if (PolicyGuard::GetFileIdKey(pat, &key)) g_state.hardDeniedIds.insert(key);
    }

    // 自身 exe 的 FileId 也进硬禁集合：硬链接到自身时路径规则失效，只能靠 ID 拦（BL-014 的补充）
    {
        std::wstring selfKey;
        if (PolicyGuard::GetFileIdKey(g_state.selfExeKey, &selfKey)) {
            g_state.hardDeniedIds.insert(selfKey);
        }
    }
    return true;
}

bool VerifyRequiredDenyRules() {
    // 语义自检：核心 Deny 规则必须存在且仍是 Deny（防止有人只留了 BL-016 兜底）
    const RuleId required[] = { RuleId::BL_001, RuleId::BL_002, RuleId::BL_003,
                                RuleId::BL_006, RuleId::BL_010, RuleId::BL_019,
                                RuleId::BL_020 };
    for (RuleId want : required) {
        bool found = false;
        for (size_t i = 0; i < kRuleCount; ++i) {
            if (kRules[i].id == want && kRules[i].verdict == Verdict::Deny) { found = true; break; }
        }
        if (!found) return false;
    }
    return true;
}

uint32_t Crc32(const std::string& data) {
    static uint32_t table[256];
    static std::once_flag once;
    std::call_once(once, [] {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
    });
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char ch : data) crc = table[(crc ^ ch) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

}  // namespace

bool PolicyGuard::GetFileIdKeyByHandle(HANDLE h, std::wstring* key) {
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    FILE_ID_INFO info{};
    if (!GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof(info))) return false;

    wchar_t buf[128];
    swprintf_s(buf, L"%08llX-%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X",
               static_cast<unsigned long long>(info.VolumeSerialNumber),
               info.FileId.Identifier[0],  info.FileId.Identifier[1],
               info.FileId.Identifier[2],  info.FileId.Identifier[3],
               info.FileId.Identifier[4],  info.FileId.Identifier[5],
               info.FileId.Identifier[6],  info.FileId.Identifier[7],
               info.FileId.Identifier[8],  info.FileId.Identifier[9],
               info.FileId.Identifier[10], info.FileId.Identifier[11],
               info.FileId.Identifier[12], info.FileId.Identifier[13],
               info.FileId.Identifier[14], info.FileId.Identifier[15]);
    if (key) *key = buf;
    return true;
}

bool PolicyGuard::GetFileIdKey(const std::wstring& path, std::wstring* key) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        // 目录/被独占时用 0 访问权限再试一次（Backup 语义配合 SeBackupPrivilege）
        h = CreateFileW(path.c_str(), 0,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = GetFileIdKeyByHandle(h, key);
    CloseHandle(h);
    return ok;
}

bool PolicyGuard::Init(std::wstring* err) {
    std::unique_lock<std::shared_mutex> lk(g_mutex);
    if (g_state.ready) return !g_state.failClosed;

    PathResolver::Init();

    wchar_t win[MAX_PATH]{};
    if (GetWindowsDirectoryW(win, MAX_PATH) == 0) {
        if (err) *err = L"无法获取 Windows 目录";
        g_state.failClosed = true;
        g_failClosedAtomic.store(true, std::memory_order_release);
        return false;
    }
    g_state.windowsDir       = NormalizeSeparators(std::wstring(win));
    g_state.programFiles     = GetKnownFolder(FOLDERID_ProgramFiles);
    g_state.programFilesX86  = GetKnownFolder(FOLDERID_ProgramFilesX86);
    g_state.selfExeKey       = ToUpper(PathResolver::Normalize(PathResolver::SelfExePath()));
    g_state.selfDirKey       = ToUpper(PathResolver::Normalize(PathResolver::SelfDir()));

    RefreshVolumesLocked();

    g_state.expanded.clear();
    g_state.expanded.reserve(kRuleCount);
    bool badPattern = false;
    for (size_t i = 0; i < kRuleCount; ++i) {
        std::wstring pat = ExpandPattern(kRules[i].pattern);
        if (!PatternHasValidRoot(pat)) {
            badPattern = true;
            LogE(L"黑名单规则模式非法（必须以占位符或盘符开头）：" + pat);
        }
        g_state.expanded.push_back(pat);
    }

    BuildFileIdTable();

    // CRC：构建期从 .def 生成的期望值，运行期从编译进 .rdata 的表重算
    const std::string serialized = SerializeRulesForCrc();
    const uint32_t crc = Crc32(serialized);
    bool crcOk = true;
#if UNLOCKER_RULES_CRC_VALID
    crcOk = (crc == static_cast<uint32_t>(UNLOCKER_RULES_CRC));
#else
    crcOk = true;   // 未生成期望值时不做 CRC 检查（构建告警已提示）
#endif
    if (g_state.testBadCrc) crcOk = false;
    if (!crcOk) {
        LogE(L"规则表 CRC 自检失败，进入 fail-closed：全部操作按 Deny 处理");
    }

    const bool semanticOk = VerifyRequiredDenyRules();
    if (!semanticOk) LogE(L"规则表语义自检失败：核心 Deny 规则缺失或被降级");

    g_state.crcOk      = crcOk;
    g_state.failClosed = badPattern || !crcOk || !semanticOk;
    g_state.ready      = true;
    g_failClosedAtomic.store(g_state.failClosed, std::memory_order_release);
    g_readyAtomic.store(true, std::memory_order_release);

    if (err && g_state.failClosed) *err = L"规则表自检失败，已降级为保护模式（全部拒绝）";
    LogI(L"PolicyGuard 初始化：规则 " + std::to_wstring(kRuleCount) + L" 条，FILE_ID " +
         std::to_wstring(g_state.hardDeniedIds.size()) + L" 个，CRC=" +
         std::to_wstring(crc) + (g_state.failClosed ? L"（fail-closed）" : L""));
    return !g_state.failClosed;
}

bool PolicyGuard::Ready()      { return g_readyAtomic.load(std::memory_order_acquire); }
bool PolicyGuard::FailClosed() { return g_failClosedAtomic.load(std::memory_order_acquire); }

void PolicyGuard::TestForceCrcFailure(bool on) {
    std::unique_lock<std::shared_mutex> lk(g_mutex);
    g_state.testBadCrc = on;
    g_state.ready      = false;   // 允许重新走一遍自检
    g_state.failClosed = false;
    g_readyAtomic.store(false, std::memory_order_release);
    g_failClosedAtomic.store(false, std::memory_order_release);
}

std::string PolicyGuard::SerializeRulesForCrc() {
    std::string out;
    for (size_t i = 0; i < kRuleCount; ++i) {
        const RuleRow& row = kRules[i];
        out += std::to_string(static_cast<int>(row.id));
        out += '|';
        out += std::to_string(static_cast<int>(row.type));
        out += '|';
        out += Utf16ToUtf8(row.pattern);
        out += '|';
        out += std::to_string(static_cast<int>(row.verdict));
        out += '|';
        out += std::to_string(static_cast<int>(row.severity));
        out += '|';
        out += Utf16ToUtf8(row.reason);
        out += '\n';
    }
    return out;
}

PolicyResult PolicyGuard::Evaluate(const std::wstring& rawPath) {
    if (!g_readyAtomic.load(std::memory_order_acquire)) {
        std::wstring err;
        Init(&err);
    }

    // 热插拔卷变化时刷新卷列表与分区缓存
    {
        const DWORD curMask = GetLogicalDrives();
        std::shared_lock<std::shared_mutex> slk(g_mutex);
        if (curMask != g_state.driveMask) {
            slk.unlock();
            std::unique_lock<std::shared_mutex> ulk(g_mutex);
            if (curMask != g_state.driveMask) RefreshVolumesLocked();
        }
    }

    std::shared_lock<std::shared_mutex> lk(g_mutex);
    if (g_state.failClosed) {
        return FailClosedResult(rawPath, L"内置规则表自检失败，为避免误删系统文件，所有操作已临时拒绝。请重新安装本程序。");
    }

    PolicyResult r;
    r.target = rawPath;

    bool resolved = false;
    std::wstring canon = PathResolver::CanonicalPath(rawPath, &resolved);
    if (canon.empty()) {
        canon = PathResolver::Normalize(rawPath);
        resolved = false;
    }
    r.canonical = canon;

    // 分别裁决真身与原始归一化路径，取更严格的裁决（Deny > Confirm > Allow），
    // 防止位于显式 Allow 目录（如 C:\Windows\Temp）中的符号链接压过真实目标（如 Program Files）的 Confirm。
    Accum canonAcc;
    MatchCandidate(ToUpper(canon), canonAcc);
    PolicyResult canonRes = r;
    ResolveAccumToResult(canonAcc, canonRes);

    const std::wstring normRaw = PathResolver::Normalize(rawPath);
    if (!IEquals(normRaw, canon)) {
        Accum rawAcc;
        MatchCandidate(ToUpper(normRaw), rawAcc);
        PolicyResult rawRes = r;
        ResolveAccumToResult(rawAcc, rawRes);
        if (static_cast<int>(rawRes.verdict) > static_cast<int>(canonRes.verdict)) {
            r = std::move(rawRes);
        } else {
            r = std::move(canonRes);
        }
    } else {
        r = std::move(canonRes);
    }

    // FILE_ID 双表：硬链接绕过路径规则（T22）。
    // 路径规则已经命中 Deny 时保留更具体的规则 ID（用户看到 BL-003 比 BL-013 更有用）。
    std::wstring idKey;
    if (!r.Denied() && !g_state.hardDeniedIds.empty() && GetFileIdKey(canon, &idKey)) {
        if (g_state.hardDeniedIds.count(idKey)) {
            r.verdict = Verdict::Deny;
            r.ruleId = RuleId::BL_013;
            r.severity = Severity::Crit;
            r.reason = L"该文件与受保护文件是同一个文件（硬链接），路径不同也按受保护处理";
        }
    }

    if (r.verdict != Verdict::Allow) {
        return r;
    }

    // 4.6.4：拿不到真身就按高危算（从严）；但显式 Allow（如 BL-030 Temp）且非未解析绕过仍保持既有行为
    if (!resolved && r.ruleId == RuleId::BL_NONE) {
        r.verdict = Verdict::Confirm;
        r.severity = Severity::High;
        r.reason = L"无法获取该文件的真实路径（可能被独占或拒绝访问），按高危操作处理";
        r.truncated = true;
    }
    return r;
}

PolicyResult PolicyGuard::EvaluateDestination(const std::wstring& destPath) {
    if (!g_readyAtomic.load(std::memory_order_acquire)) {
        std::wstring err;
        Init(&err);
    }

    // 若目标路径已存在，直接走完整 Evaluate（含 FILE_ID 硬链接检查）
    if (!destPath.empty() && GetFileAttributesW(destPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return Evaluate(destPath);
    }

    {
        const DWORD curMask = GetLogicalDrives();
        std::shared_lock<std::shared_mutex> slk(g_mutex);
        if (curMask != g_state.driveMask) {
            slk.unlock();
            std::unique_lock<std::shared_mutex> ulk(g_mutex);
            if (curMask != g_state.driveMask) RefreshVolumesLocked();
        }
    }

    std::shared_lock<std::shared_mutex> lk(g_mutex);
    if (g_state.failClosed) {
        return FailClosedResult(destPath, L"内置规则表自检失败，为避免误删系统文件，所有操作已临时拒绝。请重新安装本程序。");
    }

    PolicyResult r;
    r.target = destPath;

    const std::wstring normDest = PathResolver::Normalize(destPath);
    std::wstring canonDest = normDest;
    bool ancestorResolved = false;

    // 沿父目录向上找到最近存在的目录，解开其重解析点/8.3 短名后再拼回尚不存在的尾部
    std::wstring cur = normDest;
    std::wstring tail;
    for (;;) {
        const size_t slash = cur.find_last_of(L'\\');
        if (slash == std::wstring::npos) break;
        const bool isRootSlash = (slash == 2 && cur.size() >= 3 && cur[1] == L':');
        const std::wstring parent = isRootSlash ? cur.substr(0, 3) : cur.substr(0, slash);
        const std::wstring seg = cur.substr(slash + 1);
        if (!seg.empty()) {
            tail = tail.empty() ? seg : (seg + L"\\" + tail);
        }
        if (GetFileAttributesW(parent.c_str()) != INVALID_FILE_ATTRIBUTES) {
            bool ok = false;
            std::wstring canonParent = PathResolver::CanonicalPath(parent, &ok);
            if (!canonParent.empty()) {
                ancestorResolved = ok;
                if (tail.empty()) {
                    canonDest = canonParent;
                } else {
                    canonDest = (canonParent.back() == L'\\') ? (canonParent + tail)
                                                              : (canonParent + L"\\" + tail);
                }
            }
            break;
        }
        if (isRootSlash || parent == cur) break;
        cur = parent;
    }

    r.canonical = canonDest;

    Accum canonAcc;
    MatchCandidate(ToUpper(canonDest), canonAcc);
    PolicyResult canonRes = r;
    ResolveAccumToResult(canonAcc, canonRes);

    if (!IEquals(normDest, canonDest)) {
        Accum rawAcc;
        MatchCandidate(ToUpper(normDest), rawAcc);
        PolicyResult rawRes = r;
        ResolveAccumToResult(rawAcc, rawRes);
        if (static_cast<int>(rawRes.verdict) > static_cast<int>(canonRes.verdict)) {
            r = std::move(rawRes);
        } else {
            r = std::move(canonRes);
        }
    } else {
        r = std::move(canonRes);
    }

    if (r.verdict != Verdict::Allow) {
        return r;
    }

    if (!ancestorResolved && r.ruleId == RuleId::BL_NONE) {
        r.verdict = Verdict::Confirm;
        r.severity = Severity::High;
        r.reason = L"无法解析目标所在父目录的真实路径，按高危操作处理";
        r.truncated = true;
    }
    return r;
}

PolicyResult PolicyGuard::EvaluateBatch(const std::vector<std::wstring>& paths) {
    if (paths.empty()) {
        PolicyResult r;
        r.verdict = Verdict::Allow;
        r.ruleId = RuleId::BL_NONE;
        return r;
    }

    PolicyResult worst = Evaluate(paths.front());
    for (size_t i = 1; i < paths.size(); ++i) {
        PolicyResult r = Evaluate(paths[i]);
        if (static_cast<int>(r.verdict) > static_cast<int>(worst.verdict)) worst = r;
    }
    if (paths.size() > 500 && worst.verdict == Verdict::Allow) {
        worst.verdict = Verdict::Confirm;
        worst.ruleId = RuleId::BL_018;
        worst.severity = Severity::High;
        worst.reason = L"本次批量操作对象超过 500 个，请确认不是误拖了整个目录";
    }
    return worst;
}

PolicyResult PolicyGuard::EvaluateProcess(const std::wstring& imageFullPath, DWORD pid) {
    if (!g_readyAtomic.load(std::memory_order_acquire)) {
        std::wstring err;
        Init(&err);
    }
    if (g_failClosedAtomic.load(std::memory_order_acquire)) {
        return FailClosedResult(imageFullPath, L"内置规则表自检失败，拒绝终止任何进程。");
    }

    PolicyResult r;
    r.target = imageFullPath;
    r.canonical = imageFullPath;

    if (pid == GetCurrentProcessId()) {
        r.verdict = Verdict::Deny;
        r.ruleId = RuleId::BL_014;
        r.severity = Severity::Crit;
        r.reason = L"不能结束本程序自身";
        return r;
    }
    if (pid == 0 || pid == 4 || imageFullPath.empty()) {
        r.verdict = Verdict::Deny;
        r.ruleId = RuleId::BL_NONE;
        r.severity = Severity::Crit;
        r.reason = L"无法识别或受系统保护的内核/关键进程，拒绝操作";
        return r;
    }
    PolicyResult pr = Evaluate(imageFullPath);
    // 对进程而言，BL-014 仅保护本程序自身 exe（含硬链接），不应误拦仅仅放在同一目录
    // （如 Downloads 或测试目录 build\Release）下的其它独立可执行文件（如 MakeLock.exe）。
    if (pr.Denied() && pr.ruleId == RuleId::BL_014) {
        std::shared_lock<std::shared_mutex> lk(g_mutex);
        const std::wstring upperCanon = ToUpper(pr.canonical);
        const bool isSelfExe = !g_state.selfExeKey.empty() && upperCanon == g_state.selfExeKey;
        if (!isSelfExe) {
            std::wstring idKey;
            const bool isHardDeniedId = !g_state.hardDeniedIds.empty() &&
                                        GetFileIdKey(pr.canonical, &idKey) &&
                                        g_state.hardDeniedIds.count(idKey) != 0;
            if (!isHardDeniedId) {
                pr.verdict = Verdict::Allow;
                pr.ruleId = RuleId::BL_NONE;
                pr.severity = Severity::Info;
                pr.reason.clear();
            }
        }
    }
    // BL-019 保护 SysWOW64 目录不被删除，但不应把该目录下的普通 32 位进程
    // （如 dllhost.exe / prevhost.exe / notepad.exe / svchost.exe）一刀切硬禁，
    // 使其与 System32 下的 64 位同名进程（Confirm）保持一致；真正关键进程仍由
    // ProcessBreakOnTermination 与 kHardDenyProc 硬性拦截。
    if (pr.Denied() && pr.ruleId == RuleId::BL_019) {
        std::shared_lock<std::shared_mutex> lk(g_mutex);
        std::wstring idKey;
        const bool isHardDeniedId = !g_state.hardDeniedIds.empty() &&
                                    GetFileIdKey(pr.canonical, &idKey) &&
                                    g_state.hardDeniedIds.count(idKey) != 0;
        if (!isHardDeniedId) {
            pr.verdict = Verdict::Confirm;
            pr.ruleId = RuleId::BL_016;
            pr.severity = Severity::High;
            pr.reason = L"系统目录下的进程，请确认操作不会影响系统运行";
        }
    }
    return pr;
}

std::wstring PolicyGuard::RuleName(RuleId id) {
    const int idx = static_cast<int>(id);
    if (idx <= 0 || idx > static_cast<int>(std::size(kRuleNames))) return L"BL-000";
    std::wstring name = kRuleNames[idx - 1];
    for (auto& c : name) if (c == L'_') c = L'-';
    return name;
}

const wchar_t* PolicyGuard::VerdictName(Verdict v) {
    switch (v) {
        case Verdict::Allow:   return L"放行";
        case Verdict::Confirm: return L"需确认";
        case Verdict::Deny:    return L"已阻止";
    }
    return L"";
}

std::wstring PolicyGuard::ThreePartMessage(const PolicyResult& r) {
    std::wstring out;
    out += RuleName(r.ruleId);
    out += L" · ";
    out += VerdictName(r.verdict);
    out += L"\n";
    out += r.canonical;
    out += L"\n\n";
    out += r.reason;
    if (r.verdict == Verdict::Deny) {
        out += L"\n此规则为内置保护，无法关闭。";
    }
    return out;
}

}  // namespace ul
