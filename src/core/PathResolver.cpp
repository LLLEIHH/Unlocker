#include "core/PathResolver.h"

#include <winioctl.h>
#include <algorithm>
#include <mutex>
#include <utility>

#include "common/Log.h"
#include "common/StringUtil.h"

namespace ul {
namespace {

struct DeviceMap {
    // 设备前缀 -> 盘符（含尾部反斜杠规范），按长度倒序匹配
    PathResolver::DeviceMapEntries entries;  // <\Device\HarddiskVolume3, C:>
    DWORD driveMask = 0;
};

std::mutex g_mapMutex;
DeviceMap  g_map;
bool       g_inited = false;

void BuildMapLocked() {
    g_map.entries.clear();
    g_map.driveMask = GetLogicalDrives();
    wchar_t drives[512]{};
    DWORD n = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(drives)), drives);
    if (n == 0 || n > std::size(drives)) return;
    for (wchar_t* p = drives; *p; p += wcslen(p) + 1) {
        std::wstring root = p;                       // "C:\"
        if (root.size() < 2) continue;
        std::wstring letter = root.substr(0, 2);     // "C:"
        wchar_t target[1024]{};
        if (QueryDosDeviceW(letter.c_str(), target, static_cast<DWORD>(std::size(target)))) {
            g_map.entries.emplace_back(std::wstring(target), letter);
        }
    }
    // 长前缀优先，避免 \Device\HarddiskVolume1 抢走 \Device\HarddiskVolume11
    std::sort(g_map.entries.begin(), g_map.entries.end(),
              [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
}

void EnsureMapFreshLocked() {
    const DWORD mask = GetLogicalDrives();
    if (!g_inited || mask != g_map.driveMask) {
        g_inited = true;
        BuildMapLocked();
    }
}

// 避免在栈上分配 64KB 缓冲区并清零：常见路径用 512 字符快路径，超长路径自动走堆分配
std::wstring CallFullPathName(const std::wstring& p) {
    wchar_t stackBuf[512];
    DWORD n = GetFullPathNameW(p.c_str(), static_cast<DWORD>(std::size(stackBuf)), stackBuf, nullptr);
    if (n == 0) return {};
    if (n < std::size(stackBuf)) return std::wstring(stackBuf, n);
    std::wstring heap(n, L'\0');
    DWORD n2 = GetFullPathNameW(p.c_str(), n, heap.data(), nullptr);
    if (n2 > 0 && n2 < n) {
        heap.resize(n2);
        return heap;
    }
    return {};
}

std::wstring CallLongPathName(const std::wstring& p) {
    wchar_t stackBuf[512];
    DWORD n = GetLongPathNameW(p.c_str(), stackBuf, static_cast<DWORD>(std::size(stackBuf)));
    if (n == 0) return {};
    if (n < std::size(stackBuf)) return std::wstring(stackBuf, n);
    std::wstring heap(n, L'\0');
    DWORD n2 = GetLongPathNameW(p.c_str(), heap.data(), n);
    if (n2 > 0 && n2 < n) {
        heap.resize(n2);
        return heap;
    }
    return {};
}

std::wstring CallShortPathName(const std::wstring& p) {
    wchar_t stackBuf[512];
    DWORD n = GetShortPathNameW(p.c_str(), stackBuf, static_cast<DWORD>(std::size(stackBuf)));
    if (n == 0) return {};
    if (n < std::size(stackBuf)) return std::wstring(stackBuf, n);
    std::wstring heap(n, L'\0');
    DWORD n2 = GetShortPathNameW(p.c_str(), heap.data(), n);
    if (n2 > 0 && n2 < n) {
        heap.resize(n2);
        return heap;
    }
    return {};
}

std::wstring CallFinalPathName(HANDLE h, DWORD flags) {
    wchar_t stackBuf[512];
    DWORD n = GetFinalPathNameByHandleW(h, stackBuf, static_cast<DWORD>(std::size(stackBuf)), flags);
    if (n == 0) return {};
    if (n < std::size(stackBuf)) return std::wstring(stackBuf, n);
    std::wstring heap(n, L'\0');
    DWORD n2 = GetFinalPathNameByHandleW(h, heap.data(), n, flags);
    if (n2 > 0 && n2 < n) {
        heap.resize(n2);
        return heap;
    }
    return {};
}

}  // namespace

bool PathResolver::Init() {
    std::lock_guard<std::mutex> lk(g_mapMutex);
    EnsureMapFreshLocked();
    return !g_map.entries.empty();
}

void PathResolver::RefreshDeviceMap() {
    std::lock_guard<std::mutex> lk(g_mapMutex);
    g_inited = true;
    BuildMapLocked();
}

PathResolver::DeviceMapEntries PathResolver::DeviceMapSnapshot() {
    std::lock_guard<std::mutex> lk(g_mapMutex);
    EnsureMapFreshLocked();
    return g_map.entries;
}

std::wstring PathResolver::DeviceToDosWithMap(const DeviceMapEntries& map,
                                              const std::wstring& devicePath) {
    for (const auto& [dev, letter] : map) {
        if (IStartsWith(devicePath, dev)) {
            if (devicePath.size() > dev.size() && devicePath[dev.size()] != L'\\') continue;
            return letter + devicePath.substr(dev.size());
        }
    }
    return {};
}

std::wstring PathResolver::StripPrefix(std::wstring p) {
    auto isDrivePrefix = [](const std::wstring& s) {
        return s.size() >= 2 &&
               ((s[0] >= L'A' && s[0] <= L'Z') || (s[0] >= L'a' && s[0] <= L'z')) &&
               s[1] == L':';
    };
    auto stripGlobalOrUnc = [](std::wstring& s) -> bool {
        // \\?\UNC\server\share / \??\UNC\server\share -> \\server\share
        if (s.size() >= 4 && _wcsnicmp(s.c_str(), L"UNC\\", 4) == 0) {
            s = L"\\\\" + s.substr(4);
            return true;
        }
        // \\?\GLOBALROOT\Device\... / \\?\GLOBALROOT\??\C:\... -> \Device\... / \??\C:\...
        if (s.size() >= 11 && _wcsnicmp(s.c_str(), L"GLOBALROOT\\", 11) == 0) {
            s = s.substr(10);   // 保留前导反斜杠
            return true;
        }
        return false;
    };

    for (;;) {
        if (p.size() >= 4 && p.compare(0, 4, L"\\\\?\\") == 0) {
            p = p.substr(4);
            stripGlobalOrUnc(p);
            continue;
        }
        if (p.size() >= 4 && p.compare(0, 4, L"\\??\\") == 0) {
            p = p.substr(4);
            stripGlobalOrUnc(p);
            continue;
        }
        if (p.size() >= 10 && _wcsnicmp(p.c_str(), L"\\GLOBAL??\\", 10) == 0) {
            p = p.substr(10);
            stripGlobalOrUnc(p);
            continue;
        }
        if (p.size() >= 4 && p.compare(0, 4, L"\\\\.\\") == 0) {
            std::wstring rest = p.substr(4);
            const bool isFileLike =
                isDrivePrefix(rest) ||
                (rest.size() >= 11 && _wcsnicmp(rest.c_str(), L"GLOBALROOT\\", 11) == 0) ||
                (rest.size() >= 4 && _wcsnicmp(rest.c_str(), L"UNC\\", 4) == 0) ||
                (rest.size() >= 4 && rest.compare(0, 4, L"\\\\?\\") == 0) ||
                (rest.size() >= 4 && rest.compare(0, 4, L"\\??\\") == 0) ||
                (rest.size() >= 10 && _wcsnicmp(rest.c_str(), L"\\GLOBAL??\\", 10) == 0);
            if (isFileLike) {
                p = std::move(rest);
                stripGlobalOrUnc(p);
                continue;
            }
        }
        break;
    }
    return p;
}

std::wstring PathResolver::CollapseDots(const std::wstring& p) {
    // 处理 C:\a\..\b 与 C:\a\.\b，就地压栈，不依赖文件是否存在
    if (p.size() < 3) return p;
    const bool unc = IsUncPath(p);

    std::wstring prefix;
    std::wstring rest = p;
    if (!unc && p[1] == L':') {
        prefix = p.substr(0, 3);     // "C:\"
        rest = p.substr(3);
    } else if (unc) {
        // \\server\share 之后的部分才参与折叠
        size_t pos = p.find(L'\\', 2);
        if (pos == std::wstring::npos) return p;
        pos = p.find(L'\\', pos + 1);
        if (pos == std::wstring::npos) return p;
        prefix = p.substr(0, pos + 1);
        rest = p.substr(pos + 1);
    } else if (!p.empty() && p[0] == L'\\') {
        prefix = L"\\";
        rest = p.substr(1);
    }

    std::vector<std::wstring> stack;
    for (auto& seg : Split(rest, L'\\')) {
        if (seg.empty() || seg == L".") continue;
        if (seg == L"..") {
            if (!stack.empty()) stack.pop_back();
            continue;
        }
        stack.push_back(TrimRightDotsSpaces(seg));
    }

    std::wstring out = prefix;
    for (size_t i = 0; i < stack.size(); ++i) {
        if (i) out += L'\\';
        out += stack[i];
    }
    return out;
}

std::wstring PathResolver::GetLongPathBestEffort(const std::wstring& p) {
    std::wstring out = CallLongPathName(p);
    return out.empty() ? p : out;
}

std::wstring PathResolver::DeviceToDos(const std::wstring& devicePath) {
    std::lock_guard<std::mutex> lk(g_mapMutex);
    EnsureMapFreshLocked();
    return DeviceToDosWithMap(g_map.entries, devicePath);
}

std::wstring PathResolver::DosToDevice(const std::wstring& dosPath) {
    if (dosPath.size() < 2 || dosPath[1] != L':') return {};
    std::wstring letter = dosPath.substr(0, 2);
    wchar_t target[1024]{};
    if (!QueryDosDeviceW(letter.c_str(), target, static_cast<DWORD>(std::size(target)))) return {};
    return std::wstring(target) + dosPath.substr(2);
}

std::wstring PathResolver::ExpandShortNames(const std::wstring& path) {
    if (path.empty() || path.find(L'~') == std::wstring::npos) return path;
    std::wstring out = CallLongPathName(path);
    return out.empty() ? path : out;
}

std::wstring PathResolver::Normalize(const std::wstring& rawIn) {
    if (rawIn.empty()) return {};
    Init();

    std::wstring p = rawIn;
    for (auto& c : p) if (c == L'/') c = L'\\';

    p = StripPrefix(p);

    if (p.size() >= 2 && p.compare(0, 2, L"\\\\") != 0) {
        const std::wstring dos = DeviceToDos(p);
        if (!dos.empty()) p = dos;
    }

    // 裸盘符 "C:"（例如 \\.\C: 剥前缀后）应视为卷根 "C:\"，避免 GetFullPathNameW 解析成当前工作目录
    if (IsVolumeRoot(p) && p.size() == 2) {
        p.push_back(L'\\');
    }

    // GetFullPathName 负责折叠 . / ..，相对路径也一并基于当前目录解析
    std::wstring full = CallFullPathName(p);
    if (!full.empty()) p = std::move(full);
    else p = CollapseDots(p);

    p = CollapseDots(p);
    p = GetLongPathBestEffort(p);
    p = NormalizeSeparators(p);
    return p;
}

std::wstring PathResolver::Key(const std::wstring& raw) {
    return ToUpper(Normalize(raw));
}

std::wstring PathResolver::NormalizeKeepSpelling(const std::wstring& rawIn) {
    if (rawIn.empty()) return {};
    std::wstring p = rawIn;
    for (auto& c : p) if (c == L'/') c = L'\\';

    p = StripPrefix(std::move(p));

    if (p.size() >= 2 && p.compare(0, 2, L"\\\\") != 0) {
        const std::wstring dos = DeviceToDos(p);
        if (!dos.empty()) p = dos;
    }

    if (IsVolumeRoot(p) && p.size() == 2) {
        p.push_back(L'\\');
    }

    std::wstring full = CallFullPathName(p);
    if (!full.empty()) p = std::move(full);
    else p = CollapseDots(p);

    p = CollapseDots(p);
    return NormalizeSeparators(p);   // 刻意不调用 GetLongPathBestEffort
}

bool PathResolver::PathEqual(const std::wstring& a, const std::wstring& b) {
    return IEquals(Normalize(a), Normalize(b));
}

std::wstring PathResolver::CanonicalFromHandle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return {};
    // FILE_NAME_NORMALIZED | VOLUME_NAME_DOS：解开 junction / 短名，返回 DOS 卷路径
    std::wstring p = CallFinalPathName(h, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (p.empty()) p = CallFinalPathName(h, 0);
    if (p.empty()) return {};
    p = StripPrefix(std::move(p));
    return NormalizeSeparators(std::move(p));
}

std::wstring PathResolver::CanonicalPath(const std::wstring& raw, bool* resolved) {
    if (resolved) *resolved = false;
    if (raw.empty()) return {};

    // 4.6.4：这里绝不能带 FILE_FLAG_OPEN_REPARSE_POINT —— 要的是真身，不是链接本身
    HANDLE h = CreateFileW(raw.c_str(),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS,
                           nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        std::wstring c = CanonicalFromHandle(h);
        CloseHandle(h);
        if (!c.empty()) {
            if (resolved) *resolved = true;
            return c;
        }
    }

    std::wstring fallback = Normalize(raw);
    std::wstring reparse  = ResolveReparseLoops(fallback);
    if (resolved) *resolved = false;
    return reparse.empty() ? fallback : reparse;
}

namespace {

constexpr ULONG kSymlinkFlagRelative = 0x00000001;

// REPARSE_DATA_BUFFER 定义在 ntifs.h，SDK 的 winioctl.h 里没有；这里按官方布局声明。
// 注意：SymbolicLinkReparseBuffer 比 MountPointReparseBuffer 多一个 4 字节 Flags 字段！
struct ReparseBuffer {
    ULONG  ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    union {
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            ULONG  Flags;
            WCHAR  PathBuffer[1];
        } SymbolicLink;
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            WCHAR  PathBuffer[1];
        } MountPoint;
    };
};

