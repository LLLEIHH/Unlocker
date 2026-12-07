#pragma once
// 主窗口布局、自绘渲染与按钮/表头子类化（纯视图层，无 IPC / FileOps 依赖）。
#include <windows.h>

#include "ui/UiState.h"

namespace ul::ui {

int ButtonWidth(HDC dc, HWND h, const wchar_t* glyph);
int CheckWidth(HDC dc, HWND h);
int IconButtonWidth(HDC dc, const wchar_t* glyph);

void SetCardRegion(HWND h, int w, int hgt, int radius);
void FitListWidth(HWND list, int flexCol, const int* baseWidth, int count);

void LayoutMainWindow(UiApp& app, HWND hwnd);

void PaintTitleBar(const UiApp& app, HDC dc);
void PaintBanner(const UiApp& app, HDC dc);
void PaintCards(const UiApp& app, HDC dc);
void PaintStatus(const UiApp& app, HDC dc);

void DrawFileRow(const UiApp& app, const DRAWITEMSTRUCT* dis);
void DrawProcRow(const UiApp& app, const DRAWITEMSTRUCT* dis);
void FillListTail(HWND list, HDC dc);
void DrawHeaderAll(HWND header, HDC dc);

void SubclassOwnerButton(HWND h, UiApp& app);
void DrawOwnerButton(const UiApp& app, const DRAWITEMSTRUCT* dis);
void ApplyThemeToControls(UiApp& app);

}  // namespace ul::ui
