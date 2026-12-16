#include "ui/FilePicker.h"

#include <commctrl.h>
#include <shobjidl.h>
#include <shlwapi.h>

#include <algorithm>
#include <unordered_map>

#include "common/Lang.h"
#include "common/StringUtil.h"
#include "core/PathResolver.h"
#include "ui/Theme.h"

namespace ul {
namespace {

constexpr wchar_t kLastDirKey[] = L"Software\\Unlocker";
constexpr wchar_t kLastDirValue[] = L"LastDir";

void SaveLastDir(const std::wstring& path) {
    if (path.empty()) return;
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kLastDirKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) ==
        ERROR_SUCCESS) {
        RegSetValueExW(k, kLastDirValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(path.c_str()),
                       static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
}

std::wstring LoadLastDir() {
    wchar_t buf[MAX_PATH * 4]{};
    DWORD bytes = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kLastDirKey, kLastDirValue, RRF_RT_REG_SZ, nullptr,
                     buf, &bytes) == ERROR_SUCCESS && buf[0] != L'\0') {
        return buf;
    }
    return {};
}

void RememberFromPath(const std::wstring& path) {
    if (path.empty()) return;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        SaveLastDir(path);
    } else {
        const size_t pos = path.find_last_of(L'\\');
        if (pos != std::wstring::npos) SaveLastDir(path.substr(0, pos));
    }
}

IShellItem* ItemFromPath(const std::wstring& path) {
    IShellItem* item = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) return nullptr;
    return item;
}

void SetStartFolder(IFileOpenDialog* dlg) {
    const std::wstring last = LoadLastDir();
    if (last.empty()) return;
    if (IShellItem* item = ItemFromPath(last)) {
        dlg->SetFolder(item);
        item->Release();
    }
}

std::vector<std::wstring> CollectResults(IFileOpenDialog* dlg) {
    std::vector<std::wstring> out;
    IShellItemArray* items = nullptr;
    if (FAILED(dlg->GetResults(&items)) || !items) return out;

    DWORD n = 0;
    items->GetCount(&n);
    for (DWORD i = 0; i < n; ++i) {
        IShellItem* it = nullptr;
        PWSTR p = nullptr;
        // 虚拟位置（此电脑、库）上 SIGDN_FILESYSPATH 会失败，跳过而不是当错误弹窗
        if (SUCCEEDED(items->GetItemAt(i, &it)) && it &&
            SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
            out.emplace_back(p);
            CoTaskMemFree(p);
        }
        if (it) it->Release();
    }
    items->Release();
    // FOS_ALLOWMULTISELECT 下 GetResult() 在多选时必定失败，直接从 GetResults() 的首项记目录
    if (!out.empty()) RememberFromPath(out.front());
    return out;
}

}  // namespace

std::vector<std::wstring> PickFiles(HWND owner) {
    std::vector<std::wstring> out;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg))) || !dlg) {
        return out;
    }

    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);

    COMDLG_FILTERSPEC filters[] = {
        { T(Str::FilterAllFiles), L"*.*" },
        { T(Str::FilterDrivers), L"*.sys;*.dll" },
    };
    dlg->SetFileTypes(ARRAYSIZE(filters), filters);
    dlg->SetTitle(T(Str::PickFileTitle));
    SetStartFolder(dlg);

    if (SUCCEEDED(dlg->Show(owner))) out = CollectResults(dlg);
    dlg->Release();
    return out;
}

std::vector<std::wstring> PickFolders(HWND owner) {
    std::vector<std::wstring> out;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg))) || !dlg) {
        return out;
    }

    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(T(Str::PickFolderTitle));
    SetStartFolder(dlg);

    if (SUCCEEDED(dlg->Show(owner))) out = CollectResults(dlg);
    dlg->Release();
    return out;
}

