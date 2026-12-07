#include "ui/SettingsDialog.h"

#include <shellapi.h>

#include <string>

#include "common/Lang.h"
#include "shell/ShellIntegration.h"
#include "ui/Theme.h"
#include "ui/UiRenderer.h"

namespace ul::ui {
namespace {

constexpr DWORD kSettingsStyle   = WS_POPUP | WS_CAPTION | WS_SYSMENU;
constexpr DWORD kSettingsExStyle = WS_EX_DLGMODALFRAME;

constexpr int kSettingsContentW = 400;
constexpr int kSettingsContentH = 346;

const Str kThemeItems[3] = { Str::ThemeSystem, Str::ThemeLight, Str::ThemeDark };

UiApp*            g_app = nullptr;
SettingsCallbacks g_callbacks;

HWND  g_settingsWnd = nullptr;
HWND  g_settingsOwner = nullptr;
HWND  g_settingsAppearance = nullptr;
HWND  g_settingsCombo = nullptr;
HWND  g_settingsLink = nullptr;
HWND  g_settingsShell = nullptr;
HICON g_settingsIcon = nullptr;
bool  g_settingsShellInstalled = false;
RECT  g_setAppLabelRc{};
RECT  g_setAppComboRc{};
RECT  g_setLabelRc{};
RECT  g_setComboRc{};
RECT  g_setHintRc{};
RECT  g_setShellRc{};
RECT  g_setShellHintRc{};
RECT  g_setHeadRc{};
RECT  g_setIconRc{};
RECT  g_setNameRc{};
RECT  g_setLicenseRc{};
RECT  g_setLinkRc{};
int   g_setDividerY = 0;

void LayoutSettings(HWND hwnd) {
    if (!hwnd) return;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int pad = theme::Scale(18);

    g_setAppLabelRc = { pad, theme::Scale(14), rc.right - pad, theme::Scale(36) };
    g_setAppComboRc = { pad, g_setAppLabelRc.bottom + theme::Scale(6), rc.right - pad, 0 };
    if (g_settingsAppearance) {
        MoveWindow(g_settingsAppearance, g_setAppComboRc.left, g_setAppComboRc.top,
                   g_setAppComboRc.right - g_setAppComboRc.left, theme::Scale(200), TRUE);
    }

    const int langTop = g_setAppComboRc.top + theme::Scale(34);
    g_setLabelRc = { pad, langTop, rc.right - pad, langTop + theme::Scale(22) };
    g_setComboRc = { pad, g_setLabelRc.bottom + theme::Scale(6), rc.right - pad, 0 };
    g_setHintRc  = { pad, g_setComboRc.top + theme::Scale(34), rc.right - pad,
                     g_setComboRc.top + theme::Scale(68) };

    if (g_settingsCombo) {
        MoveWindow(g_settingsCombo, g_setComboRc.left, g_setComboRc.top,
                   g_setComboRc.right - g_setComboRc.left, theme::Scale(200), TRUE);
    }

    const int shellTop = g_setHintRc.bottom + theme::Scale(10);
    g_setShellRc = { pad, shellTop, rc.right - pad, shellTop + theme::Scale(24) };
    const int shellTextX = pad + theme::ControlPadX() + theme::Scale(16) + theme::Scale(8);
    g_setShellHintRc = { shellTextX, g_setShellRc.bottom + theme::Scale(2), rc.right - pad,
                         g_setShellRc.bottom + theme::Scale(18) };
    if (g_settingsShell) {
        MoveWindow(g_settingsShell, g_setShellRc.left, g_setShellRc.top,
                   g_setShellRc.right - g_setShellRc.left,
                   g_setShellRc.bottom - g_setShellRc.top, TRUE);
    }

    g_setDividerY = g_setShellHintRc.bottom + theme::Scale(10);
    const int headTop = g_setDividerY + theme::Scale(12);
    g_setHeadRc = { pad, headTop, rc.right - pad, headTop + theme::Scale(16) };

    const int iconSize = theme::Scale(30);
    const int blockTop = headTop + theme::Scale(24);
    g_setIconRc = { pad, blockTop, pad + iconSize, blockTop + iconSize };

    const int textLeft = g_setIconRc.right + theme::Scale(12);
    g_setNameRc    = { textLeft, blockTop - theme::Scale(2), rc.right - pad,
                       blockTop + theme::Scale(20) };
    g_setLicenseRc = { textLeft, blockTop + theme::Scale(20), rc.right - pad,
                       blockTop + theme::Scale(38) };
    g_setLinkRc    = { textLeft, blockTop + theme::Scale(40), rc.right - pad,
                       blockTop + theme::Scale(62) };

    if (g_settingsLink) {
        MoveWindow(g_settingsLink, g_setLinkRc.left, g_setLinkRc.top,
                   g_setLinkRc.right - g_setLinkRc.left,
                   g_setLinkRc.bottom - g_setLinkRc.top, TRUE);
    }
}

void PaintSettings(HWND hwnd, HDC dc) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    theme::FillSolid(dc, rc, theme::Color(theme::Token::WindowBg));

