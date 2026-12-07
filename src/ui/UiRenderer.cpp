#include "ui/UiRenderer.h"

#include <commctrl.h>

#include <algorithm>
#include <string>

#include "common/ErrorMap.h"
#include "common/Lang.h"
#include "ui/Theme.h"

namespace ul::ui {
namespace {

COLORREF StateSemanticColor(const UiItem& it) {
    if (it.verdict == Verdict::Deny) return theme::Color(theme::Token::Danger);
    if (!it.scanned) return theme::Color(theme::Token::TextTertiary);
    switch (it.state) {
        case OccupancyState::Free:           return theme::Color(theme::Token::Success);
        case OccupancyState::Locked:
        case OccupancyState::LockedByKernel: return theme::Color(theme::Token::Danger);
        case OccupancyState::ImageMapped:
        case OccupancyState::AccessDenied:   return theme::Color(theme::Token::Warning);
        case OccupancyState::Opened:         return theme::Color(theme::Token::TextSecondary);
        case OccupancyState::NotFound:
        case OccupancyState::Error:          return theme::Color(theme::Token::TextTertiary);
    }
    return theme::Color(theme::Token::TextPrimary);
}

COLORREF ProcStateColor(const UiApp& app, int item) {
    const int kind = (item >= 0 && static_cast<size_t>(item) < app.procKind.size())
                         ? app.procKind[static_cast<size_t>(item)]
                         : 0;
    switch (kind) {
        case 1:  return theme::Color(theme::Token::Danger);       // 受保护
        case 2:  return theme::Color(theme::Token::Warning);      // 映射
        case 3:  return theme::Color(theme::Token::Warning);      // 子项占用
        case 4:  return theme::Color(theme::Token::TextTertiary); // 未知
        default: return theme::Color(theme::Token::TextSecondary);
    }
}

void DrawCells(HDC dc, HWND list, int item, const RECT& row, const COLORREF* colors, int count) {
    const int pad = theme::Scale(10);
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, row.left, row.top, row.right, row.bottom);