bool ReadReparseTarget(const std::wstring& path, std::wstring& outTarget) {
    // 先用 GetFileAttributesW 快速过滤普通目录/文件，避免无谓的 CreateFileW + DeviceIoControl
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        return false;
    }

    HANDLE h = CreateFileW(path.c_str(), FILE_READ_EA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                        nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) return false;

    std::vector<BYTE> buf(MAXIMUM_REPARSE_DATA_BUFFER_SIZE + 16, 0);
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.data(),
                              static_cast<DWORD>(buf.size()), &ret, nullptr);
    CloseHandle(h);
    if (!ok || ret < 16) return false;

    auto* hdr = reinterpret_cast<const ReparseBuffer*>(buf.data());
    const BYTE* base = nullptr;
    USHORT off = 0;
    USHORT len = 0;
    bool relative = false;

    if (hdr->ReparseTag == IO_REPARSE_TAG_SYMLINK) {
        const size_t minHdr = offsetof(ReparseBuffer, SymbolicLink.PathBuffer);
        if (ret < minHdr) return false;
        base = reinterpret_cast<const BYTE*>(hdr->SymbolicLink.PathBuffer);
        off  = hdr->SymbolicLink.SubstituteNameOffset;
        len  = hdr->SymbolicLink.SubstituteNameLength;
        relative = (hdr->SymbolicLink.Flags & kSymlinkFlagRelative) != 0;
    } else if (hdr->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT) {
        const size_t minHdr = offsetof(ReparseBuffer, MountPoint.PathBuffer);
        if (ret < minHdr) return false;
        base = reinterpret_cast<const BYTE*>(hdr->MountPoint.PathBuffer);
        off  = hdr->MountPoint.SubstituteNameOffset;
        len  = hdr->MountPoint.SubstituteNameLength;
    } else {
        return false;
    }

    if (len == 0 || (off % sizeof(wchar_t)) != 0 || (len % sizeof(wchar_t)) != 0) return false;
    const size_t baseOff = static_cast<size_t>(base - buf.data());
    if (baseOff + static_cast<size_t>(off) + static_cast<size_t>(len) > ret) return false;

    const wchar_t* p = reinterpret_cast<const wchar_t*>(base + off);
    std::wstring rawTarget(p, len / sizeof(wchar_t));
    if (relative) {
        // 相对符号链接必须基于链接所在父目录展开，而不是进程当前工作目录
        const size_t slash = path.find_last_of(L'\\');
        if (slash != std::wstring::npos) {
            rawTarget = path.substr(0, slash + 1) + rawTarget;
        }
    }
    outTarget = PathResolver::Normalize(rawTarget);
    return !outTarget.empty();
}

}  // namespace

