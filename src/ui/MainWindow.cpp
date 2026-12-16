#include "ui/MainWindow.h"

#include <commctrl.h>
#include <dbt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <memory>
#include <set>
#include <string>
#include <vector>

#include "common/ErrorMap.h"
#include "common/Lang.h"
#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/HandleScanner.h"
#include "core/LockBreaker.h"
#include "core/PathResolver.h"
#include "core/PolicyGuard.h"
#include "core/Privilege.h"
#include "shell/ShellIntegration.h"
#include "ui/ElevationCheck.h"
#include "ui/FilePicker.h"
#include "ui/SettingsDialog.h"
#include "ui/ShellPromptDialog.h"
#include "ui/Theme.h"
#include "ui/UiController.h"
#include "ui/UiIpc.h"
#include "ui/UiRenderer.h"
#include "ui/UiState.h"

#pragma comment(lib, "comctl32.lib")

namespace ul {
namespace {

using namespace ul::ui;

UiApp g;

struct ColDef {
    int width;
    Str name;
};
const ColDef kFileCols[kFileColumns] = {
    { 430, Str::ColPath }, { 90, Str::ColSize }, { 190, Str::ColOwner }, { 130, Str::ColStatus }
};
const ColDef kProcCols[kProcColumns] = {
    { 220, Str::ColProcess }, { 70, Str::ColPid }, { 260, Str::ColDesc },
    { 60, Str::ColHandles },  { 90, Str::ColStatus }
};

std::wstring IdleStatusText() {
    if (g.failClosed) return T(Str::StatusFailClosed);
    if (g.elevated) return T(Str::StatusIdleElevated);
    return T(Str::StatusIdle);
}

std::wstring OwnersSummary(const UiItem& it) {
    if (it.owners.empty()) return L"—";
    std::wstring first = it.owners.front().name;
    if (first.empty()) first = L"PID " + std::to_wstring(it.owners.front().pid);
    if (it.owners.size() > 1) first += L" (+" + std::to_wstring(it.owners.size() - 1) + L")";
    return first;
}

std::wstring StateText(const UiItem& it) {
    if (it.verdict == Verdict::Deny) return T(Str::StateBlocked);
    if (!it.scanned) return it.scanning ? T(Str::StateScanning) : T(Str::StatePending);
    std::wstring t = OccupancyText(it.state);
    if (it.verdict == Verdict::Confirm) t = std::wstring(T(Str::StateConfirmPrefix)) + t;
    return t;
}

void UpdateFileRow(int idx) {
    if (!g.listFiles || idx < 0 || static_cast<size_t>(idx) >= g.items.size()) return;
    const UiItem& it = g.items[static_cast<size_t>(idx)];
    const std::wstring sizeText = it.dir ? T(Str::EntryIsDir) : FormatSize(it.size);
    const std::wstring ownerText = OwnersSummary(it);
    const std::wstring stateText = StateText(it);
    ListView_SetItemText(g.listFiles, idx, 0, const_cast<wchar_t*>(it.path.c_str()));
    ListView_SetItemText(g.listFiles, idx, 1, const_cast<wchar_t*>(sizeText.c_str()));
    ListView_SetItemText(g.listFiles, idx, 2, const_cast<wchar_t*>(ownerText.c_str()));
    ListView_SetItemText(g.listFiles, idx, 3, const_cast<wchar_t*>(stateText.c_str()));
    ListView_RedrawItems(g.listFiles, idx, idx);
}

void RefreshFileList() {
    if (!g.listFiles) return;

    // 从旧列表项的 LVIF_PARAM 读取稳定条目 ID，即便 g.items 已增删也能准确保留选区与焦点
    std::set<uint64_t> selectedIds;
    uint64_t focusedId = 0;
    auto readRowId = [](int row) -> uint64_t {
        LVITEMW q{};
        q.mask = LVIF_PARAM;
        q.iItem = row;
        return ListView_GetItem(g.listFiles, &q) ? static_cast<uint64_t>(q.lParam) : 0;
    };
    for (int i = ListView_GetNextItem(g.listFiles, -1, LVNI_SELECTED); i >= 0;
         i = ListView_GetNextItem(g.listFiles, i, LVNI_SELECTED)) {
        if (const uint64_t id = readRowId(i); id != 0) selectedIds.insert(id);
    }
    if (const int foc = ListView_GetNextItem(g.listFiles, -1, LVNI_FOCUSED); foc >= 0) {
        focusedId = readRowId(foc);
    }

    SendMessageW(g.listFiles, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(g.listFiles);

    for (size_t i = 0; i < g.items.size(); ++i) {
        const UiItem& it = g.items[i];
        LVITEMW lv{};
        lv.mask = LVIF_TEXT | LVIF_PARAM;
        lv.iItem = static_cast<int>(i);
        lv.pszText = const_cast<wchar_t*>(it.path.c_str());
        lv.lParam = static_cast<LPARAM>(it.id);
        ListView_InsertItem(g.listFiles, &lv);

        const std::wstring sizeText = it.dir ? T(Str::EntryIsDir) : FormatSize(it.size);
        const std::wstring ownerText = OwnersSummary(it);
        const std::wstring stateText = StateText(it);
        ListView_SetItemText(g.listFiles, static_cast<int>(i), 1, const_cast<wchar_t*>(sizeText.c_str()));
        ListView_SetItemText(g.listFiles, static_cast<int>(i), 2, const_cast<wchar_t*>(ownerText.c_str()));
        ListView_SetItemText(g.listFiles, static_cast<int>(i), 3, const_cast<wchar_t*>(stateText.c_str()));

        UINT stMask = 0;
        if (selectedIds.count(it.id)) stMask |= LVIS_SELECTED;
        if (focusedId != 0 && it.id == focusedId) stMask |= LVIS_FOCUSED;
        if (stMask != 0) {
            ListView_SetItemState(g.listFiles, static_cast<int>(i), stMask, stMask);
        }
    }
    SendMessageW(g.listFiles, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g.listFiles, nullptr, TRUE);

    if (g.hint) ShowWindow(g.hint, g.items.empty() ? SW_SHOW : SW_HIDE);
    if (g.hintIcon) ShowWindow(g.hintIcon, g.items.empty() ? SW_SHOW : SW_HIDE);
}

void RefreshProcessList() {
    if (!g.listProcs) return;
    SendMessageW(g.listProcs, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(g.listProcs);
    g.procKind.clear();
    g.displayedProcs.clear();

    std::vector<const UiItem*> targets;
    const int sel = ListView_GetNextItem(g.listFiles, -1, LVNI_SELECTED);
    if (sel >= 0) {
        for (int i = sel; i >= 0; i = ListView_GetNextItem(g.listFiles, i, LVNI_SELECTED)) {
            if (static_cast<size_t>(i) < g.items.size()) targets.push_back(&g.items[static_cast<size_t>(i)]);
        }
    } else {
        for (const auto& it : g.items) targets.push_back(&it);
    }

    std::vector<UiOwner> merged;
    for (const UiItem* it : targets) {
        for (const auto& o : it->owners) {
            bool found = false;
            for (auto& m : merged) {
                if (m.pid == o.pid) {
                    m.handles += o.handles;
                    if (m.via.empty()) m.via = o.via;
                    if (o.image) m.image = true;
                    if (m.fullPath.empty()) m.fullPath = o.fullPath;
                    if (m.desc.empty()) m.desc = o.desc;
                    found = true;
                    break;
                }
            }
            if (!found) merged.push_back(o);
        }
    }

    int row = 0;
    for (const auto& o : merged) {
        LVITEMW lv{};
        lv.mask = LVIF_TEXT;
        lv.iItem = row;
        lv.pszText = const_cast<wchar_t*>(o.name.c_str());
        ListView_InsertItem(g.listProcs, &lv);
        const std::wstring pidText = std::to_wstring(o.pid);
        std::wstring descCol = o.desc.empty() ? L"—" : o.desc;
        if (!o.via.empty()) descCol += T(Str::OwnerChildPrefix) + o.via + T(Str::OwnerChildSuffix);
        const std::wstring handleText = L"×" + std::to_wstring(o.handles);

        int kind = 0;
        if (o.prot) kind = 1;
        else if (o.image) kind = 2;
        else if (!o.via.empty()) kind = 3;
        const wchar_t* status = nullptr;
        switch (kind) {
            case 1: status = T(Str::ProcProtected); break;
            case 2: status = T(Str::ProcMapped); break;
            case 3: status = T(Str::ProcChildLock); break;
            default: status = T(Str::ProcInUse); break;
        }
        g.procKind.push_back(kind);
        g.displayedProcs.push_back(o);

        ListView_SetItemText(g.listProcs, row, 1, const_cast<wchar_t*>(pidText.c_str()));
        ListView_SetItemText(g.listProcs, row, 2, const_cast<wchar_t*>(descCol.c_str()));
        ListView_SetItemText(g.listProcs, row, 3, const_cast<wchar_t*>(handleText.c_str()));
        ListView_SetItemText(g.listProcs, row, 4, const_cast<wchar_t*>(status));
        ++row;
    }

    std::set<DWORD> skippedSet;
    for (const UiItem* it : targets) {
        if (it->state == OccupancyState::Locked || it->state == OccupancyState::LockedByKernel ||
            it->state == OccupancyState::AccessDenied) {
            for (DWORD pid : it->skipped) skippedSet.insert(pid);
        }
    }
    const int skipped = static_cast<int>(skippedSet.size());
    if (skipped > 0) {
        std::wstring text = Tf(Str::ProcSkippedMany, skipped);
        LVITEMW lv{};
        lv.mask = LVIF_TEXT;
        lv.iItem = row;
        lv.pszText = const_cast<wchar_t*>(text.c_str());
        ListView_InsertItem(g.listProcs, &lv);
        g.procKind.push_back(4);
        ListView_SetItemText(g.listProcs, row, 4, const_cast<wchar_t*>(T(Str::ProcUnknown)));
    }
    SendMessageW(g.listProcs, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g.listProcs, nullptr, TRUE);
}

void UpdateButtons() {
    const bool enable = !g.busy;
    for (HWND h : { g.btnAddFile, g.btnAddDir, g.btnUnlock, g.btnDelete, g.btnRename,
                    g.btnMove, g.btnCopy, g.btnRescan, g.btnDeep, g.chkForce }) {
        if (h) EnableWindow(h, enable);
    }
}

std::vector<UiItem*> SelectedItems() {
    std::vector<UiItem*> out;
    int sel = ListView_GetNextItem(g.listFiles, -1, LVNI_SELECTED);
    if (sel < 0) {
        for (auto& it : g.items) out.push_back(&it);
        return out;
    }
    for (int i = sel; i >= 0; i = ListView_GetNextItem(g.listFiles, i, LVNI_SELECTED)) {
        if (static_cast<size_t>(i) < g.items.size()) out.push_back(&g.items[static_cast<size_t>(i)]);
    }
    return out;
}

UiViewHooks MakeViewHooks() {
    return UiViewHooks{
        RefreshFileList,
        RefreshProcessList,
        UpdateButtons,
        SelectedItems,
    };
}

void SetColumnTexts(HWND list, const ColDef* defs, int count) {
    if (!list) return;
    for (int i = 0; i < count; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT;
        c.iSubItem = i;
        c.pszText = const_cast<wchar_t*>(T(defs[i].name));
        ListView_SetColumn(list, i, &c);
    }
}

void ApplyLanguage(HWND hwnd) {
    struct BtnText { HWND h; Str id; };
    const BtnText texts[] = {
        { g.btnAddFile, Str::BtnAddFile },     { g.btnAddDir, Str::BtnAddFolder },
        { g.btnDeep, Str::BtnAdminScan },      { g.chkForce, Str::BtnForce },
        { g.btnUnlock, Str::BtnUnlock },       { g.btnDelete, Str::BtnUnlockDelete },
        { g.btnRename, Str::BtnUnlockRename }, { g.btnMove, Str::BtnUnlockMove },
        { g.btnCopy, Str::BtnUnlockCopy },     { g.btnRescan, Str::BtnRescan },
        { g.btnMin, Str::BtnMinimize },        { g.btnMax, Str::BtnMaximize },
        { g.btnClose, Str::BtnClose },         { g.btnSettings, Str::BtnSettings },
    };
    for (const auto& t : texts) {
        if (t.h) SetWindowTextW(t.h, T(t.id));
    }

    SetColumnTexts(g.listFiles, kFileCols, kFileColumns);
    SetColumnTexts(g.listProcs, kProcCols, kProcColumns);

    if (g.hint) SetWindowTextW(g.hint, T(Str::HintDrop));

    g.bannerVisible = g.failClosed || g.elevated;
    if (g.failClosed) g.bannerText = T(Str::BannerFailClosed);
    else if (g.elevated) g.bannerText = T(Str::BannerElevated);

    if (!g.busy) SetStatus(g, IdleStatusText());

    RefreshFileList();
    RefreshProcessList();
    LayoutMainWindow(g, hwnd);
    if (hwnd) InvalidateRect(hwnd, nullptr, TRUE);
}

void ApplyThemeChange() {
    if (!g.hwnd) return;
    theme::Refresh(g.hwnd);
    ApplyThemeToControls(g);
    LayoutMainWindow(g, g.hwnd);
    RedrawWindow(g.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    RefreshSettingsDialogTheme();
    theme::ReleaseOldFonts();
}

void LocatePathInExplorer(const std::wstring& path) {
    if (path.empty()) return;
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr))) {
        SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        CoTaskMemFree(pidl);
    }
}

void LocateProcessInExplorer(const UiOwner& ow) {
    LocatePathInExplorer(ow.fullPath);
}

void CopyTextToClipboard(HWND hwnd, const std::wstring& text) {
    if (text.empty() || !OpenClipboard(hwnd)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void* dst = GlobalLock(mem);
        if (dst) {
            memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

void HandleProcessContextMenu(HWND hwnd, POINT screenPt) {
    if (!g.listProcs) return;
    int row = -1;
    if (screenPt.x == -1 && screenPt.y == -1) {
        row = ListView_GetNextItem(g.listProcs, -1, LVNI_SELECTED);
        if (row < 0) row = ListView_GetNextItem(g.listProcs, -1, LVNI_FOCUSED);
        if (row < 0 || static_cast<size_t>(row) >= g.displayedProcs.size()) return;
        RECT rc{};
        if (ListView_GetItemRect(g.listProcs, row, &rc, LVIR_BOUNDS)) {
            screenPt.x = rc.left + theme::Scale(20);
            screenPt.y = rc.bottom;
            ClientToScreen(g.listProcs, &screenPt);
        }
    } else {
        POINT clientPt = screenPt;
        ScreenToClient(g.listProcs, &clientPt);
        LVHITTESTINFO hti{};
        hti.pt = clientPt;
        row = ListView_HitTest(g.listProcs, &hti);
        if (row < 0 || static_cast<size_t>(row) >= g.displayedProcs.size()) return;
        // 右键未选中行时同步切换选区，符合系统列表交互直觉
        if ((ListView_GetItemState(g.listProcs, row, LVIS_SELECTED) & LVIS_SELECTED) == 0) {
            ListView_SetItemState(g.listProcs, -1, 0, LVIS_SELECTED);
            ListView_SetItemState(g.listProcs, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
    }

    const UiOwner ow = g.displayedProcs[static_cast<size_t>(row)];
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool hasPath = !ow.fullPath.empty();
    const bool canKill = !g.busy && !g.failClosed && ow.pid != 0 && ow.pid != 4 &&
                         ow.pid != GetCurrentProcessId() && !ow.prot &&
                         !LockBreaker::IsHardDenyProcessName(ow.name);

    AppendMenuW(menu, MF_STRING | (hasPath ? MF_ENABLED : MF_GRAYED), ID_PROC_LOCATE, T(Str::MenuLocateProc));
    AppendMenuW(menu, MF_STRING | (hasPath ? MF_ENABLED : MF_GRAYED), ID_PROC_COPY_PATH, T(Str::MenuCopyPath));
    AppendMenuW(menu, MF_STRING | (ow.pid != 0 ? MF_ENABLED : MF_GRAYED), ID_PROC_COPY_PID, T(Str::MenuCopyPid));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (canKill ? MF_ENABLED : MF_GRAYED), ID_PROC_KILL, T(Str::MenuKillProc));

    const UINT cmd = static_cast<UINT>(
        TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr));
    DestroyMenu(menu);

    switch (cmd) {
        case ID_PROC_LOCATE:
            LocateProcessInExplorer(ow);
            break;
        case ID_PROC_COPY_PATH:
            CopyTextToClipboard(hwnd, ow.fullPath);
            break;
        case ID_PROC_COPY_PID:
            CopyTextToClipboard(hwnd, std::to_wstring(ow.pid));
            break;
        case ID_PROC_KILL: {
            std::vector<std::wstring> related;
            for (const auto* it : SelectedItems()) {
                if (!it) continue;
                for (const auto& o : it->owners) {
                    if (o.pid == ow.pid) {
                        related.push_back(it->path);
                        break;
                    }
                }
            }
            StartKillProcess(g, MakeViewHooks(), ow, related);
            break;
        }
        default:
            break;
    }
}

void RemoveSelectedFiles() {
    if (g.busy || !g.listFiles) return;
    std::set<uint64_t> toRemove;
    for (int i = ListView_GetNextItem(g.listFiles, -1, LVNI_SELECTED); i >= 0;
         i = ListView_GetNextItem(g.listFiles, i, LVNI_SELECTED)) {
        if (static_cast<size_t>(i) < g.items.size()) {
            toRemove.insert(g.items[static_cast<size_t>(i)].id);
        }
    }
    if (toRemove.empty()) return;
    std::vector<UiItem> kept;
    kept.reserve(g.items.size());
    for (auto& it : g.items) {
        if (!toRemove.count(it.id)) kept.push_back(std::move(it));
    }
    g.items = std::move(kept);
    RefreshFileList();
    RefreshProcessList();
    if (g.items.empty()) SetStatus(g, IdleStatusText());
}

void ClearAllFiles() {
    if (g.busy || g.items.empty()) return;
    g.items.clear();
    RefreshFileList();
    RefreshProcessList();
    SetStatus(g, IdleStatusText());
}

void HandleFileContextMenu(HWND hwnd, POINT screenPt) {
    if (!g.listFiles) return;
    int row = -1;
    if (screenPt.x == -1 && screenPt.y == -1) {
        row = ListView_GetNextItem(g.listFiles, -1, LVNI_SELECTED);
        if (row < 0) row = ListView_GetNextItem(g.listFiles, -1, LVNI_FOCUSED);
        RECT rc{};
        if (row >= 0 && ListView_GetItemRect(g.listFiles, row, &rc, LVIR_BOUNDS)) {
            screenPt.x = rc.left + theme::Scale(20);
            screenPt.y = rc.bottom;
            ClientToScreen(g.listFiles, &screenPt);
        } else {
            GetWindowRect(g.listFiles, &rc);
            screenPt.x = rc.left + theme::Scale(20);
            screenPt.y = rc.top + theme::Scale(36);
        }
    } else {
        POINT clientPt = screenPt;
        ScreenToClient(g.listFiles, &clientPt);
        LVHITTESTINFO hti{};
        hti.pt = clientPt;
        row = ListView_HitTest(g.listFiles, &hti);
        if (row >= 0 && static_cast<size_t>(row) < g.items.size()) {
            if ((ListView_GetItemState(g.listFiles, row, LVIS_SELECTED) & LVIS_SELECTED) == 0) {
                ListView_SetItemState(g.listFiles, -1, 0, LVIS_SELECTED);
                ListView_SetItemState(g.listFiles, row, LVIS_SELECTED | LVIS_FOCUSED,
                                      LVIS_SELECTED | LVIS_FOCUSED);
            }
        }
    }

    std::vector<const UiItem*> selItems;
    for (int i = ListView_GetNextItem(g.listFiles, -1, LVNI_SELECTED); i >= 0;
         i = ListView_GetNextItem(g.listFiles, i, LVNI_SELECTED)) {
        if (static_cast<size_t>(i) < g.items.size()) {
            selItems.push_back(&g.items[static_cast<size_t>(i)]);
        }
    }
    const UiItem* focusItem =
        (row >= 0 && static_cast<size_t>(row) < g.items.size())
            ? &g.items[static_cast<size_t>(row)]
            : (!selItems.empty() ? selItems.front() : nullptr);

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool hasFocus = focusItem != nullptr && !focusItem->path.empty();
    const bool hasSel = !selItems.empty();
    const bool hasAny = !g.items.empty();

    AppendMenuW(menu, MF_STRING | (hasFocus ? MF_ENABLED : MF_GRAYED), ID_FILE_LOCATE, T(Str::MenuLocateFile));
    AppendMenuW(menu, MF_STRING | (hasSel ? MF_ENABLED : MF_GRAYED), ID_FILE_COPY_PATH, T(Str::MenuCopyFilePath));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | ((!g.busy && hasSel) ? MF_ENABLED : MF_GRAYED), ID_FILE_REMOVE,
                T(Str::MenuRemoveFromList));
    AppendMenuW(menu, MF_STRING | ((!g.busy && hasAny) ? MF_ENABLED : MF_GRAYED), ID_FILE_CLEAR,
                T(Str::MenuClearList));

    const UINT cmd = static_cast<UINT>(
        TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr));
    DestroyMenu(menu);

    switch (cmd) {
        case ID_FILE_LOCATE:
            if (focusItem) LocatePathInExplorer(focusItem->path);
            break;
        case ID_FILE_COPY_PATH: {
            std::wstring joined;
            for (size_t i = 0; i < selItems.size(); ++i) {
                if (i) joined += L"\r\n";
                joined += selItems[i]->path;
            }
            CopyTextToClipboard(hwnd, joined);
            break;
        }
        case ID_FILE_REMOVE:
            RemoveSelectedFiles();
            break;
        case ID_FILE_CLEAR:
            ClearAllFiles();
            break;
        default:
            break;
    }
}

bool ValidateOperableTargetsOrNotify(HWND hwnd, IpcOp op) {
    auto sel = SelectedItems();
    std::vector<const UiItem*> deniedItems;
    for (auto* it : sel) {
        if (!it) continue;
        if (it->verdict == Verdict::Deny) { deniedItems.push_back(it); continue; }
        if (it->state == OccupancyState::NotFound) continue;
        return true;
    }
    if (!deniedItems.empty()) {
        ShowDeniedTargetsDialog(hwnd, op, deniedItems);
    } else {
        MessageBoxW(hwnd, T(Str::DlgNoTargets), L"Unlocker", MB_ICONINFORMATION | MB_OK);
    }
    return false;
}

void ShowDeniedDialog(const UiItem& it) {
    std::wstring text = it.rule.empty() ? T(Str::DlgDeniedTitle)
                                        : (it.rule + T(Str::DlgDeniedSuffix));
    text += L"\n";
    text += it.canonical.empty() ? it.path : it.canonical;
    text += L"\n\n";
    text += it.reason;
    text += T(Str::DlgDeniedFooter);
    MessageBoxW(g.hwnd, text.c_str(), L"Unlocker", MB_ICONWARNING | MB_OK);
}

void CreateControls(HWND hwnd) {
    const HINSTANCE inst = g.inst;

    auto makeButton = [&](const wchar_t* text, int id, bool tabstop) {
        HWND h = CreateWindowExW(0, L"BUTTON", text,
                                 WS_CHILD | WS_VISIBLE | (tabstop ? WS_TABSTOP : 0) | BS_OWNERDRAW,
                                 0, 0, 10, 10, hwnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
        SubclassOwnerButton(h, g);
        return h;
    };

    g.btnAddFile  = makeButton(L"", ID_ADD_FILE, true);
    g.btnAddDir   = makeButton(L"", ID_ADD_DIR, true);
    g.btnDeep     = makeButton(L"", ID_DEEP_SCAN, true);
    g.chkForce    = makeButton(L"", ID_FORCE, true);
    g.btnSettings = makeButton(L"", ID_SETTINGS, true);

    g.btnMin   = makeButton(L"", ID_MINIMIZE, false);
    g.btnMax   = makeButton(L"", ID_MAXIMIZE, false);
    g.btnClose = makeButton(L"", ID_CLOSE, false);

    const DWORD lvStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS |
                          LVS_OWNERDRAWFIXED;

    g.listFiles = CreateWindowExW(0, WC_LISTVIEWW, L"", lvStyle, 0, 0, 10, 10, hwnd, nullptr, inst, nullptr);
    ListView_SetExtendedListViewStyle(g.listFiles, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    for (int i = 0; i < kFileColumns; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        c.pszText = const_cast<wchar_t*>(T(kFileCols[i].name));
        c.cx = theme::Scale(kFileCols[i].width);
        c.iSubItem = i;
        ListView_InsertColumn(g.listFiles, i, &c);
    }

    g.listProcs = CreateWindowExW(0, WC_LISTVIEWW, L"", lvStyle, 0, 0, 10, 10, hwnd, nullptr, inst, nullptr);
    ListView_SetExtendedListViewStyle(g.listProcs, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    for (int i = 0; i < kProcColumns; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        c.pszText = const_cast<wchar_t*>(T(kProcCols[i].name));
        c.cx = theme::Scale(kProcCols[i].width);
        c.iSubItem = i;
        ListView_InsertColumn(g.listProcs, i, &c);
    }

    g.hdrFiles = reinterpret_cast<HWND>(SendMessageW(g.listFiles, LVM_GETHEADER, 0, 0));
    g.hdrProcs = reinterpret_cast<HWND>(SendMessageW(g.listProcs, LVM_GETHEADER, 0, 0));

    g.hintIcon = CreateWindowExW(0, L"STATIC", L"\xE8B7", WS_CHILD | WS_VISIBLE | SS_CENTER,
                                 0, 0, 10, 10, hwnd, nullptr, inst, nullptr);
    g.hint = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_CENTER, 0, 0, 10, 10,
                             hwnd, nullptr, inst, nullptr);

    g.btnUnlock = makeButton(L"", ID_UNLOCK, true);
    g.btnDelete = makeButton(L"", ID_DELETE, true);
    g.btnRename = makeButton(L"", ID_RENAME, true);
    g.btnMove   = makeButton(L"", ID_MOVE, true);
    g.btnCopy   = makeButton(L"", ID_COPY, true);
    g.btnRescan = makeButton(L"", ID_RESCAN, true);

    ApplyThemeToControls(g);
    ApplyLanguage(hwnd);

    DragAcceptFiles(hwnd, TRUE);
    StartUiPipeListener(hwnd);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            g.hwnd.store(hwnd, std::memory_order_release);
            g.elevated = IsUiElevated();
            if (g.elevated) PatchDropForElevatedUi(hwnd);
            theme::Init(hwnd);
            CreateControls(hwnd);
            theme::ReleaseOldFonts();
            LayoutMainWindow(g, hwnd);
            UpdateButtons();
            SetStatus(g, IdleStatusText());
            return 0;

        case WM_NCCALCSIZE: {
            if (wParam != TRUE) break;
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            WINDOWPLACEMENT wp{};
            wp.length = sizeof(wp);
            if (GetWindowPlacement(hwnd, &wp) && wp.showCmd == SW_SHOWMAXIMIZED) {
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                    params->rgrc[0] = mi.rcWork;
                }
            }
            return 0;
        }

        case WM_NCHITTEST: {
            const LRESULT hit = DefWindowProcW(hwnd, msg, wParam, lParam);
            if (hit != HTCLIENT) return hit;
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            if (!IsZoomed(hwnd) && pt.y >= 0 && pt.y < theme::Scale(5)) return HTTOP;
            if (pt.y >= 0 && pt.y < theme::Scale(32) && pt.x >= 0 && pt.x < g.titleRc.right) {
                return HTCAPTION;
            }
            return HTCLIENT;
        }

        case WM_NCACTIVATE:
            if (g.hwnd) InvalidateRect(hwnd, &g.titleRc, FALSE);
            return TRUE;

        case WM_ACTIVATE:
            if (g.hwnd) InvalidateRect(hwnd, &g.titleRc, FALSE);
            break;

        case WM_GETMINMAXINFO: {
            DefWindowProcW(hwnd, msg, wParam, lParam);
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = theme::Scale(720);
            mmi->ptMinTrackSize.y = theme::Scale(520);
            return 0;
        }

        case WM_SIZE:
            LayoutMainWindow(g, hwnd);
            if (g.btnMax) {
                SetWindowTextW(g.btnMax, wParam == SIZE_MAXIMIZED ? T(Str::BtnRestore) : T(Str::BtnMaximize));
                InvalidateRect(g.btnMax, nullptr, FALSE);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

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
            PaintTitleBar(g, dc);
            PaintBanner(g, dc);
            PaintCards(g, dc);
            PaintStatus(g, dc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            if (!dis) return FALSE;
            if (dis->CtlType == ODT_BUTTON) {
                DrawOwnerButton(g, dis);
                return TRUE;
            }
            if (dis->CtlType == ODT_LISTVIEW) {
                if (dis->hwndItem == g.listFiles) DrawFileRow(g, dis);
                else DrawProcRow(g, dis);
                return TRUE;
            }
            return FALSE;
        }

        case WM_MEASUREITEM: {
            auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
            if (mis && mis->CtlType == ODT_LISTVIEW) {
                mis->itemHeight = theme::Scale(32);
                return TRUE;
            }
            return FALSE;
        }

        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, theme::Color(theme::Token::TextTertiary));
            SetBkColor(dc, theme::Color(theme::Token::CardBg));
            return reinterpret_cast<LRESULT>(theme::Brush(theme::Token::CardBg));
        }

        case WM_DPICHANGED: {
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            ApplyThemeChange();
            return 0;
        }

        case WM_SETTINGCHANGE: {
            const wchar_t* area = reinterpret_cast<const wchar_t*>(lParam);
            if (area && (wcscmp(area, L"ImmersiveColorSet") == 0 ||
                         wcscmp(area, L"WindowMetrics") == 0)) {
                ApplyThemeChange();
            }
            return 0;
        }

        case WM_DEVICECHANGE:
            if (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE) {
                PathResolver::RefreshDeviceMap();
            }
            return 0;

        case WM_DROPFILES: {
            HDROP hdrop = reinterpret_cast<HDROP>(wParam);
            const UINT n = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> paths;
            for (UINT i = 0; i < n; ++i) {
                const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
                std::wstring p(len + 1, L'\0');
                DragQueryFileW(hdrop, i, p.data(), len + 1);
                p.resize(len);
                paths.push_back(p);
            }
            DragFinish(hdrop);
            AddPaths(g, MakeViewHooks(), paths);
            return 0;
        }

        case WM_APP_SHELL_PATHS: {
            auto* paths = reinterpret_cast<std::vector<std::wstring>*>(lParam);
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
            if (paths) {
                if (!paths->empty()) {
                    // Explorer 右键多选会瞬时发来多条独立消息：用 90ms 防抖合并成一次 AddPaths/ScanBatch，
                    // 避免并发拉起数十个全系统句柄扫描线程。
                    g.pendingShellPaths.insert(g.pendingShellPaths.end(), paths->begin(), paths->end());
                    if (g.pendingShellPaths.size() >= 100) {
                        KillTimer(hwnd, kTimerShellBatch);
                        std::vector<std::wstring> batch = std::move(g.pendingShellPaths);
                        g.pendingShellPaths.clear();
                        AddPaths(g, MakeViewHooks(), batch);
                    } else {
                        SetTimer(hwnd, kTimerShellBatch, 90, nullptr);
                    }
                }
                delete paths;
            }
            return 0;
        }

        case WM_TIMER: {
            if (wParam == kTimerShellBatch) {
                KillTimer(hwnd, kTimerShellBatch);
                if (!g.pendingShellPaths.empty()) {
                    std::vector<std::wstring> batch = std::move(g.pendingShellPaths);
                    g.pendingShellPaths.clear();
                    AddPaths(g, MakeViewHooks(), batch);
                }
                return 0;
            }
            break;
        }

        case WM_APP_STATUS: {
            std::unique_ptr<StatusMsg> m(reinterpret_cast<StatusMsg*>(lParam));
            if (m && !m->text.empty()) SetStatus(g, m->text);
            return 0;
        }

        case WM_APP_SCAN_DONE: {
            g.busy = false;
            bool clearedAny = false;
            for (auto& it : g.items) {
                if (it.scanning) {
                    it.scanning = false;
                    clearedAny = true;
                }
            }
            if (clearedAny) RefreshFileList();
            UpdateButtons();
            return 0;
        }

        case WM_APP_SCAN_ITEM: {
            std::unique_ptr<ScanMsg> m(reinterpret_cast<ScanMsg*>(lParam));
            if (!m) return 0;
            const int idx = FindItemIndex(g, m->id);
            if (idx < 0) return 0;
            UiItem& target = g.items[static_cast<size_t>(idx)];
            // 丢弃已过期的旧扫描结果，避免普通权限浅扫晚到覆盖管理员深扫
            if (m->gen != 0 && m->gen < target.scanGen) return 0;
            if (m->remove) {
                g.items.erase(g.items.begin() + idx);
                RefreshFileList();
            } else {
                UiItem merged = m->item;
                merged.path = target.path;
                merged.scanGen = target.scanGen;
                if (m->updatePolicy) {
                    if (merged.canonical.empty()) merged.canonical = target.canonical;
                } else {
                    merged.canonical = target.canonical.empty() ? m->item.canonical : target.canonical;
                    merged.verdict = target.verdict;
                    merged.rule = target.rule;
                    merged.reason = target.reason;
                }
                target = std::move(merged);
                UpdateFileRow(idx);
            }
            RefreshProcessList();
            return 0;
        }

        case WM_APP_OP_DONE: {
            std::unique_ptr<OpDone> done(reinterpret_cast<OpDone*>(lParam));
            if (!done) return 0;
            if (wParam == 2) {
                g.busy = false;
                std::vector<std::pair<uint64_t, std::wstring>> needLocalFallback;
                const uint64_t fallbackGen = g.nextScanGen++;
                for (auto& it : g.items) {
                    it.scanning = false;
                    if (!it.scanned && it.verdict != Verdict::Deny) {
                        it.scanning = true;
                        it.scanGen = fallbackGen;
                        needLocalFallback.emplace_back(it.id, it.path);
                    }
                }
                RefreshFileList();
                RefreshProcessList();
                UpdateButtons();
                SetStatus(g, done->summary);

                const bool cancelled =
                    done->summary.find(T(Str::ErrElevationCancelled)) != std::wstring::npos ||
                    done->summary.find(L"已取消提权") != std::wstring::npos;
                if (cancelled) {
                    MessageBoxW(hwnd, T(Str::DlgElevationCancelled), L"Unlocker",
                                MB_ICONINFORMATION | MB_OK);
                } else {
                    MessageBoxW(hwnd, done->summary.c_str(), L"Unlocker", MB_ICONWARNING | MB_OK);
                }
                if (!needLocalFallback.empty()) {
                    StartLocalScan(g, needLocalFallback, fallbackGen);
                }
                return 0;
            }
            ApplyOpResult(g, MakeViewHooks(), *done);
            return 0;
        }

        case WM_NOTIFY: {
            auto* hdr = reinterpret_cast<NMHDR*>(lParam);
            if (!hdr) return 0;

            if (hdr->code == NM_CUSTOMDRAW && (hdr->hwndFrom == g.listFiles || hdr->hwndFrom == g.listProcs)) {
                auto* cd = reinterpret_cast<LPNMCUSTOMDRAW>(lParam);
                if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYPOSTPAINT;
                if (cd->dwDrawStage == CDDS_POSTPAINT) {
                    FillListTail(hdr->hwndFrom, cd->hdc);
                    return CDRF_DODEFAULT;
                }
                return CDRF_DODEFAULT;
            }

            if (hdr->hwndFrom == g.listFiles && hdr->code == LVN_ITEMCHANGED) {
                auto* lv = reinterpret_cast<NMLISTVIEW*>(lParam);
                if ((lv->uChanged & LVIF_STATE) &&
                    ((lv->uNewState ^ lv->uOldState) & LVIS_SELECTED)) {
                    RefreshProcessList();
                }
                return 0;
            }
            if (hdr->hwndFrom == g.listFiles && hdr->code == LVN_KEYDOWN) {
                auto* kd = reinterpret_cast<NMLVKEYDOWN*>(lParam);
                if (kd->wVKey == VK_DELETE && !g.busy) {
                    RemoveSelectedFiles();
                    return 0;
                }
                if (kd->wVKey == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    ListView_SetItemState(g.listFiles, -1, LVIS_SELECTED, LVIS_SELECTED);
                    RefreshProcessList();
                    return 0;
                }
                return 0;
            }
            if (hdr->hwndFrom == g.listFiles && hdr->code == NM_DBLCLK) {
                auto* nv = reinterpret_cast<NMITEMACTIVATE*>(lParam);
                if (nv->iItem >= 0 && static_cast<size_t>(nv->iItem) < g.items.size()) {
                    const auto& it = g.items[static_cast<size_t>(nv->iItem)];
                    if (it.verdict == Verdict::Deny) ShowDeniedDialog(it);
                }
                return 0;
            }
            if (hdr->hwndFrom == g.listProcs && hdr->code == NM_DBLCLK) {
                auto* nv = reinterpret_cast<NMITEMACTIVATE*>(lParam);
                if (nv->iItem >= 0 && static_cast<size_t>(nv->iItem) < g.displayedProcs.size()) {
                    LocateProcessInExplorer(g.displayedProcs[static_cast<size_t>(nv->iItem)]);
                }
                return 0;
            }
            return 0;
        }

        case WM_CONTEXTMENU: {
            if (reinterpret_cast<HWND>(wParam) == g.listFiles) {
                POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                HandleFileContextMenu(hwnd, pt);
                return 0;
            }
            if (reinterpret_cast<HWND>(wParam) == g.listProcs) {
                POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                HandleProcessContextMenu(hwnd, pt);
                return 0;
            }
            break;
        }

        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            auto view = MakeViewHooks();
            switch (id) {
                case ID_ADD_FILE: {
                    auto files = PickFiles(hwnd);
                    if (!files.empty()) AddPaths(g, view, files);
                    return 0;
                }
                case ID_ADD_DIR: {
                    auto dirs = PickFolders(hwnd);
                    if (!dirs.empty()) AddPaths(g, view, dirs);
                    return 0;
                }
                case ID_DEEP_SCAN: {
                    if (g.busy) return 0;
                    const uint64_t gen = g.nextScanGen++;
                    std::vector<std::pair<uint64_t, std::wstring>> targets;
                    for (auto& it : g.items) {
                        if (it.verdict == Verdict::Deny) continue;
                        it.scanGen = gen;
                        it.scanning = true;
                        targets.emplace_back(it.id, it.path);
                    }
                    if (targets.empty()) {
                        MessageBoxW(hwnd, T(Str::DlgNothingToScan), L"Unlocker", MB_ICONINFORMATION | MB_OK);
                        return 0;
                    }
                    RefreshFileList();
                    g.busy = true;
                    UpdateButtons();
                    StartDeepScan(g, targets, gen);
                    return 0;
                }
                case ID_FORCE:
                    g.forceOn = !g.forceOn;
                    InvalidateRect(g.chkForce, nullptr, FALSE);
                    return 0;
                case ID_UNLOCK: StartOp(g, view, IpcOp::Unlock, L""); return 0;
                case ID_DELETE: StartOp(g, view, IpcOp::Delete, L""); return 0;
                case ID_RENAME: {
                    if (g.busy) return 0;
                    auto sel = SelectedItems();
                    UiItem* target = nullptr;
                    std::vector<const UiItem*> deniedItems;
                    for (auto* it : sel) {
                        if (!it) continue;
                        if (it->verdict == Verdict::Deny) { deniedItems.push_back(it); continue; }
                        if (it->state == OccupancyState::NotFound) continue;
                        target = it;
                        break;
                    }
                    if (!target) {
                        if (!deniedItems.empty()) {
                            ShowDeniedTargetsDialog(hwnd, IpcOp::Rename, deniedItems);
                        } else {
                            MessageBoxW(hwnd, T(Str::DlgNoTargets), L"Unlocker", MB_ICONINFORMATION | MB_OK);
                        }
                        return 0;
                    }
                    const std::wstring targetPath = target->path;
                    const std::wstring newName = PickNewName(hwnd, targetPath);
                    if (newName.empty()) return 0;
                    StartOpForPaths(g, view, IpcOp::Rename, newName, { targetPath });
                    return 0;
                }
                case ID_MOVE: {
                    if (g.busy) return 0;
                    if (!ValidateOperableTargetsOrNotify(hwnd, IpcOp::Move)) return 0;
                    auto dirs = PickFolders(hwnd);
                    if (!dirs.empty()) StartOp(g, view, IpcOp::Move, dirs.front());
                    return 0;
                }
                case ID_COPY: {
                    if (g.busy) return 0;
                    if (!ValidateOperableTargetsOrNotify(hwnd, IpcOp::Copy)) return 0;
                    auto dirs = PickFolders(hwnd);
                    if (!dirs.empty()) StartOp(g, view, IpcOp::Copy, dirs.front());
                    return 0;
                }
                case ID_RESCAN:
                    if (g.busy) return 0;
                    RescanAll(g, view);
                    return 0;
                case ID_SETTINGS:
                    OpenSettingsDialog(g, hwnd, SettingsCallbacks{
                        ApplyThemeChange,
                        [hwnd]() { ApplyLanguage(hwnd); }
                    });
                    return 0;
                case ID_MINIMIZE:
                    SendMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
                    return 0;
                case ID_MAXIMIZE:
                    SendMessageW(hwnd, WM_SYSCOMMAND, IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
                    return 0;
                case ID_CLOSE:
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    return 0;
                default:
                    return 0;
            }
        }

        case WM_CLOSE: {
            if (g.busy) {
                if (MessageBoxW(hwnd, T(Str::DlgBusyQuit), L"Unlocker",
                                MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
                    return 0;
                }
            }
            g.shuttingDown.store(true, std::memory_order_release);
            g.worker.CancelActiveIo();
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY:
            KillTimer(hwnd, kTimerShellBatch);
            g.pendingShellPaths.clear();
            g.hwnd.store(nullptr, std::memory_order_release);
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int GuiMain(HINSTANCE inst, const std::vector<std::wstring>& initialPaths, int nCmdShow) {
    g.inst = inst;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    LoadLangPreference();
    theme::InitProcess();

    LogInit(L"Unlocker");
    if (IsUiElevated()) {
        EnableWorkerPrivileges();
    }
    PathResolver::Init();
    std::wstring perr;
    if (!PolicyGuard::Init(&perr) || PolicyGuard::FailClosed()) {
        g.failClosed = true;
        LogE(L"规则表自检失败，界面进入保护模式：" + perr);
    }
    HandleScanner::Init(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = inst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"UnlockerMainWindow";
    wc.hIcon         = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                     GetSystemMetrics(SM_CXICON),
                                                     GetSystemMetrics(SM_CYICON), 0));
    wc.hIconSm       = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                     GetSystemMetrics(SM_CXSMICON),
                                                     GetSystemMetrics(SM_CYSMICON), 0));
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Unlocker",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                CW_USEDEFAULT, CW_USEDEFAULT, 980, 640,
                                nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;

    SetWindowPos(hwnd, nullptr, 0, 0, theme::Scale(980), theme::Scale(640),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (wc.hIcon) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    if (wc.hIconSm) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    if (!initialPaths.empty()) AddPaths(g, MakeViewHooks(), initialPaths);

    if (shell::KeyExists()) {
        if (!shell::IsInstalled()) shell::Install();
        if (!shell::PromptAnswered()) shell::MarkPromptAnswered();
    } else if (!shell::PromptAnswered()) {
        ShowShellMenuPrompt(g, hwnd);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        HWND promptWnd = ShellPromptHandle();
        if (promptWnd && (msg.hwnd == promptWnd || IsChild(promptWnd, msg.hwnd)) &&
            IsDialogMessageW(promptWnd, &msg)) {
            continue;
        }
        HWND settingsWnd = SettingsDialogHandle();
        if (settingsWnd && (msg.hwnd == settingsWnd || IsChild(settingsWnd, msg.hwnd)) &&
            IsDialogMessageW(settingsWnd, &msg)) {
            continue;
        }
        if (g.hwnd && IsDialogMessageW(g.hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ShutdownController(g);
    theme::Shutdown();
    CoUninitialize();
    return 0;
}

}  // namespace ul