namespace {

constexpr int   kRenameContentW = 420;
constexpr int   kRenameContentH = 152;
constexpr DWORD kRenameStyle    = WS_POPUP | WS_CAPTION | WS_SYSMENU;
constexpr DWORD kRenameExStyle  = WS_EX_DLGMODALFRAME;
constexpr int   kRenameEditId   = 3101;

bool IsReservedDeviceFileName(const std::wstring& name) {
    const size_t dot = name.find(L'.');
    const std::wstring stem = ToUpper(dot == std::wstring::npos ? name : name.substr(0, dot));
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL") return true;
    if (stem.size() == 4 &&
        (stem.compare(0, 3, L"COM") == 0 || stem.compare(0, 3, L"LPT") == 0) &&
        stem[3] >= L'1' && stem[3] <= L'9') {
        return true;
    }
    return false;
}

bool IsValidNewFileName(const std::wstring& name, std::wstring* errOut) {
    if (name.empty() || name == L"." || name == L"..") {
        if (errOut) *errOut = T(Str::ErrRenameEmpty);
        return false;
    }
    if (name.back() == L' ' || name.back() == L'.') {
        if (errOut) *errOut = T(Str::ErrRenameTrailing);
        return false;
    }
    for (wchar_t c : name) {
        if (c < 0x20 || c == L'\\' || c == L'/' || c == L':' || c == L'*' ||
            c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            if (errOut) *errOut = T(Str::ErrRenameIllegalChar);
            return false;
        }
    }
    if (IsReservedDeviceFileName(name)) {
        if (errOut) *errOut = T(Str::ErrRenameReserved);
        return false;
    }
    return true;
}

struct RenameDlgState {
    HWND         owner = nullptr;
    HWND         hwnd = nullptr;
    HWND         edit = nullptr;
    HWND         btnOk = nullptr;
    HWND         btnCancel = nullptr;
    RECT         labelRc{};
    RECT         editBoxRc{};
    RECT         errRc{};
    std::wstring currentName;
    std::wstring resultName;
    std::wstring errorText;
    bool         isDir = false;
    bool         accepted = false;
    bool         closed = false;
    std::unordered_map<HWND, bool> hot;
};

LRESULT CALLBACK RenameBtnSubclass(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                   UINT_PTR idSubclass, DWORD_PTR refData) {
    auto* st = reinterpret_cast<RenameDlgState*>(refData);
    switch (msg) {
        case WM_KEYDOWN:
            if (wParam == VK_RETURN) {
                SendMessageW(hwnd, BM_CLICK, 0, 0);
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                PostMessageW(GetParent(hwnd), WM_COMMAND, MAKEWPARAM(IDCANCEL, 0), 0);
                return 0;
            }
            break;
        case WM_MOUSEMOVE:
            if (st && !st->hot[hwnd]) {
                st->hot[hwnd] = true;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        case WM_MOUSELEAVE:
            if (st && st->hot[hwnd]) {
                st->hot[hwnd] = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        case WM_ERASEBKGND:
            return 1;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case WM_NCDESTROY:
            if (st) st->hot.erase(hwnd);
            RemoveWindowSubclass(hwnd, RenameBtnSubclass, idSubclass);
            break;
        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK RenameEditSubclass(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                    UINT_PTR idSubclass, DWORD_PTR) {
    if (msg == WM_KEYDOWN) {
        if (wParam == VK_RETURN) {
            SendMessageW(GetParent(hwnd), WM_COMMAND, MAKEWPARAM(IDOK, 0), 0);
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            SendMessageW(GetParent(hwnd), WM_COMMAND, MAKEWPARAM(IDCANCEL, 0), 0);
            return 0;
        }
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, RenameEditSubclass, idSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void LayoutRenameDlg(RenameDlgState& st) {
    if (!st.hwnd) return;
    RECT rc{};
    GetClientRect(st.hwnd, &rc);
    const int pad = theme::Scale(18);
    const int btnH = theme::Scale(30);
    const int gap = theme::Scale(8);
    const int editH = theme::Scale(30);

    st.labelRc = { pad, theme::Scale(14), rc.right - pad, theme::Scale(34) };
    st.editBoxRc = { pad, st.labelRc.bottom + theme::Scale(6), rc.right - pad,
                     st.labelRc.bottom + theme::Scale(6) + editH };
    st.errRc = { pad, st.editBoxRc.bottom + theme::Scale(6), rc.right - pad,
                 st.editBoxRc.bottom + theme::Scale(26) };

    const int insetX = theme::Scale(8);
    const int innerH = theme::Scale(18);
    const int editY = st.editBoxRc.top + (editH - innerH) / 2;
    MoveWindow(st.edit, st.editBoxRc.left + insetX, editY,
               (st.editBoxRc.right - st.editBoxRc.left) - insetX * 2, innerH, TRUE);

    HDC dc = GetDC(st.hwnd);
    auto calcBtnW = [&](HWND b) {
        wchar_t buf[64]{};
        if (b) GetWindowTextW(b, buf, ARRAYSIZE(buf));
        return std::max(theme::MeasureText(dc, buf, theme::FontBody()) + theme::ControlPadX() * 2,
                        theme::Scale(76));
    };
    const int okW = calcBtnW(st.btnOk);
    const int cancelW = calcBtnW(st.btnCancel);
    ReleaseDC(st.hwnd, dc);

    const int btnY = rc.bottom - pad - btnH;
    MoveWindow(st.btnCancel, rc.right - pad - cancelW, btnY, cancelW, btnH, TRUE);
    MoveWindow(st.btnOk, rc.right - pad - cancelW - gap - okW, btnY, okW, btnH, TRUE);
}

LRESULT CALLBACK RenameDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<RenameDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<RenameDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            if (st) st->hwnd = hwnd;
            return TRUE;
        }
        case WM_CREATE: {
            if (!st) return -1;
            const HINSTANCE inst = GetModuleHandleW(nullptr);
            st->edit = CreateWindowExW(0, L"EDIT", st->currentName.c_str(),
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                       0, 0, 10, 10, hwnd,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(kRenameEditId)),
                                       inst, nullptr);
            st->btnOk = CreateWindowExW(0, L"BUTTON", T(Str::BtnOk),
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                        0, 0, 10, 10, hwnd,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)),
                                        inst, nullptr);
            st->btnCancel = CreateWindowExW(0, L"BUTTON", T(Str::BtnCancel),
                                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                            0, 0, 10, 10, hwnd,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)),
                                            inst, nullptr);
            if (st->edit) {
                SendMessageW(st->edit, WM_SETFONT, reinterpret_cast<WPARAM>(theme::FontBody()), TRUE);
                SetWindowSubclass(st->edit, RenameEditSubclass, 1, 0);
            }
            if (st->btnOk) SetWindowSubclass(st->btnOk, RenameBtnSubclass, 1, reinterpret_cast<DWORD_PTR>(st));
            if (st->btnCancel) SetWindowSubclass(st->btnCancel, RenameBtnSubclass, 1, reinterpret_cast<DWORD_PTR>(st));
            LayoutRenameDlg(*st);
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
            RECT rc{};
            GetClientRect(hwnd, &rc);
            theme::FillSolid(dc, rc, theme::Color(theme::Token::WindowBg));
            if (st) {
                const wchar_t* prompt = st->isDir ? T(Str::RenamePromptDir) : T(Str::RenamePromptFile);
                theme::DrawTextLine(dc, prompt, st->labelRc, theme::FontBody(),
                                    theme::Color(theme::Token::TextPrimary),
                                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                theme::FillRound(dc, st->editBoxRc, theme::Scale(6), theme::Color(theme::Token::CardBg));
                theme::StrokeRound(dc, st->editBoxRc, theme::Scale(6),
                                   theme::Color(st->errorText.empty() ? theme::Token::Accent : theme::Token::Danger),
                                   1);
                if (!st->errorText.empty()) {
                    theme::DrawTextLine(dc, st->errorText, st->errRc, theme::FontCaption(),
                                        theme::Color(theme::Token::Danger),
                                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                }
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLOREDIT: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, theme::Color(theme::Token::TextPrimary));
            SetBkColor(dc, theme::Color(theme::Token::CardBg));
            return reinterpret_cast<LRESULT>(theme::Brush(theme::Token::CardBg));
        }
        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            if (!dis || dis->CtlType != ODT_BUTTON || !st) return FALSE;
            theme::ButtonPaint p;
            p.rc       = dis->rcItem;
            p.primary  = (dis->CtlID == IDOK);
            p.disabled = (dis->itemState & ODS_DISABLED) != 0;
            p.pressed  = (dis->itemState & ODS_SELECTED) != 0;
            p.focused  = (dis->itemState & ODS_FOCUS) != 0 && !p.disabled;
            auto it = st->hot.find(dis->hwndItem);
            p.hot = it != st->hot.end() && it->second;
            wchar_t label[64]{};
            GetWindowTextW(dis->hwndItem, label, ARRAYSIZE(label));
            p.text = label;
            theme::PaintButton(dis->hDC, p);
            return TRUE;
        }
        case WM_COMMAND: {
            if (!st) return 0;
            const int id = LOWORD(wParam);
            const int code = HIWORD(wParam);
            if (id == kRenameEditId && code == EN_CHANGE) {
                if (!st->errorText.empty()) {
                    st->errorText.clear();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (id == IDOK) {
                const int len = GetWindowTextLengthW(st->edit);
                std::wstring val(static_cast<size_t>(std::max(0, len)) + 1, L'\0');
                if (len > 0) GetWindowTextW(st->edit, val.data(), len + 1);
                val.resize(static_cast<size_t>(std::max(0, len)));
                val = Trim(val);

                std::wstring err;
                if (!IsValidNewFileName(val, &err)) {
                    st->errorText = err;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    SetFocus(st->edit);
                    return 0;
                }
                if (val == st->currentName) {
                    st->accepted = false;
                    DestroyWindow(hwnd);
                    return 0;
                }
                st->resultName = std::move(val);
                st->accepted = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == IDCANCEL) {
                st->accepted = false;
                DestroyWindow(hwnd);
                return 0;
            }
            return 0;
        }
        case WM_DPICHANGED: {
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            if (st) {
                if (st->edit) {
                    SendMessageW(st->edit, WM_SETFONT, reinterpret_cast<WPARAM>(theme::FontBody()), TRUE);
                }
                LayoutRenameDlg(*st);
            }
            InvalidateRect(hwnd, nullptr, TRUE);
            return 0;
        }
        case WM_CLOSE:
            if (st) st->accepted = false;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                st->closed = true;
                if (st->owner && IsWindow(st->owner)) {
                    EnableWindow(st->owner, TRUE);
                    SetForegroundWindow(st->owner);
                }
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

std::wstring PickNewName(HWND owner, const std::wstring& currentPath) {
    const std::wstring norm = PathResolver::Normalize(currentPath);
    if (norm.empty()) return {};

    const size_t slash = norm.find_last_of(L'\\');
    const std::wstring base = (slash == std::wstring::npos) ? norm : norm.substr(slash + 1);
    if (base.empty()) return {};

    const DWORD attrs = GetFileAttributesW(norm.c_str());
    const bool isDir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;

    static bool registered = false;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = RenameDlgProc;
        wc.hInstance     = inst;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"UnlockerRenameDialog";
        wc.hIcon         = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                         GetSystemMetrics(SM_CXICON),
                                                         GetSystemMetrics(SM_CYICON), 0));
        wc.hIconSm       = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                         GetSystemMetrics(SM_CXSMICON),
                                                         GetSystemMetrics(SM_CYSMICON), 0));
        RegisterClassExW(&wc);
        registered = true;
    }

    RenameDlgState st;
    st.owner = owner;
    st.currentName = base;
    st.isDir = isDir;

    const int contentW = theme::Scale(kRenameContentW);
    const int contentH = theme::Scale(kRenameContentH);
    RECT frame{ 0, 0, contentW, contentH };
    AdjustWindowRectExForDpi(&frame, kRenameStyle, FALSE, kRenameExStyle,
                             static_cast<UINT>(theme::Dpi()));
    const int w = frame.right - frame.left;
    const int h = frame.bottom - frame.top;

    RECT pr{};
    if (owner && IsWindow(owner)) GetWindowRect(owner, &pr);
    else SystemParametersInfoW(SPI_GETWORKAREA, 0, &pr, 0);
    const int x = pr.left + ((pr.right - pr.left) - w) / 2;
    const int y = pr.top + ((pr.bottom - pr.top) - h) / 3;

    HWND dlg = CreateWindowExW(kRenameExStyle, L"UnlockerRenameDialog", T(Str::BtnUnlockRename),
                               kRenameStyle, x, y, w, h, owner, nullptr, inst, &st);
    if (!dlg) return {};

    theme::ApplyWindowFrame(dlg);
    if (owner && IsWindow(owner)) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    if (st.edit) {
        SetFocus(st.edit);
        // 与资源管理器 F2 习惯一致：文件默认选中主干名（保留扩展名），文件夹全选
        int selEnd = -1;
        if (!isDir) {
            const size_t dot = base.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0) selEnd = static_cast<int>(dot);
        }
        SendMessageW(st.edit, EM_SETSEL, 0, selEnd);
    }

    MSG msg{};
    while (!st.closed) {
        const BOOL r = GetMessageW(&msg, nullptr, 0, 0);
        if (r <= 0) {
            if (r == 0) PostQuitMessage(static_cast<int>(msg.wParam));
            if (IsWindow(dlg)) DestroyWindow(dlg);
            break;
        }
        if (IsWindow(dlg) && IsDialogMessageW(dlg, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return st.accepted ? st.resultName : std::wstring();
}

}  // namespace ul
