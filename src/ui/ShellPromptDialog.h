#pragma once
// 首次启动的资源管理器右键菜单询问弹窗。
#include <windows.h>

#include "ui/UiState.h"

namespace ul::ui {

void ShowShellMenuPrompt(UiApp& app, HWND parent);
HWND ShellPromptHandle();

}  // namespace ul::ui
