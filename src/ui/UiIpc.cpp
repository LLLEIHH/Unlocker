#include "ui/UiIpc.h"

#include <sddl.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/Privilege.h"

namespace ul {
namespace {

std::mutex        g_listenerMutex;
std::thread       g_listenerThread;
HANDLE            g_stopEvent = nullptr;
std::atomic<bool> g_stopFlag{false};

std::wstring PipeName() {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    return L"\\\\.\\pipe\\Unlocker.UI." + std::to_wstring(session);
}

std::string EncodePaths(const std::vector<std::wstring>& paths) {
    std::string out;
    for (const auto& p : paths) {
        out += Utf16ToUtf8(p);
        out.push_back('\n');
    }
    return out;
}

std::vector<std::wstring> DecodePaths(const std::string& payload) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start < payload.size()) {
        size_t nl = payload.find('\n', start);
        if (nl == std::string::npos) nl = payload.size();
        std::string line = payload.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) out.push_back(Utf8ToUtf16(line));
        start = nl + 1;
    }
    return out;
}

}  // namespace

std::wstring UiPipeName() { return PipeName(); }

bool SendPathsToRunningInstance(const std::vector<std::wstring>& paths, DWORD timeoutMs) {
    const std::wstring name = PipeName();

    // 冷启动竞态 + Explorer 多选并发拉起多实例竞态：
    // WaitNamedPipeW 与 CreateFileW 必须同在总超时预算内重试，否则并发实例会在 CreateFileW
    // 撞到 ERROR_PIPE_BUSY / ERROR_FILE_NOT_FOUND 并静默丢弃路径。
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (;;) {
        h = CreateFileW(name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;

        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PIPE_BUSY && err != ERROR_SEM_TIMEOUT) {
            return false;  // 权限等不可恢复错误直接返回
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) return false;
        const DWORD remaining = static_cast<DWORD>(deadline - now);
        if (err == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(name.c_str(), remaining > 200 ? 200 : remaining);
        } else {
            Sleep(remaining > 35 ? 35 : remaining);
        }
    }

    // 空 paths 时发 len=0 作为「激活已有窗口」的唤醒信号
    const std::string payload = EncodePaths(paths);
    const uint32_t len = static_cast<uint32_t>(payload.size());
    DWORD wrote = 0;
    bool ok = WriteFile(h, &len, sizeof(len), &wrote, nullptr) && wrote == sizeof(len);
    if (ok && len > 0) {
        size_t sent = 0;
        while (sent < len) {
            DWORD part = 0;
            if (!WriteFile(h, payload.data() + sent, static_cast<DWORD>(len - sent), &part, nullptr) ||
                part == 0) {
                ok = false;
                break;
            }
            sent += part;
        }
    }
    FlushFileBuffers(h);
    CloseHandle(h);
    return ok;
}

namespace {

HANDLE CreateUiServerPipe(const std::wstring& name) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    SECURITY_ATTRIBUTES* psa = nullptr;

    const std::wstring sid = CurrentUserSidString();
    if (!sid.empty()) {
        // 仅放行当前用户 SID，并附带 Medium SACL（允许普通权限右键唤醒高权限已有窗口）
        const std::wstring sddl = L"D:(A;;GA;;;" + sid + L")S:(ML;;NW;;;ME)";
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
            sa.nLength = sizeof(sa);
            sa.lpSecurityDescriptor = sd;
            sa.bInheritHandle = FALSE;
            psa = &sa;
        }
    }

    HANDLE pipe = CreateNamedPipeW(
        name.c_str(),
        PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS | PIPE_WAIT,
        1, 64 * 1024, 64 * 1024, 0, psa);
    if (sd) LocalFree(sd);
    return pipe;
}

bool ReadExactOverlapped(HANDLE pipe, HANDLE stopEvent, void* buf, DWORD len, DWORD timeoutMs) {
    HANDLE ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ioEvent) return false;

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    DWORD total = 0;
    bool ok = true;
    while (total < len) {
        if (g_stopFlag.load(std::memory_order_acquire)) { ok = false; break; }
        ResetEvent(ioEvent);
        OVERLAPPED ov{};
        ov.hEvent = ioEvent;
        DWORD part = 0;
        const BOOL r = ReadFile(pipe, static_cast<char*>(buf) + total, len - total, &part, &ov);
        if (!r) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) { ok = false; break; }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                CancelIoEx(pipe, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                ok = false;
                break;
            }
            const DWORD rem = static_cast<DWORD>(deadline - now);
            HANDLE waits[2] = { stopEvent, ioEvent };
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, rem);
            if (w != WAIT_OBJECT_0 + 1) {
                CancelIoEx(pipe, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                ok = false;
                break;
            }
            if (!GetOverlappedResult(pipe, &ov, &part, FALSE)) { ok = false; break; }
        }
        if (part == 0) { ok = false; break; }
        total += part;
    }

    CloseHandle(ioEvent);
    return ok && total == len;
}

