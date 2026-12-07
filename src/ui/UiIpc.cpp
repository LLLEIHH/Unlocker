#include "ui/UiIpc.h"

#include <cstdint>
#include <thread>

#include "common/Log.h"
#include "common/StringUtil.h"

namespace ul {
namespace {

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

void DeliverPaths(HWND hwnd, const std::function<void(std::vector<std::wstring>)>& callback,
                  std::vector<std::wstring> paths) {
    if (callback) {
        callback(std::move(paths));
    } else if (hwnd) {
        auto* heap = new std::vector<std::wstring>(std::move(paths));
        if (!PostMessageW(hwnd, WM_APP_SHELL_PATHS, 0, reinterpret_cast<LPARAM>(heap))) {
            delete heap;
        }
    }
}

void ListenerLoop(HWND hwnd, const std::function<void(std::vector<std::wstring>)>& callback) {
    const std::wstring name = PipeName();
    // 复用同一服务端管道实例（Connect -> Read -> Disconnect 循环），消除每次重连间销毁管道的空窗期
    HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_INBOUND,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS | PIPE_WAIT,
                                   4, 64 * 1024, 64 * 1024, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        LogE(L"UI 管道创建失败：" + std::to_wstring(GetLastError()));
        return;
    }

    for (;;) {
        if (ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
            uint32_t len = 0;
            DWORD got = 0;
            if (ReadFile(pipe, &len, sizeof(len), &got, nullptr) && got == sizeof(len)) {
                if (len == 0) {
                    // 纯唤醒请求（无路径参数启动第二实例）
                    DeliverPaths(hwnd, callback, {});
                } else if (len < 1024 * 1024) {
                    std::string payload(len, '\0');
                    DWORD total = 0;
                    while (total < len) {
                        DWORD part = 0;
                        if (!ReadFile(pipe, payload.data() + total, len - total, &part, nullptr) || part == 0) break;
                        total += part;
                    }
                    if (total == len) {
                        DeliverPaths(hwnd, callback, DecodePaths(payload));
                    }
                }
            }
            DisconnectNamedPipe(pipe);
        } else {
            // 极端错误：短暂退避后继续监听
            Sleep(50);
        }
    }
}

}  // namespace

bool StartUiPipeListener(HWND hwnd) {
    if (!hwnd) return false;
    std::thread([hwnd] { ListenerLoop(hwnd, nullptr); }).detach();
    return true;
}

bool StartUiPipeListenerFn(std::function<void(std::vector<std::wstring>)> callback) {
    if (!callback) return false;
    std::thread([cb = std::move(callback)] { ListenerLoop(nullptr, cb); }).detach();
    return true;
}

}  // namespace ul
