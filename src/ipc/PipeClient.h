#pragma once
// UI/CLI 侧：拉起 worker、发请求、读进度（方案 4.10.4）。
// UAC 弹窗会一直阻塞到用户点确认，所以 EnsureStarted 必须在工作线程调用。
#include <windows.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "ipc/Json.h"
#include "ipc/Protocol.h"

namespace ul {

class PipeClient {
public:
    using ResponseFn = std::function<void(const json::Value&)>;

    PipeClient() = default;
    ~PipeClient();
    PipeClient(const PipeClient&)            = delete;
    PipeClient& operator=(const PipeClient&) = delete;

    // 拉起 worker（首次会弹 UAC）并完成 hello 握手。已连接则直接复用。
    bool EnsureStarted(std::wstring* err);

    // 发一条请求，逐帧回调（progress 与最终结果都会进 fn）。
    // allowSpawn=false 时仅复用已连接且存活的 worker，不触发新的 UAC 提权。
    bool Request(const IpcRequest& req, const ResponseFn& fn, std::wstring* err,
                 DWORD timeoutMs = 120000, bool allowSpawn = true);

    void Stop();
    // 强行取消正在阻塞的管道读写（可从另一线程在退出窗口时调用，避免死锁）
    void CancelActiveIo();
    bool Connected() const;
    bool WorkerAlive() const;
    bool ReadyAndAlive() const;
    DWORD WorkerPid() const;
    std::wstring PipeName() const { return pipeName_; }

    static std::wstring MakePipeName();
    static std::wstring SelfExePath();

private:
    bool Connect(std::wstring* err);
    void Cleanup();
    HANDLE PipeHandle() const;

    mutable std::mutex pipeMutex_;
    HANDLE             pipe_   = nullptr;
    HANDLE             proc_   = nullptr;
    std::wstring       pipeName_;
    uint64_t           nextId_ = 1;
    bool               hello_  = false;
    std::atomic<bool>  stopRequested_{false};
};

}  // namespace ul
