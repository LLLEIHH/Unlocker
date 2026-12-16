#include "core/RebootScheduler.h"

#include <utility>
#include <vector>

#include "common/StringUtil.h"
#include "core/PathResolver.h"

namespace ul {
namespace {

constexpr wchar_t kPendingKey[] =
    L"SYSTEM\\CurrentControlSet\\Control\\Session Manager";

using PendingPair = std::pair<std::wstring, std::wstring>;

bool ReadPendingPairs(std::vector<PendingPair>* pairs) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kPendingKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return false;

    DWORD type = 0;
    DWORD bytes = 0;
    bool ok = false;
    if (RegQueryValueExW(key, L"PendingFileRenameOperations", nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
        type == REG_MULTI_SZ && bytes > 0) {
        const size_t totalChars = bytes / sizeof(wchar_t);
        std::vector<wchar_t> buf(totalChars + 2, L'\0');
        DWORD actualBytes = bytes;
        if (RegQueryValueExW(key, L"PendingFileRenameOperations", nullptr, &type,
                             reinterpret_cast<BYTE*>(buf.data()), &actualBytes) == ERROR_SUCCESS) {
            const size_t chars = actualBytes / sizeof(wchar_t);
            // PendingFileRenameOperations 以 (src, dst) 两串成对存放；
            // 删除操作对应的 dst 是空串（产生 \0\0），绝不能在遇到空 dst 时提前 break！
            for (size_t i = 0; i < chars;) {
                const size_t srcLen = wcsnlen(buf.data() + i, chars - i);
                if (srcLen == 0) break;   // 真正的表尾（空 src）
                std::wstring src(buf.data() + i, srcLen);
                i += srcLen + 1;
                if (i >= chars) {
                    if (pairs) pairs->emplace_back(std::move(src), std::wstring());
                    break;
                }

                const size_t dstLen = wcsnlen(buf.data() + i, chars - i);
                std::wstring dst;
                if (dstLen > 0) {
                    const wchar_t* d = buf.data() + i;
                    size_t dlen = dstLen;
                    // MOVEFILE_REPLACE_EXISTING 会在 dst 前加 '!' 前缀
                    if (d[0] == L'!' && dlen > 1) { ++d; --dlen; }
                    dst.assign(d, dlen);
                }
                if (pairs) pairs->emplace_back(std::move(src), std::move(dst));
                i += dstLen + 1;
            }
            ok = true;
        }
    }
    RegCloseKey(key);
    return ok;
}

bool HasPendingOp(const std::wstring& from, const std::wstring& to) {
    std::vector<PendingPair> pairs;
    if (!ReadPendingPairs(&pairs)) return false;
    const std::wstring fromKey = ToUpper(PathResolver::Normalize(from));
    const std::wstring toKey = to.empty() ? std::wstring() : ToUpper(PathResolver::Normalize(to));
    for (const auto& [src, dst] : pairs) {
        if (ToUpper(PathResolver::Normalize(src)) != fromKey) continue;
        if (toKey.empty()) {
            if (dst.empty()) return true;
        } else if (!dst.empty() && ToUpper(PathResolver::Normalize(dst)) == toKey) {
            return true;
        }
    }
    return false;
}

bool VolumeMountRoot(const std::wstring& path, std::wstring* out) {
    if (path.empty()) return false;
    std::wstring cur = PathResolver::Normalize(path);
    if (cur.empty()) return false;

    for (;;) {
        wchar_t vol[MAX_PATH * 4]{};
        if (GetVolumePathNameW(cur.c_str(), vol, static_cast<DWORD>(std::size(vol)))) {
            if (out) *out = ToUpper(NormalizeSeparators(std::wstring(vol)));
            return true;
        }
        const size_t slash = cur.find_last_of(L'\\');
        if (slash == std::wstring::npos) break;
        const bool isRootSlash = (slash == 2 && cur.size() >= 3 && cur[1] == L':');
        const std::wstring parent = isRootSlash ? cur.substr(0, 3) : cur.substr(0, slash);
        if (parent == cur) break;
        cur = parent;
    }
    return false;
}

bool SameVolume(const std::wstring& from, const std::wstring& to) {
    std::wstring v1, v2;
    if (VolumeMountRoot(from, &v1) && VolumeMountRoot(to, &v2)) {
        return IEquals(v1, v2);
    }
    const std::wstring nf = PathResolver::Normalize(from);
    const std::wstring nt = PathResolver::Normalize(to);
    if (nf.size() >= 2 && nf[1] == L':' && nt.size() >= 2 && nt[1] == L':') {
        return ToUpper(nf.substr(0, 2)) == ToUpper(nt.substr(0, 2));
    }
    return true;
}

}  // namespace

bool RebootScheduler::ScheduleDelete(const std::wstring& path, DWORD* err) {
    // 防止对同一目标重复写入多条相同的 PendingFileRenameOperations 项
    if (HasPendingOp(path, L"")) {
        if (err) *err = 0;
        return true;
    }
    SetLastError(ERROR_SUCCESS);
    if (MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT)) {
        if (err) *err = 0;
        return true;
    }
    // 常见失败：非管理员（没有 SeRestorePrivilege）或路径不是完整 Win32 路径
    const DWORD e = GetLastError();
    if (err) *err = e;
    return false;
}

bool RebootScheduler::ScheduleMove(const std::wstring& from, const std::wstring& to, DWORD* err) {
    // SMSS 开机处理 PendingFileRenameOperations 仅支持同卷移动；跨卷写入虽返回成功但开机必静默失败
    if (!SameVolume(from, to)) {
        SetLastError(ERROR_NOT_SAME_DEVICE);
        if (err) *err = ERROR_NOT_SAME_DEVICE;
        return false;
    }
    if (HasPendingOp(from, to)) {
        if (err) *err = 0;
        return true;
    }
    SetLastError(ERROR_SUCCESS);
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_DELAY_UNTIL_REBOOT)) {
        if (err) *err = 0;
        return true;
    }
    const DWORD e = GetLastError();
    if (err) *err = e;
    return false;
}

bool RebootScheduler::IsScheduled(const std::wstring& path) {
    std::vector<PendingPair> pairs;
    if (!ReadPendingPairs(&pairs)) return false;
    const std::wstring key = ToUpper(PathResolver::Normalize(path));
    for (const auto& [src, dst] : pairs) {
        if (ToUpper(PathResolver::Normalize(src)) == key) return true;
        if (!dst.empty() && ToUpper(PathResolver::Normalize(dst)) == key) return true;
    }
    return false;
}

std::wstring RebootScheduler::Explain() {
    return L"已排队到重启后执行：Windows 会在下次启动、任何用户态进程运行之前由 SMSS 处理该操作，所以必定成功。"
           L"在此之前文件仍然存在，属于正常现象。";
}

}  // namespace ul