std::wstring PathResolver::ResolveReparseLoops(const std::wstring& path, int maxDepth) {
    if (path.size() < 3) return path;

    std::wstring current = path;
    for (int depth = 0; depth < maxDepth; ++depth) {
        // 逐段推进，遇到重解析点就把前缀替换为它的目标，然后重新开始
        bool replaced = false;
        size_t pos = 0;
        if (!IsUncPath(current) && current.size() > 2 && current[1] == L':') pos = 3;

        for (;;) {
            size_t next = current.find(L'\\', pos);
            if (next == std::wstring::npos) next = current.size();
            std::wstring prefix = current.substr(0, next);
            if (prefix.size() > 2) {
                std::wstring target;
                if (ReadReparseTarget(prefix, target)) {
                    std::wstring tail = current.substr(next);
                    if (!target.empty() && target.back() == L'\\' && !tail.empty() && tail.front() == L'\\') {
                        tail.erase(tail.begin());
                    }
                    current = target + tail;
                    current = Normalize(current);
                    replaced = true;
                    break;
                }
            }
            if (next >= current.size()) break;
            pos = next + 1;
        }
        if (!replaced) return current;
    }
    return current;
}

std::vector<std::wstring> PathResolver::ComparisonKeys(const std::wstring& path) {
    std::vector<std::wstring> keys;
    auto push = [&keys](const std::wstring& v) {
        if (v.empty()) return;
        std::wstring k = ToUpper(v);
        for (const auto& e : keys) if (e == k) return;
        keys.push_back(k);
    };

    bool resolved = false;
    std::wstring canon = CanonicalPath(path, &resolved);
    push(canon);

    std::wstring norm = Normalize(path);
    push(norm);

    // 句柄名保留「打开时使用的拼写」：如果输入里带 8.3 短名（CI 的 %TEMP% 就是
    // C:\Users\RUNNER~1\...），Normalize 会把它展开成长名，两边就永远对不上。
    // 所以额外保留原样拼写，并给每种拼写都生成设备形式。
    std::wstring given = NormalizeKeepSpelling(path);
    push(given);

    auto pushDevice = [&push](const std::wstring& dos) {
        const std::wstring dev = DosToDevice(dos);
        if (!dev.empty()) push(NormalizeSeparators(dev));
    };

    pushDevice(canon);
    if (_wcsicmp(norm.c_str(), canon.c_str()) != 0) pushDevice(norm);
    if (_wcsicmp(given.c_str(), norm.c_str()) != 0) pushDevice(given);

    // 全短名形式：对方可能整条路径都用短名打开
    const std::wstring sp = CallShortPathName(norm);
    if (!sp.empty()) {
        push(sp);
        pushDevice(sp);
    }

    return keys;
}

std::wstring PathResolver::SelfExePath() {
    wchar_t buf[MAX_PATH * 4]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return {};
    return std::wstring(buf, n);
}

std::wstring PathResolver::SelfDir() {
    std::wstring exe = SelfExePath();
    const size_t pos = exe.find_last_of(L'\\');
    if (pos == std::wstring::npos) return {};
    if (pos == 2 && exe[1] == L':') return exe.substr(0, 3);   // 盘符根目录保留 "D:\"，避免退化成相对路径 "D:"
    return exe.substr(0, pos);
}

}  // namespace ul