    RECT al = g_setAppLabelRc;
    theme::DrawTextLine(dc, T(Str::SettingsAppearance), al, theme::FontCaption(),
                        theme::Color(theme::Token::TextSecondary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    RECT lr = g_setLabelRc;
    theme::DrawTextLine(dc, T(Str::SettingsLanguage), lr, theme::FontCaption(),
                        theme::Color(theme::Token::TextSecondary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    RECT hr = g_setHintRc;
    theme::DrawTextLine(dc, T(Str::SettingsHint), hr, theme::FontCaption(),
                        theme::Color(theme::Token::TextTertiary),
                        DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);

    theme::DrawTextLine(dc, T(Str::SettingsShellMenuHint), g_setShellHintRc, theme::FontCaption(),
                        theme::Color(theme::Token::TextTertiary),
                        DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    const int pad = theme::Scale(18);
    RECT line{ pad, g_setDividerY, rc.right - pad, g_setDividerY + theme::Scale(1) };
    theme::FillSolid(dc, line, theme::Color(theme::Token::Divider));

    theme::DrawTextLine(dc, T(Str::SettingsAbout), g_setHeadRc, theme::FontCaption(),
                        theme::Color(theme::Token::TextSecondary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    if (g_settingsIcon) {
        DrawIconEx(dc, g_setIconRc.left, g_setIconRc.top, g_settingsIcon,
                   g_setIconRc.right - g_setIconRc.left, g_setIconRc.bottom - g_setIconRc.top,
                   0, nullptr, DI_NORMAL);
    }

    theme::DrawTextLine(dc, kAppName, g_setNameRc, theme::FontStrong(),
                        theme::Color(theme::Token::TextPrimary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    const int nameW = theme::MeasureText(dc, kAppName, theme::FontStrong());
    RECT vr{ g_setNameRc.left + nameW + theme::Scale(8), g_setNameRc.top,
             g_setNameRc.right, g_setNameRc.bottom };
    theme::DrawTextLine(dc, std::wstring(L"v") + kAppVersion, vr, theme::FontCaption(),
                        theme::Color(theme::Token::TextTertiary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    theme::DrawTextLine(dc, T(Str::SettingsLicense), g_setLicenseRc, theme::FontCaption(),
                        theme::Color(theme::Token::TextSecondary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

void ApplySettingsLanguage() {
    const LRESULT selIdx = SendMessageW(g_settingsCombo, CB_GETCURSEL, 0, 0);
    if (selIdx < 0 || selIdx >= static_cast<LRESULT>(Lang::Count)) return;
    SetLang(static_cast<Lang>(selIdx));
    SaveLangPreference(GetLang());
    if (g_callbacks.onLangChanged) g_callbacks.onLangChanged();
    if (g_settingsWnd) {
        SetWindowTextW(g_settingsWnd, T(Str::SettingsTitle));
        if (g_settingsShell) SetWindowTextW(g_settingsShell, T(Str::SettingsShellMenu));
        if (g_settingsAppearance) {
            const int sel = static_cast<int>(theme::GetMode());
            SendMessageW(g_settingsAppearance, CB_RESETCONTENT, 0, 0);
            for (const Str id : kThemeItems) {
                SendMessageW(g_settingsAppearance, CB_ADDSTRING, 0,
                             reinterpret_cast<LPARAM>(T(id)));
            }
            SendMessageW(g_settingsAppearance, CB_SETCURSEL, static_cast<WPARAM>(sel), 0);
        }
        if (shell::IsInstalled()) shell::Install();
        g_settingsShellInstalled = shell::IsInstalled();
        LayoutSettings(g_settingsWnd);
        InvalidateRect(g_settingsWnd, nullptr, TRUE);
    }
}

LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_settingsWnd = hwnd;
            const HINSTANCE inst = g_app ? g_app->inst : nullptr;

            g_settingsAppearance = CreateWindowExW(
                0, L"COMBOBOX", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 10, 10,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_SET_APPEAR)), inst, nullptr);
            for (const Str id : kThemeItems) {
                SendMessageW(g_settingsAppearance, CB_ADDSTRING, 0,
                             reinterpret_cast<LPARAM>(T(id)));
            }
            SendMessageW(g_settingsAppearance, CB_SETCURSEL,
                         static_cast<WPARAM>(theme::GetMode()), 0);
            SendMessageW(g_settingsAppearance, WM_SETFONT,
                         reinterpret_cast<WPARAM>(theme::FontBody()), TRUE);
            theme::SetThemeClass(g_settingsAppearance, theme::IsDark() ? L"DarkMode_CFD" : nullptr);

            g_settingsCombo = CreateWindowExW(
                0, L"COMBOBOX", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 10, 10,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_SET_LANG)), inst, nullptr);
            for (int i = 0; i < static_cast<int>(Lang::Count); ++i) {
                SendMessageW(g_settingsCombo, CB_ADDSTRING, 0,
                             reinterpret_cast<LPARAM>(LangNativeName(static_cast<Lang>(i))));
            }
            SendMessageW(g_settingsCombo, CB_SETCURSEL, static_cast<WPARAM>(GetLang()), 0);
            SendMessageW(g_settingsCombo, WM_SETFONT,
                         reinterpret_cast<WPARAM>(theme::FontBody()), TRUE);
            theme::SetThemeClass(g_settingsCombo, theme::IsDark() ? L"DarkMode_CFD" : nullptr);

            g_settingsLink = CreateWindowExW(
                0, L"BUTTON", kRepoUrl,
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_SET_LINK)), inst, nullptr);
            if (g_settingsLink && g_app) SubclassOwnerButton(g_settingsLink, *g_app);

            g_settingsShellInstalled = shell::IsInstalled();
            g_settingsShell = CreateWindowExW(
                0, L"BUTTON", T(Str::SettingsShellMenu),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_SET_SHELL)), inst, nullptr);
            if (g_settingsShell && g_app) SubclassOwnerButton(g_settingsShell, *g_app);

            g_settingsIcon = static_cast<HICON>(LoadImageW(
                inst, MAKEINTRESOURCEW(101), IMAGE_ICON, theme::Scale(30), theme::Scale(30),
                LR_DEFAULTCOLOR));

            LayoutSettings(hwnd);
            return 0;
        }

        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            theme::FillSolid(reinterpret_cast<HDC>(wParam), rc, theme::Color(theme::Token::WindowBg));
            return 1;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            PaintSettings(hwnd, dc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            if (dis && dis->CtlID == ID_SET_SHELL) {
                theme::ButtonPaint p;
                p.rc       = dis->rcItem;
                p.checkbox = true;
                p.flat     = true;
                p.checked  = g_settingsShellInstalled;
                p.disabled = (dis->itemState & ODS_DISABLED) != 0;
                p.focused  = (dis->itemState & ODS_FOCUS) != 0 && !p.disabled;
                wchar_t label[128]{};
                GetWindowTextW(dis->hwndItem, label, ARRAYSIZE(label));
                p.text = label;
                if (g_app) {
                    auto hot = g_app->btnHot.find(dis->hwndItem);
                    p.hot = hot != g_app->btnHot.end() && hot->second;
                }
                theme::PaintButton(dis->hDC, p);
                return TRUE;
            }
            if (dis && dis->CtlID == ID_SET_LINK) {
                theme::ButtonPaint p;
                p.rc       = dis->rcItem;
                p.link     = true;
                p.text     = kRepoUrl;
                p.disabled = (dis->itemState & ODS_DISABLED) != 0;
                p.pressed  = (dis->itemState & ODS_SELECTED) != 0;
                p.focused  = (dis->itemState & ODS_FOCUS) != 0 && !p.disabled;
                if (g_app) {
                    auto hot = g_app->btnHot.find(dis->hwndItem);
                    p.hot = hot != g_app->btnHot.end() && hot->second;
                }
                theme::PaintButton(dis->hDC, p);
                return TRUE;
            }
            return FALSE;
        }

        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            if (id == ID_SET_LANG && HIWORD(wParam) == CBN_SELCHANGE) {
                ApplySettingsLanguage();
                return 0;
            }
            if (id == ID_SET_LINK) {
                ShellExecuteW(hwnd, L"open", kRepoUrl, nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
            if (id == ID_SET_APPEAR && HIWORD(wParam) == CBN_SELCHANGE) {
                const int sel = static_cast<int>(SendMessageW(g_settingsAppearance, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel < 3) {
                    theme::SetMode(static_cast<theme::Mode>(sel));
                    if (g_callbacks.onThemeChanged) g_callbacks.onThemeChanged();
                }
                return 0;
            }
            if (id == ID_SET_SHELL) {
                const bool installed = shell::IsInstalled();
                const bool ok = installed ? shell::Uninstall() : shell::Install();
                if (!ok) {
                    MessageBoxW(hwnd, T(Str::ShellInstallFailed), L"Unlocker",
                                MB_ICONWARNING | MB_OK);
                }
                g_settingsShellInstalled = shell::IsInstalled();
                shell::MarkPromptAnswered();
                if (g_settingsShell) InvalidateRect(g_settingsShell, nullptr, TRUE);
                return 0;
            }
            if (id == IDCANCEL) {
                DestroyWindow(hwnd);
                return 0;
            }
            return 0;
        }

        case WM_DESTROY:
            g_settingsWnd = nullptr;
            g_settingsAppearance = nullptr;
            g_settingsCombo = nullptr;
            g_settingsLink = nullptr;
            g_settingsShell = nullptr;
            if (g_settingsIcon) {
                DestroyIcon(g_settingsIcon);
                g_settingsIcon = nullptr;
            }
            if (g_settingsOwner && IsWindow(g_settingsOwner)) {
                EnableWindow(g_settingsOwner, TRUE);
                SetForegroundWindow(g_settingsOwner);
            }
            g_settingsOwner = nullptr;
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

void OpenSettingsDialog(UiApp& app, HWND parent, SettingsCallbacks callbacks) {
    if (g_settingsWnd) {
        SetForegroundWindow(g_settingsWnd);
        return;
    }
    g_app = &app;
    g_callbacks = std::move(callbacks);

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = SettingsProc;
        wc.hInstance     = app.inst;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"UnlockerSettings";
        wc.hIcon         = static_cast<HICON>(LoadImageW(app.inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                         GetSystemMetrics(SM_CXICON),
                                                         GetSystemMetrics(SM_CYICON), 0));
        wc.hIconSm       = static_cast<HICON>(LoadImageW(app.inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                         GetSystemMetrics(SM_CXSMICON),
                                                         GetSystemMetrics(SM_CYSMICON), 0));
        RegisterClassExW(&wc);
        registered = true;
    }

    const int contentW = theme::Scale(kSettingsContentW);
    const int contentH = theme::Scale(kSettingsContentH);
    RECT frame{ 0, 0, contentW, contentH };
    AdjustWindowRectExForDpi(&frame, kSettingsStyle, FALSE, kSettingsExStyle,
                             static_cast<UINT>(theme::Dpi()));
    const int w = frame.right - frame.left;
    const int h = frame.bottom - frame.top;
    RECT pr{};
    GetWindowRect(parent, &pr);
    const int x = pr.left + ((pr.right - pr.left) - w) / 2;
    const int y = pr.top + ((pr.bottom - pr.top) - h) / 3;

    g_settingsOwner = parent;
    HWND hwnd = CreateWindowExW(kSettingsExStyle, L"UnlockerSettings", T(Str::SettingsTitle),
                                kSettingsStyle, x, y, w, h, parent, nullptr, app.inst, nullptr);
    if (!hwnd) {
        g_settingsOwner = nullptr;
        return;
    }
    theme::ApplyWindowFrame(hwnd);
    EnableWindow(parent, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    SetFocus(hwnd);
}

HWND SettingsDialogHandle() { return g_settingsWnd; }

void RefreshSettingsDialogTheme() {
    if (!g_settingsWnd) return;
    theme::ApplyWindowFrame(g_settingsWnd);
    const wchar_t* cls = theme::IsDark() ? L"DarkMode_CFD" : nullptr;
    theme::SetThemeClass(g_settingsCombo, cls);
    theme::SetThemeClass(g_settingsAppearance, cls);
    for (HWND combo : { g_settingsAppearance, g_settingsCombo }) {
        if (combo) {
            SendMessageW(combo, WM_SETFONT, reinterpret_cast<WPARAM>(theme::FontBody()), TRUE);
        }
    }
    LayoutSettings(g_settingsWnd);
    RedrawWindow(g_settingsWnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

}  // namespace ul::ui
