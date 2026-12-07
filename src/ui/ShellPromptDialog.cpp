#include "ui/ShellPromptDialog.h"

#include <string>

#include "common/Lang.h"
#include "shell/ShellIntegration.h"
#include "ui/Theme.h"
#include "ui/UiRenderer.h"

namespace ul::ui {
namespace {

constexpr int   kPromptContentW = 400;
constexpr int   kPromptContentH = 132;
constexpr DWORD kPromptStyle    = WS_POPUP | WS_CAPTION | WS_SYSMENU;
constexpr DWORD kPromptExStyle  = WS_EX_DLGMODALFRAME;

UiApp*       g_app = nullptr;
HWND         g_promptWnd = nullptr;
HWND         g_promptOwner = nullptr;
HWND         g_promptAdd = nullptr;
HWND         g_promptLater = nullptr;
RECT         g_promptBodyRc{};
std::wstring g_promptText;

void LayoutPrompt(HWND hwnd) {
    if (!hwnd) return;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int pad = theme::Scale(18);
    const int btnH = theme::Scale(30);
    const int gap = theme::Scale(8);

    g_promptBodyRc = { pad, pad, rc.right - pad, rc.bottom - pad - btnH - theme::Scale(14) };

    HDC dc = GetDC(hwnd);
    const int addW = ButtonWidth(dc, g_promptAdd, nullptr);
    const int laterW = ButtonWidth(dc, g_promptLater, nullptr);
    ReleaseDC(hwnd, dc);

    const int y = rc.bottom - pad - btnH;
    MoveWindow(g_promptAdd, rc.right - pad - addW, y, addW, btnH, TRUE);
    MoveWindow(g_promptLater, rc.right - pad - addW - gap - laterW, y, laterW, btnH, TRUE);
}

void PaintPrompt(HWND hwnd, HDC dc) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    theme::FillSolid(dc, rc, theme::Color(theme::Token::WindowBg));
    theme::DrawTextLine(dc, g_promptText, g_promptBodyRc, theme::FontBody(),
                        theme::Color(theme::Token::TextPrimary),
                        DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
}

void ClosePrompt() {
    if (g_promptWnd) DestroyWindow(g_promptWnd);
}

LRESULT CALLBACK PromptProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_promptWnd = hwnd;
            const HINSTANCE inst = g_app ? g_app->inst : nullptr;
            g_promptLater = CreateWindowExW(
                0, L"BUTTON", T(Str::ShellPromptLater),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_PROMPT_LATER)), inst, nullptr);
            g_promptAdd = CreateWindowExW(
                0, L"BUTTON", T(Str::ShellPromptAdd),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_PROMPT_ADD)), inst, nullptr);
            if (g_promptLater && g_app) SubclassOwnerButton(g_promptLater, *g_app);
            if (g_promptAdd && g_app) SubclassOwnerButton(g_promptAdd, *g_app);

            g_promptText = Tf(Str::ShellPromptBody, T(Str::ShellMenuVerb));
            LayoutPrompt(hwnd);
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
            PaintPrompt(hwnd, dc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            if (!dis || dis->CtlType != ODT_BUTTON) return FALSE;
            theme::ButtonPaint p;
            p.rc       = dis->rcItem;
            p.primary  = dis->CtlID == ID_PROMPT_ADD;
            p.disabled = (dis->itemState & ODS_DISABLED) != 0;
            p.pressed  = (dis->itemState & ODS_SELECTED) != 0;
            p.focused  = (dis->itemState & ODS_FOCUS) != 0 && !p.disabled;
            wchar_t label[64]{};
            GetWindowTextW(dis->hwndItem, label, ARRAYSIZE(label));
            p.text = label;
            if (g_app) {
                auto hot = g_app->btnHot.find(dis->hwndItem);
                p.hot = hot != g_app->btnHot.end() && hot->second;
            }
            theme::PaintButton(dis->hDC, p);
            return TRUE;
        }

        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            if (id == ID_PROMPT_ADD || id == IDOK) {
                if (!shell::Install()) {
                    MessageBoxW(hwnd, T(Str::ShellInstallFailed), L"Unlocker",
                                MB_ICONWARNING | MB_OK);
                }
                shell::MarkPromptAnswered();
                ClosePrompt();
                return 0;
            }
            if (id == ID_PROMPT_LATER || id == IDCANCEL) {
                shell::MarkPromptAnswered();
                ClosePrompt();
                return 0;
            }
            return 0;
        }

        case WM_CLOSE:
            shell::MarkPromptAnswered();
            ClosePrompt();
            return 0;

        case WM_DESTROY:
            g_promptWnd = nullptr;
            g_promptAdd = nullptr;
            g_promptLater = nullptr;
            if (g_promptOwner && IsWindow(g_promptOwner)) {
                EnableWindow(g_promptOwner, TRUE);
                SetForegroundWindow(g_promptOwner);
            }
            g_promptOwner = nullptr;
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

void ShowShellMenuPrompt(UiApp& app, HWND parent) {
    if (g_promptWnd) return;
    g_app = &app;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = PromptProc;
        wc.hInstance     = app.inst;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"UnlockerPrompt";
        wc.hIcon         = static_cast<HICON>(LoadImageW(app.inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                         GetSystemMetrics(SM_CXICON),
                                                         GetSystemMetrics(SM_CYICON), 0));
        wc.hIconSm       = static_cast<HICON>(LoadImageW(app.inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                         GetSystemMetrics(SM_CXSMICON),
                                                         GetSystemMetrics(SM_CYSMICON), 0));
        RegisterClassExW(&wc);
        registered = true;
    }

    const int contentW = theme::Scale(kPromptContentW);
    const int contentH = theme::Scale(kPromptContentH);
    RECT frame{ 0, 0, contentW, contentH };
    AdjustWindowRectExForDpi(&frame, kPromptStyle, FALSE, kPromptExStyle,
                             static_cast<UINT>(theme::Dpi()));
    const int w = frame.right - frame.left;
    const int h = frame.bottom - frame.top;
    RECT pr{};
    GetWindowRect(parent, &pr);
    const int x = pr.left + ((pr.right - pr.left) - w) / 2;
    const int y = pr.top + ((pr.bottom - pr.top) - h) / 3;

    g_promptOwner = parent;
    HWND hwnd = CreateWindowExW(kPromptExStyle, L"UnlockerPrompt", T(Str::ShellPromptTitle),
                                kPromptStyle, x, y, w, h, parent, nullptr, app.inst, nullptr);
    if (!hwnd) {
        g_promptOwner = nullptr;
        return;
    }
    theme::ApplyWindowFrame(hwnd);
    EnableWindow(parent, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    if (g_promptAdd) SetFocus(g_promptAdd);
}

HWND ShellPromptHandle() { return g_promptWnd; }

}  // namespace ul::ui
