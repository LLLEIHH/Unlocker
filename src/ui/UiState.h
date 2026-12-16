#pragma once
// UI 层共享数据结构、控件 ID 与消息常量（无业务逻辑实现）。
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/ErrorMap.h"
#include "core/PolicyGuard.h"
#include "ipc/PipeClient.h"

namespace ul::ui {

// ---------------------------------------------------------------- 控件 ID
constexpr int ID_ADD_FILE   = 1001;
constexpr int ID_ADD_DIR    = 1002;
constexpr int ID_DEEP_SCAN  = 1003;
constexpr int ID_FORCE      = 1004;
constexpr int ID_UNLOCK     = 1010;
constexpr int ID_DELETE     = 1011;
constexpr int ID_RENAME     = 1012;
constexpr int ID_MOVE       = 1013;
constexpr int ID_COPY       = 1014;
constexpr int ID_RESCAN     = 1015;
constexpr int ID_SETTINGS   = 1016;
constexpr int ID_MINIMIZE   = 1020;
constexpr int ID_MAXIMIZE   = 1021;
constexpr int ID_CLOSE      = 1022;

// 进程列表上下文菜单 ID
constexpr int ID_PROC_LOCATE    = 1101;
constexpr int ID_PROC_COPY_PATH = 1102;
constexpr int ID_PROC_COPY_PID  = 1103;
constexpr int ID_PROC_KILL      = 1104;

// 文件列表上下文菜单 ID
constexpr int ID_FILE_LOCATE    = 1201;
constexpr int ID_FILE_COPY_PATH = 1202;
constexpr int ID_FILE_REMOVE    = 1203;
constexpr int ID_FILE_CLEAR     = 1204;

// 设置窗口内部控件
constexpr int ID_SET_LANG   = 2101;
constexpr int ID_SET_LINK   = 2102;
constexpr int ID_SET_SHELL  = 2103;
constexpr int ID_SET_APPEAR = 2104;

// 首次启动的右键菜单询问框
constexpr int ID_PROMPT_ADD   = 2201;
constexpr int ID_PROMPT_LATER = 2202;

// 版本号来自 CMake 的 UNLOCKER_VERSION_STR（target_compile_definitions），
// 只在命令行里单独编某个 .cpp 时才回落到占位串
#ifndef UNLOCKER_VERSION_STR
#define UNLOCKER_VERSION_STR L"0.0.0"
#endif
constexpr const wchar_t* kAppVersion = UNLOCKER_VERSION_STR;
constexpr const wchar_t* kAppName    = L"Unlocker";
constexpr const wchar_t* kRepoUrl    = L"https://github.com/LLLEIHH/Unlocker";

// ---------------------------------------------------------------- 自定义消息
constexpr UINT WM_APP_SCAN_ITEM = WM_APP + 1;
constexpr UINT WM_APP_SCAN_DONE = WM_APP + 2;
constexpr UINT WM_APP_OP_DONE   = WM_APP + 3;
constexpr UINT WM_APP_STATUS    = WM_APP + 4;

constexpr UINT_PTR kTimerShellBatch = 1;

// Fluent Icons / Segoe MDL2 Assets 码位（两套字体在这些码位上兼容）
constexpr const wchar_t* kGlyphAddFile  = L"\xE8E5";   // Add
constexpr const wchar_t* kGlyphAddDir   = L"\xE8B7";   // Folder
constexpr const wchar_t* kGlyphAdmin    = L"\xE7EF";   // Admin（盾牌）
constexpr const wchar_t* kGlyphUnlock   = L"\xE785";   // Unlock
constexpr const wchar_t* kGlyphDelete   = L"\xE74D";   // Delete
constexpr const wchar_t* kGlyphRename   = L"\xE70F";   // Edit
constexpr const wchar_t* kGlyphMove     = L"\xE8DE";   // MoveToFolder
constexpr const wchar_t* kGlyphCopy     = L"\xE8C8";   // Copy
constexpr const wchar_t* kGlyphRefresh  = L"\xE72C";   // Refresh
constexpr const wchar_t* kGlyphMin      = L"\xE921";   // ChromeMinimize
constexpr const wchar_t* kGlyphMax      = L"\xE922";   // ChromeMaximize
constexpr const wchar_t* kGlyphRestore  = L"\xE923";   // ChromeRestore
constexpr const wchar_t* kGlyphClose    = L"\xE8BB";   // ChromeClose
constexpr const wchar_t* kGlyphSettings = L"\xE713";   // Settings（齿轮）

constexpr int kFileColumns = 4;
constexpr int kProcColumns = 5;

// ---------------------------------------------------------------- 视图模型与消息载荷
struct UiOwner {
    DWORD        pid = 0;
    std::wstring name, desc, fullPath;
    std::wstring via;          // 命中的子项路径（目录目标的子树占用）
    int          handles = 1;
    bool         prot = false;
    bool         image = false;
};

struct UiItem {
    uint64_t              id = 0;
    uint64_t              scanGen = 0;
    std::wstring          path;
    std::wstring          canonical;
    OccupancyState        state = OccupancyState::Free;
    DWORD                 error = 0;
    unsigned long long    size = 0;
    bool                  dir = false;
    bool                  scanned = false;
    bool                  scanning = false;
    bool                  needElevation = false;
    int                   handles = 0;
    std::vector<UiOwner>  owners;
    std::vector<DWORD>    skipped;
    Verdict               verdict = Verdict::Allow;
    std::wstring          rule;
    std::wstring          reason;
};

struct ScanMsg {
    uint64_t id = 0;
    uint64_t gen = 0;
    UiItem   item;
    bool     remove = false;
    bool     updatePolicy = false;
};

struct StatusMsg {
    std::wstring text;
};

struct OpDone {
    bool         ok = false;
    int          exitCode = 0;
    std::wstring summary;
    std::wstring detail;
};

struct UiApp {
    HINSTANCE         inst = nullptr;
    std::atomic<HWND> hwnd{nullptr};
    HWND      listFiles = nullptr;
    HWND      listProcs = nullptr;
    HWND      hdrFiles = nullptr;
    HWND      hdrProcs = nullptr;
    HWND      hint = nullptr;
    HWND      hintIcon = nullptr;
    HWND      btnAddFile = nullptr;
    HWND      btnAddDir = nullptr;
    HWND      btnDeep = nullptr;
    HWND      chkForce = nullptr;
    HWND      btnUnlock = nullptr;
    HWND      btnDelete = nullptr;
    HWND      btnRename = nullptr;
    HWND      btnMove = nullptr;
    HWND      btnCopy = nullptr;
    HWND      btnRescan = nullptr;
    HWND      btnSettings = nullptr;
    HWND      btnMin = nullptr;
    HWND      btnMax = nullptr;
    HWND      btnClose = nullptr;