void DeliverPaths(HWND hwnd, const std::function<void(std::vector<std::wstring>)>& callback,
                  std::vector<std::wstring> paths) {
    if (g_stopFlag.load(std::memory_order_acquire)) return;
    if (callback) {
        callback(std::move(paths));
    } else if (hwnd && IsWindow(hwnd)) {
        auto* heap = new std::vector<std::wstring>(std::move(paths));
        if (!PostMessageW(hwnd, WM_APP_SHELL_PATHS, 0, reinterpret_cast<LPARAM>(heap))) {
            delete heap;
        }
    }
}

void ListenerLoop(HWND hwnd, const std::function<void(std::vector<std::wstring>)>& callback,
                  HANDLE stopEvent) {
    const std::wstring name = PipeName();
    HANDLE pipe = CreateUiServerPipe(name);
    if (pipe == INVALID_HANDLE_VALUE) {
        LogE(L"UI 管道创建失败：" + std::to_wstring(GetLastError()));
        return;
    }

    HANDLE connEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!connEvent) {
        CloseHandle(pipe);
        return;
    }

    while (!g_stopFlag.load(std::memory_order_acquire)) {
        ResetEvent(connEvent);
        OVERLAPPED ov{};
        ov.hEvent = connEvent;

        BOOL connected = ConnectNamedPipe(pipe, &ov);
        if (!connected) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = { stopEvent, connEvent };
                const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w == WAIT_OBJECT_0) {
                    CancelIoEx(pipe, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                    break;
                }
                if (w == WAIT_OBJECT_0 + 1) {
                    DWORD dummy = 0;
                    connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE);
                }
            } else {
                WaitForSingleObject(stopEvent, 50);
                continue;
            }
        }

        if (connected && !g_stopFlag.load(std::memory_order_acquire)) {
            uint32_t len = 0;
            if (ReadExactOverlapped(pipe, stopEvent, &len, sizeof(len), 3000)) {
                if (len == 0) {
                    // 纯唤醒请求（无路径参数启动第二实例）
                    DeliverPaths(hwnd, callback, {});
                } else if (len < 1024 * 1024) {
                    std::string payload(len, '\0');
                    if (ReadExactOverlapped(pipe, stopEvent, payload.data(), len, 3000)) {
                        DeliverPaths(hwnd, callback, DecodePaths(payload));
                    }
                }
            }
            DisconnectNamedPipe(pipe);
        }
    }

    CloseHandle(connEvent);
    CloseHandle(pipe);
}

bool StartListenerInternal(HWND hwnd, std::function<void(std::vector<std::wstring>)> callback) {
    StopUiPipeListener();
    std::lock_guard<std::mutex> lk(g_listenerMutex);
    g_stopFlag.store(false, std::memory_order_release);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stopEvent) return false;
    HANDLE ev = g_stopEvent;
    g_listenerThread = std::thread([hwnd, cb = std::move(callback), ev] {
        ListenerLoop(hwnd, cb, ev);
    });
    return true;
}

}  // namespace

bool StartUiPipeListener(HWND hwnd) {
    if (!hwnd) return false;
    return StartListenerInternal(hwnd, nullptr);
}

bool StartUiPipeListenerFn(std::function<void(std::vector<std::wstring>)> callback) {
    if (!callback) return false;
    return StartListenerInternal(nullptr, std::move(callback));
}

void StopUiPipeListener() {
    std::thread toJoin;
    HANDLE evToClose = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_listenerMutex);
        g_stopFlag.store(true, std::memory_order_release);
        if (g_stopEvent) SetEvent(g_stopEvent);
        toJoin = std::move(g_listenerThread);
        evToClose = g_stopEvent;
        g_stopEvent = nullptr;
    }
    if (toJoin.joinable()) toJoin.join();
    if (evToClose) CloseHandle(evToClose);
}

}  // namespace ul