    RECT cell = row;
    for (int col = 0; col < count && cell.left < row.right; ++col) {
        const int w = static_cast<int>(
            SendMessageW(list, LVM_GETCOLUMNWIDTH, static_cast<WPARAM>(col), 0));
        cell.right = cell.left + w;

        wchar_t buf[512]{};
        ListView_GetItemText(list, item, col, buf, ARRAYSIZE(buf));
        if (buf[0]) {
            RECT tr = cell;
            tr.left += pad + (col == 0 ? theme::Scale(6) : 0);
            tr.right -= theme::Scale(4);
            theme::DrawTextLine(dc, buf, tr, theme::FontBody(), colors[col],
                                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        cell.left = cell.right;
    }
    RestoreDC(dc, saved);
}

void DrawFocusRing(const DRAWITEMSTRUCT* dis) {
    if ((dis->itemState & ODS_FOCUS) == 0 || theme::HighContrast()) return;
    RECT fr = dis->rcItem;
    InflateRect(&fr, -theme::Scale(1), -theme::Scale(1));
    theme::StrokeRound(dis->hDC, fr, 0, theme::Color(theme::Token::Accent), 1);
}

// 表头的父窗口是 ListView，它不会把 NM_CUSTOMDRAW 转发给我们，
// 所以表头只能靠子类化直接接管 WM_PAINT（这是唯一稳定生效的自绘入口）
LRESULT CALLBACK HeaderSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                    UINT_PTR idSubclass, DWORD_PTR) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            DrawHeaderAll(hwnd, dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;   // 整条由 WM_PAINT 覆盖
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, HeaderSubclassProc, idSubclass);
            break;
        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK ButtonSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                    UINT_PTR idSubclass, DWORD_PTR dwRefData) {
    auto* app = reinterpret_cast<UiApp*>(dwRefData);
    switch (msg) {
        case WM_KEYDOWN:
            // 回车激活当前聚焦按钮本身（兼容主窗口、设置窗和询问框）；ESC 转 IDCANCEL 关闭弹窗
            if (wParam == VK_RETURN) {
                SendMessageW(hwnd, BM_CLICK, 0, 0);
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                PostMessageW(GetParent(hwnd), WM_COMMAND, MAKEWPARAM(IDCANCEL, 0),
                             reinterpret_cast<LPARAM>(hwnd));
                return 0;
            }
            break;
        case WM_SETCURSOR:
            // 链接按钮：手型光标（其余按钮保持箭头）
            if (LOWORD(lParam) == HTCLIENT && GetDlgCtrlID(hwnd) == ID_SET_LINK) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE:
            if (app && !app->btnHot[hwnd]) {
                app->btnHot[hwnd] = true;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        case WM_MOUSELEAVE:
            if (app && app->btnHot[hwnd]) {
                app->btnHot[hwnd] = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        case WM_ERASEBKGND:
            return 1;   // 整块由 WM_DRAWITEM 覆盖，先刷一遍反而闪
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_ENABLE:
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case WM_NCDESTROY:
            if (app) app->btnHot.erase(hwnd);
            RemoveWindowSubclass(hwnd, ButtonSubclassProc, idSubclass);
            break;
        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

}  // namespace

int ButtonWidth(HDC dc, HWND h, const wchar_t* glyph) {
    wchar_t buf[128]{};
    if (h) GetWindowTextW(h, buf, ARRAYSIZE(buf));
    int w = theme::MeasureText(dc, buf, theme::FontBody());
    if (glyph && *glyph) w += theme::MeasureText(dc, glyph, theme::FontIcon()) + theme::Scale(8);
    w += theme::ControlPadX() * 2;
    return std::max(w, theme::Scale(40));
}

int CheckWidth(HDC dc, HWND h) {
    wchar_t buf[128]{};
    if (h) GetWindowTextW(h, buf, ARRAYSIZE(buf));
    return theme::ControlPadX() + theme::Scale(16) + theme::Scale(8) +
           theme::MeasureText(dc, buf, theme::FontBody()) + theme::ControlPadX();
}

int IconButtonWidth(HDC dc, const wchar_t* glyph) {
    if (!glyph || !*glyph) return theme::ControlPadX() * 2;
    int ink = theme::MeasureGlyphInk(dc, glyph[0], theme::FontIcon());
    if (ink <= 0) ink = theme::MeasureText(dc, glyph, theme::FontIcon());
    return theme::ControlPadX() * 2 + ink;
}

void SetCardRegion(HWND h, int w, int hgt, int radius) {
    if (!h || w <= 0 || hgt <= 0) return;
    HRGN rgn = CreateRoundRectRgn(0, 0, w + 1, hgt + 1, radius * 2, radius * 2);
    if (rgn) SetWindowRgn(h, rgn, TRUE);
}

void FitListWidth(HWND list, int flexCol, const int* baseWidth, int count) {
    if (!list) return;
    RECT rc{};
    GetClientRect(list, &rc);
    if (rc.right <= rc.left) return;

    int total = 0;
    int cols[8]{};
    for (int i = 0; i < count && i < 8; ++i) {
        cols[i] = theme::Scale(baseWidth[i]);
        total += cols[i];
    }
    int flex = cols[flexCol] + (rc.right - total);
    if (flex < theme::Scale(150)) flex = theme::Scale(150);
    SendMessageW(list, LVM_SETCOLUMNWIDTH, static_cast<WPARAM>(flexCol), MAKELPARAM(flex, 0));
}

void LayoutMainWindow(UiApp& app, HWND hwnd) {
    if (!hwnd || !app.btnAddFile) return;
    RECT client{};
    GetClientRect(hwnd, &client);
    const int W = client.right, H = client.bottom;

    const int pad     = theme::Scale(12);
    const int gap     = theme::Scale(6);
    const int titleH  = theme::Scale(32);
    const int btnH    = theme::Scale(30);
    const int capW    = theme::Scale(46);
    const int cardGap = theme::Scale(8);
    const int cardR   = theme::Scale(8);

    app.titleRc = { 0, 0, W, titleH };

    int bx = W - capW;
    MoveWindow(app.btnClose, bx, 0, capW, titleH, TRUE); bx -= capW;
    MoveWindow(app.btnMax, bx, 0, capW, titleH, TRUE); bx -= capW;
    MoveWindow(app.btnMin, bx, 0, capW, titleH, TRUE);

    int y = titleH + theme::Scale(4);

    if (app.bannerVisible) {
        app.bannerRc = { pad, y, W - pad, y + theme::Scale(34) };
        y = app.bannerRc.bottom + theme::Scale(8);
    } else {
        SetRectEmpty(&app.bannerRc);
    }

    const int toolbarH = theme::Scale(36);
    const int toolY = y + (toolbarH - btnH) / 2;
    const int toolBottom = y + toolbarH;

    const int box = theme::Scale(22);
    app.titleCenterY = std::min(toolY / 2, titleH - box / 2);

    HDC dc = GetDC(hwnd);
    int x = pad;
    struct ToolBtn { HWND h; const wchar_t* glyph; };
    const ToolBtn tools[] = { { app.btnAddFile, kGlyphAddFile },
                              { app.btnAddDir, kGlyphAddDir },
                              { app.btnDeep, kGlyphAdmin } };
    for (const auto& t : tools) {
        const int w = ButtonWidth(dc, t.h, t.glyph);
        MoveWindow(t.h, x, toolY, w, btnH, TRUE);
        x += w + gap;
    }
    const int chkW = CheckWidth(dc, app.chkForce);
    MoveWindow(app.chkForce, x, toolY, chkW, btnH, TRUE);

    const int gearW = IconButtonWidth(dc, kGlyphSettings);
    MoveWindow(app.btnSettings, W - pad - gearW, toolY, gearW, btnH, TRUE);

    struct ActBtn { HWND h; const wchar_t* glyph; };
    const ActBtn acts[] = { { app.btnUnlock, kGlyphUnlock }, { app.btnDelete, kGlyphDelete },
                            { app.btnRename, kGlyphRename }, { app.btnMove, kGlyphMove },
                            { app.btnCopy, kGlyphCopy },     { app.btnRescan, kGlyphRefresh } };
    int widths[6]{};
    int total = gap * 5;
    for (int i = 0; i < 6; ++i) {
        widths[i] = ButtonWidth(dc, acts[i].h, acts[i].glyph);
        total += widths[i];
    }
    ReleaseDC(hwnd, dc);

    const bool stackBar = (total + theme::Scale(230) + pad * 2 > W);
    const int barH = stackBar ? theme::Scale(76) : theme::Scale(44);
    const int barY = H - barH;
    int ax = W - pad - total;
    const int actY = stackBar ? (H - theme::Scale(44) + (theme::Scale(44) - btnH) / 2)
                              : (barY + (barH - btnH) / 2);
    for (int i = 0; i < 6; ++i) {
        MoveWindow(acts[i].h, ax, actY, widths[i], btnH, TRUE);
        ax += widths[i] + gap;
    }
    if (stackBar) {
        app.statusRc = { pad, barY + theme::Scale(6), W - pad, barY + theme::Scale(6) + theme::Scale(22) };
    } else {
        app.statusRc = { pad, barY, std::max(pad + theme::Scale(40), W - pad - total - theme::Scale(12)),
                         barY + barH };
    }

    const int top = toolBottom + theme::Scale(8);
    int avail = barY - theme::Scale(8) - top;
    if (avail < theme::Scale(180)) avail = theme::Scale(180);
    int fileH = avail * 55 / 100;
    int procH = avail - fileH - cardGap;
    if (procH < theme::Scale(96)) {
        procH = std::min(theme::Scale(96), avail / 2);
        fileH = avail - procH - cardGap;
    }

    app.fileCardRc = { pad, top, W - pad, top + fileH };
    app.procCardRc = { pad, app.fileCardRc.bottom + cardGap, W - pad,
                       app.fileCardRc.bottom + cardGap + procH };

    RECT files = app.fileCardRc;
    InflateRect(&files, -1, -1);
    RECT procs = app.procCardRc;
    InflateRect(&procs, -1, -1);

    const int fw = files.right - files.left, fh = files.bottom - files.top;
    const int pw = procs.right - procs.left, ph = procs.bottom - procs.top;
    MoveWindow(app.listFiles, files.left, files.top, fw, fh, TRUE);
    MoveWindow(app.listProcs, procs.left, procs.top, pw, ph, TRUE);
    SetCardRegion(app.listFiles, fw, fh, cardR - 1);
    SetCardRegion(app.listProcs, pw, ph, cardR - 1);

    static const int kFileBase[kFileColumns] = { 430, 90, 190, 130 };
    static const int kProcBase[kProcColumns] = { 220, 70, 260, 60, 90 };
    FitListWidth(app.listFiles, 0, kFileBase, kFileColumns);
    FitListWidth(app.listProcs, 2, kProcBase, kProcColumns);

    int headerH = 0;
    if (app.hdrFiles && IsWindow(app.hdrFiles)) {
        RECT hr{};
        GetWindowRect(app.hdrFiles, &hr);
        headerH = hr.bottom - hr.top;
    }
    const int hintTop = files.top + headerH;
    const int iconH = theme::Scale(46);
    const int textH = theme::Scale(44);
    const int blockH = iconH + theme::Scale(4) + textH;
    const int blockTop = hintTop + std::max(0, static_cast<int>(files.bottom - hintTop - blockH) / 2);
    MoveWindow(app.hintIcon, files.left + theme::Scale(8), blockTop, fw - theme::Scale(16), iconH, TRUE);
    MoveWindow(app.hint, files.left + theme::Scale(8), blockTop + iconH + theme::Scale(4),
               fw - theme::Scale(16), textH, TRUE);
}

void PaintTitleBar(const UiApp& app, HDC dc) {
    if (!app.hwnd || IsRectEmpty(&app.titleRc)) return;
    const int h = theme::Scale(32);
    const int pad = theme::Scale(14);
    const int box = theme::Scale(22);
    const int cy = app.titleCenterY > 0 ? app.titleCenterY : h / 2;
    const bool active = GetForegroundWindow() == app.hwnd;

    RECT logo{ pad, cy - box / 2, pad + box, cy + box / 2 };
    theme::FillRound(dc, logo, theme::Scale(6), theme::Color(theme::Token::Accent));
    theme::DrawTextLine(dc, L"\xE785", logo, theme::FontIconSmall(),
                        theme::Color(theme::Token::AccentText),
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    const int textTop = cy - h / 2;
    const int textBottom = cy + h / 2;

    const int nameX = logo.right + theme::Scale(10);
    const std::wstring name = L"Unlocker";
    const int nameW = theme::MeasureText(dc, name, theme::FontStrong());
    RECT tr{ nameX, textTop, nameX + nameW + theme::Scale(2), textBottom };
    theme::DrawTextLine(dc, name, tr, theme::FontStrong(),
                        theme::Color(active ? theme::Token::TextPrimary : theme::Token::TextSecondary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    RECT sr{ tr.right + theme::Scale(8), textTop, app.titleRc.right - theme::Scale(160), textBottom };
    theme::DrawTextLine(dc, T(Str::AppSubtitle), sr, theme::FontCaption(),
                        theme::Color(theme::Token::TextTertiary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

void PaintBanner(const UiApp& app, HDC dc) {
    if (!app.bannerVisible || IsRectEmpty(&app.bannerRc)) return;
    theme::FillRound(dc, app.bannerRc, theme::Scale(6), theme::Color(theme::Token::WarningBg));

    RECT bar{ app.bannerRc.left + theme::Scale(1), app.bannerRc.top + theme::Scale(9),
              app.bannerRc.left + theme::Scale(4), app.bannerRc.bottom - theme::Scale(9) };
    theme::FillRound(dc, bar, theme::Scale(2), theme::Color(theme::Token::Warning));

    RECT tr = app.bannerRc;
    tr.left = bar.right + theme::Scale(10);
    tr.right -= theme::Scale(12);
    theme::DrawTextLine(dc, app.bannerText, tr, theme::FontBody(),
                        theme::Color(theme::Token::TextPrimary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

void PaintCards(const UiApp& app, HDC dc) {
    if (!IsRectEmpty(&app.fileCardRc)) theme::DrawCard(dc, app.fileCardRc, theme::Scale(8));
    if (!IsRectEmpty(&app.procCardRc)) theme::DrawCard(dc, app.procCardRc, theme::Scale(8));
}

void PaintStatus(const UiApp& app, HDC dc) {
    if (app.statusText.empty() || IsRectEmpty(&app.statusRc)) return;
    const int cy = (app.statusRc.top + app.statusRc.bottom) / 2;
    const int r = theme::Scale(3);
    RECT dot{ app.statusRc.left, cy - r, app.statusRc.left + r * 2, cy + r };
    theme::FillRound(dc, dot, r,
                     theme::Color(app.statusAccent ? theme::Token::Accent : theme::Token::TextTertiary));

    RECT tr{ dot.right + theme::Scale(8), app.statusRc.top, app.statusRc.right, app.statusRc.bottom };
    theme::DrawTextLine(dc, app.statusText, tr, theme::FontCaption(),
                        theme::Color(theme::Token::TextSecondary),
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

void DrawFileRow(const UiApp& app, const DRAWITEMSTRUCT* dis) {
    const int idx = static_cast<int>(dis->itemID);
    if (idx < 0 || static_cast<size_t>(idx) >= app.items.size()) {
        theme::FillSolid(dis->hDC, dis->rcItem, theme::Color(theme::Token::CardBg));
        return;
    }
    const UiItem& it = app.items[static_cast<size_t>(idx)];
    const bool selected = (dis->itemState & ODS_SELECTED) != 0;

    COLORREF bg = theme::Color(theme::Token::CardBg);
    if (it.verdict == Verdict::Deny) bg = theme::Color(theme::Token::DangerBg);
    if (selected) bg = theme::Color(theme::Token::SelectedBg);
    theme::FillSolid(dis->hDC, dis->rcItem, bg);

    if (selected) {
        RECT bar = dis->rcItem;
        bar.left += theme::Scale(4);
        bar.right = bar.left + theme::Scale(3);
        InflateRect(&bar, 0, -theme::Scale(7));
        theme::FillRound(dis->hDC, bar, theme::Scale(2), theme::Color(theme::Token::Accent));
    }

    const COLORREF colors[kFileColumns] = {
        theme::Color(theme::Token::TextPrimary),
        theme::Color(theme::Token::TextSecondary),
        theme::Color(theme::Token::TextPrimary),
        StateSemanticColor(it),
    };
    DrawCells(dis->hDC, dis->hwndItem, idx, dis->rcItem, colors, kFileColumns);
    DrawFocusRing(dis);
}

void DrawProcRow(const UiApp& app, const DRAWITEMSTRUCT* dis) {
    const int idx = static_cast<int>(dis->itemID);
    if (idx < 0) return;
    const bool selected = (dis->itemState & ODS_SELECTED) != 0;

    COLORREF bg = theme::Color(theme::Token::CardBg);
    if (selected) bg = theme::Color(theme::Token::SelectedBg);
    theme::FillSolid(dis->hDC, dis->rcItem, bg);

    if (selected) {
        RECT bar = dis->rcItem;
        bar.left += theme::Scale(4);
        bar.right = bar.left + theme::Scale(3);
        InflateRect(&bar, 0, -theme::Scale(7));
        theme::FillRound(dis->hDC, bar, theme::Scale(2), theme::Color(theme::Token::Accent));
    }

    const COLORREF colors[kProcColumns] = {
        theme::Color(theme::Token::TextPrimary),
        theme::Color(theme::Token::TextSecondary),
        theme::Color(theme::Token::TextSecondary),
        theme::Color(theme::Token::TextSecondary),
        ProcStateColor(app, idx),
    };
    DrawCells(dis->hDC, dis->hwndItem, idx, dis->rcItem, colors, kProcColumns);
    DrawFocusRing(dis);
}

void FillListTail(HWND list, HDC dc) {
    if (!list || !dc) return;
    RECT client{};
    GetClientRect(list, &client);

    int tailTop = client.top;
    const int count = ListView_GetItemCount(list);
    if (count > 0) {
        RECT ir{};
        if (ListView_GetItemRect(list, count - 1, &ir, LVIR_BOUNDS)) tailTop = ir.bottom;
    } else {
        HWND header = reinterpret_cast<HWND>(SendMessageW(list, LVM_GETHEADER, 0, 0));
        if (header) {
            RECT hr{};
            GetWindowRect(header, &hr);
            tailTop = hr.bottom - hr.top;
        }
    }
    if (tailTop >= client.bottom) return;

    RECT tail{ client.left, tailTop, client.right, client.bottom };
    theme::FillSolid(dc, tail, theme::Color(theme::Token::CardBg));
}

void DrawHeaderAll(HWND header, HDC dc) {
    if (!header || !dc) return;
    RECT rc{};
    GetClientRect(header, &rc);
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;

    theme::FillSolid(dc, rc, theme::Color(theme::Token::CardBg));

    const int count = Header_GetItemCount(header);
    for (int i = 0; i < count; ++i) {
        RECT ir{};
        if (!Header_GetItemRect(header, i, &ir)) continue;

        wchar_t buf[128]{};
        HDITEMW item{};
        item.mask = HDI_TEXT;
        item.pszText = buf;
        item.cchTextMax = ARRAYSIZE(buf);
        if (!Header_GetItem(header, i, &item)) continue;

        RECT tr = ir;
        tr.left += theme::Scale(10) + (i == 0 ? theme::Scale(6) : 0);
        tr.right -= theme::Scale(4);
        theme::DrawTextLine(dc, buf, tr, theme::FontCaption(),
                            theme::Color(theme::Token::TextSecondary),
                            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

    RECT line{ rc.left, rc.bottom - theme::Scale(1), rc.right, rc.bottom };
    theme::FillSolid(dc, line, theme::Color(theme::Token::Divider));
}

void SubclassOwnerButton(HWND h, UiApp& app) {
    if (h) SetWindowSubclass(h, ButtonSubclassProc, 1, reinterpret_cast<DWORD_PTR>(&app));
}

void DrawOwnerButton(const UiApp& app, const DRAWITEMSTRUCT* dis) {
    const int id = static_cast<int>(dis->CtlID);
    theme::ButtonPaint p;
    p.rc = dis->rcItem;
    p.disabled = (dis->itemState & ODS_DISABLED) != 0;
    p.pressed = (dis->itemState & ODS_SELECTED) != 0;
    p.focused = (dis->itemState & ODS_FOCUS) != 0 && !p.disabled;
    auto hot = app.btnHot.find(dis->hwndItem);
    p.hot = hot != app.btnHot.end() && hot->second;

    switch (id) {
        case ID_ADD_FILE:  p.glyph = kGlyphAddFile; break;
        case ID_ADD_DIR:   p.glyph = kGlyphAddDir; break;
        case ID_DEEP_SCAN: p.glyph = kGlyphAdmin; break;
        case ID_FORCE:
            p.checkbox = true;
            p.checked = app.forceOn;
            break;
        case ID_UNLOCK:   p.glyph = kGlyphUnlock; p.primary = true; break;
        case ID_DELETE:   p.glyph = kGlyphDelete; break;
        case ID_RENAME:   p.glyph = kGlyphRename; break;
        case ID_MOVE:     p.glyph = kGlyphMove; break;
        case ID_COPY:     p.glyph = kGlyphCopy; break;
        case ID_RESCAN:   p.glyph = kGlyphRefresh; break;
        case ID_SETTINGS: p.glyph = kGlyphSettings; break;
        case ID_MINIMIZE:
            p.caption = true;
            p.glyph = kGlyphMin;
            break;
        case ID_MAXIMIZE:
            p.caption = true;
            p.glyph = IsZoomed(app.hwnd) ? kGlyphRestore : kGlyphMax;
            break;
        case ID_CLOSE:
            p.caption = true;
            p.glyph = kGlyphClose;
            p.closeStyle = true;
            break;
        default:
            break;
    }

    if (p.caption || id == ID_SETTINGS) {
        p.text.clear();
    } else {
        wchar_t label[128]{};
        GetWindowTextW(dis->hwndItem, label, ARRAYSIZE(label));
        p.text = label;
    }

    theme::PaintButton(dis->hDC, p);
}

void ApplyThemeToControls(UiApp& app) {
    for (HWND lv : { app.listFiles, app.listProcs }) {
        if (!lv) continue;
        ListView_SetBkColor(lv, theme::Color(theme::Token::CardBg));
        ListView_SetTextBkColor(lv, theme::Color(theme::Token::CardBg));
        ListView_SetTextColor(lv, theme::Color(theme::Token::TextPrimary));
        SendMessageW(lv, WM_SETFONT, reinterpret_cast<WPARAM>(theme::FontBody()), TRUE);
        theme::ApplyChildTheme(lv);
        HWND header = reinterpret_cast<HWND>(SendMessageW(lv, LVM_GETHEADER, 0, 0));
        if (header) {
            SendMessageW(header, WM_SETFONT, reinterpret_cast<WPARAM>(theme::FontBody()), TRUE);
            theme::ClearChildTheme(header);
            SetWindowSubclass(header, HeaderSubclassProc, 1, 0);
        }
    }
    if (app.hint) {
        SendMessageW(app.hint, WM_SETFONT, reinterpret_cast<WPARAM>(theme::FontBody()), TRUE);
        InvalidateRect(app.hint, nullptr, TRUE);
    }
    if (app.hintIcon) {
        SendMessageW(app.hintIcon, WM_SETFONT, reinterpret_cast<WPARAM>(theme::FontIconLarge()), TRUE);
        InvalidateRect(app.hintIcon, nullptr, TRUE);
    }
}

}  // namespace ul::ui
