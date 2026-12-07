#pragma once
// 独立设置窗口（外观 / 语言 / 右键菜单开关 / 关于区）。
#include <windows.h>

#include <functional>

#include "ui/UiState.h"

namespace ul::ui {

struct SettingsCallbacks {
    std::function<void()> onThemeChanged;
    std::function<void()> onLangChanged;
};

void OpenSettingsDialog(UiApp& app, HWND parent, SettingsCallbacks callbacks);
HWND SettingsDialogHandle();
void RefreshSettingsDialogTheme();

}  // namespace ul::ui
