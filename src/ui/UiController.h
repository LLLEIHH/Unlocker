#pragma once
// UI 业务控制器：路径过滤与加入、浅扫/深扫、IPC 写操作调度、后台线程与 worker 生命周期。
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "ipc/Protocol.h"
#include "ui/UiState.h"

namespace ul::ui {

struct UiViewHooks {
    std::function<void()>                     refreshFiles;
    std::function<void()>                     refreshProcs;
    std::function<void()>                     updateButtons;
    std::function<std::vector<UiItem*>()>     selectedItems;
};

void ReapScanThreads(UiApp& app);
void StartLocalScan(UiApp& app, const std::vector<std::pair<uint64_t, std::wstring>>& targets,
                    uint64_t gen);
void StartDeepScan(UiApp& app, const std::vector<std::pair<uint64_t, std::wstring>>& targets,
                   uint64_t gen, bool allowSpawn = true);

void AddPaths(UiApp& app, const UiViewHooks& view, const std::vector<std::wstring>& raw);
void RescanAll(UiApp& app, const UiViewHooks& view);
void ApplyOpResult(UiApp& app, const UiViewHooks& view, const OpDone& done);
void StartOpForPaths(UiApp& app, const UiViewHooks& view, IpcOp op, const std::wstring& arg,
                     const std::vector<std::wstring>& paths);
void StartOp(UiApp& app, const UiViewHooks& view, IpcOp op, const std::wstring& arg);
void ShowDeniedTargetsDialog(HWND hwnd, IpcOp op, const std::vector<const UiItem*>& deniedItems);
void StartKillProcess(UiApp& app, const UiViewHooks& view, const UiOwner& owner,
                      const std::vector<std::wstring>& relatedPaths);

void ShutdownController(UiApp& app);

}  // namespace ul::ui