    // 自绘需要的几何（Layout 里算好，WM_PAINT / 命中测试共用）
    RECT titleRc{};
    RECT bannerRc{};
    RECT fileCardRc{};
    RECT procCardRc{};
    RECT statusRc{};

    bool         bannerVisible = false;
    std::wstring bannerText;
    bool         statusAccent = false;
    int          titleCenterY = 0;

    std::vector<UiItem>  items;
    std::vector<std::wstring> pendingShellPaths;   // Explorer 多选防抖缓冲队列
    std::vector<UiOwner> displayedProcs; // 进程列表当前各行对应的结构化数据（末尾未知汇总行除外）
    std::vector<int>     procKind;       // 进程列表每行的语义（0 占用 / 1 受保护 / 2 映射 / 3 子项 / 4 未知）
    uint64_t             nextId = 1;
    uint64_t             nextScanGen = 1;
    bool                 elevated = false;
    bool                 failClosed = false;
    bool                 busy = false;
    bool                 forceOn = false;
    std::wstring         statusText;

    std::unordered_map<HWND, bool> btnHot;

    struct ScanTask {
        std::thread                        th;
        std::shared_ptr<std::atomic<bool>> done;
    };

    PipeClient            worker;
    std::mutex            workerMutex;
    std::thread           opThread;
    std::vector<ScanTask> scanThreads;
    std::atomic<bool>     shuttingDown{false};
};

// ---------------------------------------------------------------- 共享内联小工具
inline std::wstring RelativeToCanonical(const std::wstring& full, const std::wstring& base) {
    if (!full.empty() && !base.empty() && full.size() > base.size() + 1 &&
        _wcsnicmp(full.c_str(), base.c_str(), base.size()) == 0 && full[base.size()] == L'\\') {
        return full.substr(base.size() + 1);
    }
    return full;
}

inline int FindItemIndex(const UiApp& app, uint64_t id) {
    for (size_t i = 0; i < app.items.size(); ++i) {
        if (app.items[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

template <typename T>
inline void PostOwned(UiApp& app, UINT msg, WPARAM wp, T* ptr) {
    if (!ptr) return;
    HWND target = app.hwnd.load(std::memory_order_acquire);
    if (app.shuttingDown.load(std::memory_order_acquire) || !target) {
        delete ptr;
        return;
    }
    if (!PostMessageW(target, msg, wp, reinterpret_cast<LPARAM>(ptr))) {
        delete ptr;
    }
}

inline void SetStatus(UiApp& app, const std::wstring& text) {
    app.statusText = text;
    app.statusAccent = app.busy || text.find(L"运行中") != std::wstring::npos ||
                       text.find(L"執行中") != std::wstring::npos ||
                       text.find(L"running") != std::wstring::npos;
    if (HWND target = app.hwnd.load(std::memory_order_acquire); target && !IsRectEmpty(&app.statusRc)) {
        InvalidateRect(target, &app.statusRc, FALSE);
    }
}

inline void PostStatus(UiApp& app, const std::wstring& text) {
    PostOwned(app, WM_APP_STATUS, 0, new StatusMsg{ text });
}

}  // namespace ul::ui
