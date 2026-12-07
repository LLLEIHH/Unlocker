#include "core/RebootScheduler.h"

#include <vector>

#include "common/StringUtil.h"
#include "core/PathResolver.h"

namespace ul {
namespace {

constexpr wchar_t kPendingKey[] =
    L"SYSTEM\\CurrentControlSet\\Control\\Session Manager";

bool ReadPending(std::vector<std::wstring>* entries) {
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
                if (entries) entries->emplace_back(buf.data() + i, srcLen);
                i += srcLen + 1;
                if (i >= chars) break;

                const size_t dstLen = wcsnlen(buf.data() + i, chars - i);
                if (dstLen > 0) {
                    const wchar_t* d = buf.data() + i;
                    size_t dlen = dstLen;
                    // MOVEFILE_REPLACE_EXISTING 会在 dst 前加 '!' 前缀
                    if (d[0] == L'!' && dlen > 1) { ++d; --dlen; }
                    if (entries) entries->emplace_back(d, dlen);
                }
                i += dstLen + 1;
            }
            ok = true;
        }
    }
    RegCloseKey(key);
    return ok;
}

}  // namespace

bool RebootScheduler::ScheduleDelete(const std::wstring& path, DWORD* err) {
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
    std::vector<std::wstring> entries;
    if (!ReadPending(&entries)) return false;
    const std::wstring key = ToUpper(PathResolver::Normalize(path));
    for (const auto& e : entries) {
        if (ToUpper(PathResolver::Normalize(e)) == key) return true;
    }
    return false;
}

std::wstring RebootScheduler::Explain() {
    return L"已排队到重启后执行：Windows 会在下次启动、任何用户态进程运行之前由 SMSS 处理该操作，所以必定成功。"
           L"在此之前文件仍然存在，属于正常现象。";
}

}  // namespace ul
