#include "core/Privilege.h"

#include <sddl.h>

#include <vector>

#include "common/Handles.h"
#include "common/Log.h"

namespace ul {
namespace {

// AdjustTokenPrivileges 的返回值不能当作「已启用」的证据
bool SetPrivilegeEnabled(HANDLE tok, const TOKEN_PRIVILEGES& tp, DWORD* outErr) {
    SetLastError(ERROR_SUCCESS);
    if (!AdjustTokenPrivileges(tok, FALSE, const_cast<TOKEN_PRIVILEGES*>(&tp), 0, nullptr, nullptr)) {
        if (outErr) *outErr = GetLastError();
        return false;
    }
    const DWORD err = GetLastError();
    if (outErr) *outErr = err;
    return err == ERROR_SUCCESS;
}

}  // namespace

bool EnablePrivilege(const wchar_t* name, bool* assigned) {
    if (assigned) *assigned = false;

    HANDLE rawTok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &rawTok)) {
        LogW(L"OpenProcessToken 失败: " + std::to_wstring(GetLastError()));
        return false;
    }
    Handle tok(rawTok);

    LUID luid{};
    bool ok = false;
    DWORD lastErr = ERROR_SUCCESS;
    if (LookupPrivilegeValueW(nullptr, name, &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

        ok = SetPrivilegeEnabled(tok.get(), tp, &lastErr);
        if (assigned) *assigned = ok;
    } else {
        lastErr = GetLastError();
    }
    tok.reset();

    if (!ok) {
        LogW(std::wstring(L"特权未启用: ") + name + L"（" + std::to_wstring(lastErr) + L"）");
    }
    return ok;
}

// 内部辅助已上移
PrivilegeReport EnableWorkerPrivileges() {
    PrivilegeReport r;
    r.debug   = EnablePrivilege(SE_DEBUG_NAME);
    r.backup  = EnablePrivilege(SE_BACKUP_NAME);
    r.restore = EnablePrivilege(SE_RESTORE_NAME);
    LogI(L"worker 特权：debug=" + std::to_wstring(r.debug) + L" backup=" + std::to_wstring(r.backup) +
         L" restore=" + std::to_wstring(r.restore));
    return r;
}

bool IsElevated() {
    HANDLE rawTok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawTok)) return false;
    Handle tok(rawTok);
    TOKEN_ELEVATION e{};
    DWORD len = 0;
    const BOOL ok = GetTokenInformation(tok.get(), TokenElevation, &e, sizeof(e), &len);
    return ok && e.TokenIsElevated != 0;
}

bool IsCurrentProcessElevated() { return IsElevated(); }

namespace {

std::wstring SidToString(PSID sid) {
    if (!sid) return {};
    LPWSTR str = nullptr;
    if (!ConvertSidToStringSidW(sid, &str)) return {};
    std::wstring out = str;
    LocalFree(str);
    return out;
}

}  // namespace

std::wstring CurrentUserSidString() {
    HANDLE rawTok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawTok)) return {};
    Handle tok(rawTok);
    BYTE buf[256]{};
    DWORD len = 0;
    if (GetTokenInformation(tok.get(), TokenUser, buf, sizeof(buf), &len)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf);
        return SidToString(tu->User.Sid);
    }
    return {};
}

std::wstring UserSidStringOfProcess(DWORD pid) {
    Handle h(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!h) return {};
    HANDLE rawTok = nullptr;
    if (!OpenProcessToken(h.get(), TOKEN_QUERY, &rawTok)) return {};
    Handle tok(rawTok);
    BYTE buf[256]{};
    DWORD len = 0;
    if (GetTokenInformation(tok.get(), TokenUser, buf, sizeof(buf), &len)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf);
        return SidToString(tu->User.Sid);
    }
    return {};
}

bool GetProcessCreationTime(DWORD pid, unsigned long long* out) {
    Handle h(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!h) return false;
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(h.get(), &c, &e, &k, &u)) return false;
    if (out) {
        *out = (static_cast<unsigned long long>(c.dwHighDateTime) << 32) | c.dwLowDateTime;
    }
    return true;
}

std::wstring QueryProcessImagePath(HANDLE hProc) {
    if (!hProc) return {};
    wchar_t stackBuf[512];
    DWORD len = static_cast<DWORD>(std::size(stackBuf));
    if (QueryFullProcessImageNameW(hProc, 0, stackBuf, &len)) {
        return std::wstring(stackBuf, len);
    }
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        std::wstring heap(32768, L'\0');
        DWORD len2 = static_cast<DWORD>(heap.size());
        if (QueryFullProcessImageNameW(hProc, 0, heap.data(), &len2)) {
            heap.resize(len2);
            return heap;
        }
    }
    return {};
}

}  // namespace ul
