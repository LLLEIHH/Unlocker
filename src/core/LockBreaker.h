#pragma once
// 分级拆锁（方案 4.4）：副作用从小到大，任何一级成功就停。
//   Level 0 正常操作 / Level 1 POSIX 语义删除 / Level 2 关闭远程句柄
//   Level 3 远程卸 DLL 映像（正式不实现：跨进程注入 FreeLibrary 极易触发 EDR 告警且易导致宿主崩溃）
//   Level 4 终止进程 / Level 5 重启后执行
#include <windows.h>
#include <atomic>
#include <string>
#include <vector>

namespace ul {

// FILE_DISPOSITION_INFO_EX（老 SDK 没有就自己定义）；21 是 FileDispositionInfoEx 的信息类
struct FILE_DISPOSITION_INFO_EX_ {
    DWORD Flags;
};
constexpr int kFileDispositionInfoEx = 21;

constexpr DWORD kDispositionDelete        = 0x00000001;
constexpr DWORD kDispositionPosixSemantics = 0x00000002;
constexpr DWORD kDispositionIgnoreReadonly = 0x00000010;

struct KillCheckResult {
    bool         allowed      = false;
    bool         policyDenied = false;
    bool         highRiskProc = false;   // svchost.exe / explorer.exe 或 Windows 系统目录进程（BL-016）
    bool         mismatch     = false;   // PID 已退出或映像路径不匹配（疑似 PID 复用）
    std::wstring name;
    std::wstring fullPath;
    std::wstring rule;
    std::wstring message;
};

class LockBreaker {
public:
    // Level 1：POSIX 语义删除。不能绕过共享冲突（那是 CreateFile 阶段内核判定的）
    static bool PosixDelete(const std::wstring& path, DWORD* err = nullptr);

    // 清只读属性（Level 0 的前置）
    static bool ClearReadOnly(const std::wstring& path);

    // Level 2：关闭远程句柄。返回成功关闭的句柄数。
    // includeDescendants：目录目标的子树（改名前必须先松开子项，否则 MoveFile 必失败）
    static int CloseHandlesForPath(const std::wstring& path, int rounds = 3,
                                   std::vector<DWORD>* touchedPids = nullptr,
                                   DWORD* lastError = nullptr,
                                   bool includeDescendants = false,
                                   std::atomic<bool>* cancel = nullptr);

    static bool CloseRemoteHandle(DWORD pid, HANDLE hRemote);

    // 单进程终止前置核验（只读，不终止）：读取真实映像路径、校验 expectedImage 防 PID 复用、
    // 检查关键进程与黑名单裁决，供 worker 拼装权威 Confirm 弹窗。
    static KillCheckResult InspectProcessForKill(DWORD pid, const std::wstring& expectedImage);

    // 单进程受控终止：在同一 OpenProcess 句柄内二次核验映像、关键进程、黑名单后才终止，
    // 始终要求 confirmed == true。
    static bool KillProcessVerified(DWORD pid, const std::wstring& expectedImage,
                                    bool confirmed, std::wstring* message,
                                    bool* policyDenied = nullptr);

    // Level 4：终止进程（先过黑名单；svchost/explorer 由调用方二次确认）
    static bool KillProcess(DWORD pid, bool confirmed, std::wstring* message);

    static bool IsHardDenyProcessName(const std::wstring& name);
    static bool IsConfirmProcessName(const std::wstring& name);
    static bool IsCriticalProcessHandle(HANDLE hProc);

    // 进程列表（用于展示将被终止的对象，自动按 PID 去重）
    static std::vector<std::wstring> DescribeProcesses(const std::vector<DWORD>& pids);
    // 读取进程的短名称（例如 svchost.exe），失败返回空
    static std::wstring ProcessBaseName(DWORD pid);
};

}  // namespace ul
