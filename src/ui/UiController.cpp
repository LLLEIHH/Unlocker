#include "ui/UiController.h"

#include <shlobj.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/ErrorMap.h"
#include "common/Lang.h"
#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/FileOps.h"
#include "core/HandleScanner.h"
#include "core/LockBreaker.h"
#include "core/PathResolver.h"
#include "core/PolicyGuard.h"
#include "ipc/Json.h"
#include "ui/UiIpc.h"

namespace ul::ui {
namespace {

std::wstring ResolveShortcut(const std::wstring& lnkPath, bool* ok) {
    if (ok) *ok = false;
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) || !link) {
        return {};
    }
    IPersistFile* file = nullptr;
    std::wstring target;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))) && file) {
        if (SUCCEEDED(file->Load(lnkPath.c_str(), STGM_READ)) && SUCCEEDED(link->Resolve(nullptr, SLR_NO_UI))) {
            wchar_t buf[MAX_PATH * 4]{};
            if (SUCCEEDED(link->GetPath(buf, ARRAYSIZE(buf), nullptr, 0)) && buf[0]) {
                target = buf;
                if (ok) *ok = true;
            }
        }
        file->Release();
    }
    link->Release();
    return target;
}

void PostScanItem(UiApp& app, uint64_t id, uint64_t gen, const UiItem& item, bool remove,
                  bool updatePolicy = false) {
    PostOwned(app, WM_APP_SCAN_ITEM, 0, new ScanMsg{ id, gen, item, remove, updatePolicy });
}

UiItem MakeUiItem(UiApp& app, const std::wstring& path, const PolicyResult& pol) {
    UiItem it;
    it.id = app.nextId++;
    it.path = path;
    it.canonical = pol.canonical;
    it.verdict = pol.verdict;
    it.rule = PolicyGuard::RuleName(pol.ruleId);
    it.reason = pol.reason;
    return it;
}

UiItem ReportToUiItem(uint64_t id, const FileReport& rep) {
    UiItem it;
    it.id = id;
    it.path = rep.path;
    it.canonical = rep.canonical;
    it.state = rep.state;
    it.error = rep.error;
    it.size = rep.size;
    it.dir = rep.directory;
    it.scanned = true;
    it.needElevation = rep.needElevation;
    it.handles = rep.totalFileHandles;
    it.skipped = rep.skippedPids;
    for (const auto& ow : rep.owners) {
        const std::wstring via = RelativeToCanonical(ow.viaPath, rep.canonical);
        UiOwner* existing = nullptr;
        for (auto& uo : it.owners) {
            if (uo.pid == ow.proc.pid) { existing = &uo; break; }
        }
        if (existing) {
            // 与 Protocol.cpp 保持一致：同进程多句柄聚合时优先保留子项路径与映像映射标记
            if (existing->via.empty() && !via.empty()) existing->via = via;
            if (ow.isImageMapping) existing->image = true;
            continue;
        }
        UiOwner uo;
        uo.pid = ow.proc.pid;
        uo.name = ow.proc.name;
        uo.desc = ow.proc.description;
        uo.fullPath = ow.proc.fullPath;
        uo.handles = ow.proc.handleCount;
        uo.prot = ow.proc.protectedProc;
        uo.image = ow.isImageMapping;
        uo.via = via;
        it.owners.push_back(std::move(uo));
    }
    return it;
}

}  // namespace

void ReapScanThreads(UiApp& app) {
    auto it = app.scanThreads.begin();
    while (it != app.scanThreads.end()) {
        if (it->done && it->done->load(std::memory_order_acquire)) {
            if (it->th.joinable()) it->th.join();
            it = app.scanThreads.erase(it);
        } else {
            ++it;
        }
    }
}

void StartLocalScan(UiApp& app, const std::vector<std::pair<uint64_t, std::wstring>>& targets,
                    uint64_t gen) {
    if (targets.empty()) return;
    ReapScanThreads(app);
    const bool elevated = app.elevated;
    auto doneFlag = std::make_shared<std::atomic<bool>>(false);
    auto t = std::thread([&app, targets, gen, elevated, doneFlag] {
        std::vector<std::wstring> rawPaths;
        rawPaths.reserve(targets.size());
        for (const auto& kv : targets) rawPaths.push_back(kv.second);

        auto reports = HandleScanner::ScanBatch(rawPaths, ScanOptions{ elevated, true },
                                                nullptr, &app.shuttingDown);
        for (size_t i = 0; i < targets.size() && i < reports.size(); ++i) {
            if (app.shuttingDown.load(std::memory_order_acquire)) break;
            UiItem it = ReportToUiItem(targets[i].first, reports[i]);
            PostScanItem(app, targets[i].first, gen, it, reports[i].state == OccupancyState::NotFound);
        }
        PostStatus(app, T(Str::StatusScanDone));
        doneFlag->store(true, std::memory_order_release);
    });
    app.scanThreads.push_back({ std::move(t), std::move(doneFlag) });
}

void StartDeepScan(UiApp& app, const std::vector<std::pair<uint64_t, std::wstring>>& targets,
                   uint64_t gen, bool allowSpawn) {
    if (targets.empty()) return;
    ReapScanThreads(app);
    const bool alreadyElevated = app.elevated;
    PostStatus(app, (alreadyElevated || !allowSpawn) ? T(Str::StatusScanning) : T(Str::StatusDeepRequest));

    auto doneFlag = std::make_shared<std::atomic<bool>>(false);
    auto t = std::thread([&app, targets, gen, alreadyElevated, allowSpawn, doneFlag] {
        auto runLocalFallback = [&](bool elevatedMode) {
            std::vector<std::wstring> rawPaths;
            rawPaths.reserve(targets.size());
            for (const auto& kv : targets) rawPaths.push_back(kv.second);
            auto reports = HandleScanner::ScanBatch(
                rawPaths, ScanOptions{ elevatedMode, true },
                [&app](const std::wstring&, int cur, int tot) {
                    if (tot > 0) PostStatus(app, Tf(Str::StatusDeepProgress, cur, tot));
                },
                &app.shuttingDown);
            for (size_t i = 0; i < targets.size() && i < reports.size(); ++i) {
                if (app.shuttingDown.load(std::memory_order_acquire)) break;
                UiItem it = ReportToUiItem(targets[i].first, reports[i]);
                PolicyResult pol = PolicyGuard::Evaluate(targets[i].second);
                it.verdict = pol.verdict;
                it.rule = PolicyGuard::RuleName(pol.ruleId);
                it.reason = pol.reason;
                if (!pol.canonical.empty()) it.canonical = pol.canonical;
                PostScanItem(app, it.id, gen, it, it.state == OccupancyState::NotFound, true);
            }
            PostStatus(app, elevatedMode ? T(Str::StatusDeepDone) : T(Str::StatusScanDone));
            if (HWND target = app.hwnd.load(std::memory_order_acquire);
                target && !app.shuttingDown.load(std::memory_order_acquire)) {
                PostMessageW(target, WM_APP_SCAN_DONE, 0, 0);
            }
        };

        if (alreadyElevated) {
            runLocalFallback(true);
            doneFlag->store(true, std::memory_order_release);
            return;
        }

        if (app.shuttingDown.load(std::memory_order_acquire)) {
            doneFlag->store(true, std::memory_order_release);
            return;
        }

        std::lock_guard<std::mutex> lk(app.workerMutex);
        std::wstring err;
        if (allowSpawn) {
            if (!app.worker.EnsureStarted(&err)) {
                if (!app.shuttingDown.load(std::memory_order_acquire)) {
                    PostStatus(app, err);
                    PostOwned(app, WM_APP_OP_DONE, 2, new OpDone{ false, kExitNeedElevation, err, L"" });
                }
                doneFlag->store(true, std::memory_order_release);
                return;
            }
        } else if (!app.worker.ReadyAndAlive()) {
            // 仅复用已有 worker 的刷新模式：若 worker 恰好刚退出，静默回落到本地浅扫而不弹 UAC
            runLocalFallback(false);
            doneFlag->store(true, std::memory_order_release);
            return;
        }
        if (app.shuttingDown.load(std::memory_order_acquire)) {
            doneFlag->store(true, std::memory_order_release);
            return;
        }

        IpcRequest req;
        req.op = IpcOp::Scan;
        req.caller = "GUI";
        req.lang = Utf16ToUtf8(LangTag(GetLang()));
        for (const auto& kv : targets) req.items.push_back(kv.second);

        json::Value result;
        bool got = false;
        const bool ok = app.worker.Request(req, [&](const json::Value& v) {
            if (v.GetString("evt") == "progress") {
                PostStatus(app, Tf(Str::StatusDeepProgress, static_cast<int>(v.GetNumber("cur", 0)),
                                   static_cast<int>(v.GetNumber("total", 0))));
                return;
            }
            result = v;
            got = true;
        }, &err, 300000, allowSpawn);

        if (!ok || !got) {
            if (!allowSpawn) {
                runLocalFallback(false);
                doneFlag->store(true, std::memory_order_release);
                return;
            }
            if (!app.shuttingDown.load(std::memory_order_acquire)) {
                PostStatus(app, err.empty() ? T(Str::StatusDeepFailed) : err);
                PostOwned(app, WM_APP_OP_DONE, 2, new OpDone{ false, kExitUnlockFailed, err, L"" });
            }
            doneFlag->store(true, std::memory_order_release);
            return;
        }

        const json::Value* results = result.Find("results");
        if (results && results->type == json::Value::Type::Array) {
            for (size_t i = 0; i < results->arr.size() && i < targets.size(); ++i) {
                const auto& o = results->arr[i];
                UiItem it;
                it.id = targets[i].first;
                it.path = Utf8ToUtf16(o.GetString("path"));
                it.canonical = Utf8ToUtf16(o.GetString("canonical"));
                it.size = static_cast<unsigned long long>(o.GetNumber("size", 0));
                it.dir = o.GetBool("dir");
                it.error = static_cast<DWORD>(o.GetNumber("error", 0));
                it.needElevation = o.GetBool("needElevation");
                it.handles = static_cast<int>(o.GetNumber("handles", 0));
                it.verdict = static_cast<Verdict>(static_cast<int>(o.GetNumber("verdict", 0)));
                it.rule = Utf8ToUtf16(o.GetString("rule"));
                it.reason = Utf8ToUtf16(o.GetString("reason"));
                it.scanned = true;

                const std::string st = o.GetString("state");
                if (st == "free") it.state = OccupancyState::Free;
                else if (st == "opened") it.state = OccupancyState::Opened;
                else if (st == "locked") it.state = OccupancyState::Locked;
                else if (st == "imagemapped") it.state = OccupancyState::ImageMapped;
                else if (st == "accessdenied") it.state = OccupancyState::AccessDenied;
                else if (st == "lockedbykernel") it.state = OccupancyState::LockedByKernel;
                else if (st == "notfound") it.state = OccupancyState::NotFound;
                else it.state = OccupancyState::Error;

                const json::Value* owners = o.Find("owners");
                if (owners && owners->type == json::Value::Type::Array) {
                    for (const auto& ow : owners->arr) {
                        UiOwner uo;
                        uo.pid = static_cast<DWORD>(ow.GetNumber("pid", 0));
                        uo.name = Utf8ToUtf16(ow.GetString("name"));
                        uo.desc = Utf8ToUtf16(ow.GetString("desc"));
                        uo.fullPath = Utf8ToUtf16(ow.GetString("fullPath"));
                        uo.handles = static_cast<int>(ow.GetNumber("handles", 1));
                        uo.prot = ow.GetBool("protected");
                        uo.image = ow.GetBool("image");
                        uo.via = RelativeToCanonical(Utf8ToUtf16(ow.GetString("via")), it.canonical);
                        it.owners.push_back(std::move(uo));
                    }
                }
                const json::Value* skipped = o.Find("skippedPids");
                if (skipped && skipped->type == json::Value::Type::Array) {
                    for (const auto& sp : skipped->arr) {
                        if (sp.type == json::Value::Type::Number) {
                            it.skipped.push_back(static_cast<DWORD>(sp.num));
                        }
                    }
                }
                PostScanItem(app, it.id, gen, it, it.state == OccupancyState::NotFound, true);
            }
        }
        PostStatus(app, T(Str::StatusDeepDone));
        if (HWND target = app.hwnd.load(std::memory_order_acquire);
            target && !app.shuttingDown.load(std::memory_order_acquire)) {
            PostMessageW(target, WM_APP_SCAN_DONE, 0, 0);
        }
        doneFlag->store(true, std::memory_order_release);
    });
    app.scanThreads.push_back({ std::move(t), std::move(doneFlag) });
}

void AddPaths(UiApp& app, const UiViewHooks& view, const std::vector<std::wstring>& raw) {
    if (raw.empty()) return;
    if (raw.size() > 500) {
        std::wstring msg = Tf(Str::DlgTooMany, raw.size());
        MessageBoxW(app.hwnd, msg.c_str(), L"Unlocker", MB_ICONINFORMATION | MB_OK);
        return;
    }

    std::vector<std::pair<uint64_t, std::wstring>> toScan;
    int rejected = 0;

    auto isRejectedPath = [](const std::wstring& p) -> bool {
        if (IsUncPath(p) && !IStartsWith(p, L"\\\\?\\")) {
            LogW(L"拒绝 UNC 路径：" + p);
            return true;
        }
        const std::wstring lower = ToLower(p);
        if (lower.find(L"\\$recycle.bin\\") != std::wstring::npos ||
            IEndsWith(lower, L"\\$recycle.bin")) {
            LogW(L"拒绝回收站项目：" + p);
            return true;
        }
        return false;
    };

    for (const auto& rawPath : raw) {
        std::wstring path = Trim(rawPath);
        if (path.empty()) continue;

        if (isRejectedPath(path)) {
            ++rejected;
            continue;
        }

        if (IEndsWith(path, L".lnk")) {
            bool ok = false;
            const std::wstring target = ResolveShortcut(path, &ok);
            if (!ok || isRejectedPath(target)) {
                ++rejected;
                continue;
            }
            path = target;
        }

        bool resolved = false;
        std::wstring canonical = PathResolver::CanonicalPath(path, &resolved);
        if (canonical.empty()) canonical = PathResolver::Normalize(path);
        if (canonical.empty()) continue;

        bool dup = false;
        for (const auto& it : app.items) {
            if (IEquals(it.canonical, canonical)) { dup = true; break; }
        }
        if (dup) continue;

        PolicyResult pol = PolicyGuard::Evaluate(path);
        UiItem it = MakeUiItem(app, path, pol);
        it.canonical = canonical;
        app.items.push_back(std::move(it));
        toScan.emplace_back(app.items.back().id, app.items.back().path);
    }

    if (toScan.empty()) {
        if (rejected) SetStatus(app, T(Str::StatusNothingToAdd));
        return;
    }

    const uint64_t gen = app.nextScanGen++;
    for (auto& it : app.items) {
        for (const auto& kv : toScan) {
            if (kv.first == it.id) {
                it.scanning = true;
                it.scanGen = gen;
            }
        }
    }
    if (view.refreshFiles) view.refreshFiles();
    SetStatus(app, T(Str::StatusScanning));
    StartLocalScan(app, toScan, gen);
}

void RescanAll(UiApp& app, const UiViewHooks& view) {
    if (app.busy) return;
    const uint64_t gen = app.nextScanGen++;
    std::vector<std::pair<uint64_t, std::wstring>> targets;
    for (auto& it : app.items) {
        if (it.verdict == Verdict::Deny) continue;
        it.scanned = false;
        it.scanning = true;
        it.scanGen = gen;
        it.owners.clear();
        targets.emplace_back(it.id, it.path);
    }
    if (view.refreshFiles) view.refreshFiles();
    if (view.refreshProcs) view.refreshProcs();
    if (targets.empty()) return;

    // 已授权且存活的提权 worker 直接复用深扫刷新，避免操作完成或手动重新扫描后高权限占用信息被浅扫冲掉
    if (!app.elevated && app.worker.ReadyAndAlive()) {
        app.busy = true;
        if (view.updateButtons) view.updateButtons();
        SetStatus(app, T(Str::StatusRescanning));
        StartDeepScan(app, targets, gen, /*allowSpawn=*/false);
        return;
    }

    SetStatus(app, T(Str::StatusRescanning));
    StartLocalScan(app, targets, gen);
}

void ApplyOpResult(UiApp& app, const UiViewHooks& view, const OpDone& done) {
    app.busy = false;
    if (view.updateButtons) view.updateButtons();
    SetStatus(app, done.ok ? T(Str::StatusOpDone)
                           : (done.summary.empty() ? T(Str::StatusOpFailed) : done.summary));

    const bool cancelled = done.summary.find(T(Str::ErrElevationCancelled)) != std::wstring::npos ||
                           done.summary.find(L"已取消提权") != std::wstring::npos;
    if (cancelled) {
        MessageBoxW(app.hwnd, T(Str::DlgElevationCancelled), L"Unlocker", MB_ICONINFORMATION | MB_OK);
        return;
    }

    std::wstring text = done.summary;
    if (!done.detail.empty()) {
        text += L"\n\n";
        text += done.detail;
    }
    MessageBoxW(app.hwnd, text.c_str(), done.ok ? L"Unlocker" : T(Str::DlgTitlePartial),
                (done.ok ? MB_ICONINFORMATION : MB_ICONWARNING) | MB_OK);

    RescanAll(app, view);
}

void StartOpForPaths(UiApp& app, const UiViewHooks& view, IpcOp op, const std::wstring& arg,
                     const std::vector<std::wstring>& paths) {
    if (app.busy || paths.empty()) return;

    app.busy = true;
    if (view.updateButtons) view.updateButtons();
    const bool force = app.forceOn;
    const bool alreadyElevated = app.elevated;
    SetStatus(app, alreadyElevated ? T(Str::StatusOpRunning) : T(Str::StatusOpRequest));

    if (app.opThread.joinable()) app.opThread.join();
    app.opThread = std::thread([&app, op, arg, paths, force, alreadyElevated] {
        if (alreadyElevated) {
            if (app.shuttingDown.load(std::memory_order_acquire)) return;

            ApplyOptions opts;
            opts.force       = force;
            opts.allowReboot = (op == IpcOp::Reboot);
            opts.quiet       = false;
            opts.elevated    = true;
            opts.caller      = L"GUI";
            opts.cancel      = &app.shuttingDown;

            ConfirmFn confirm = [&app](const ConfirmRequest& cr) -> bool {
                return proto::ShowInteractiveConfirmDialog(cr, &app.shuttingDown);
            };

            BatchResult batch;
            switch (op) {
                case IpcOp::Unlock: batch = FileOps::Unlock(paths, opts, confirm); break;
                case IpcOp::Delete:
                case IpcOp::Reboot: batch = FileOps::Delete(paths, opts, confirm); break;
                case IpcOp::Rename: batch = FileOps::Rename(paths.front(), arg, opts, confirm); break;
                case IpcOp::Move:   batch = FileOps::Move(paths, arg, opts, confirm); break;
                case IpcOp::Copy:   batch = FileOps::Copy(paths, arg, opts, confirm); break;
                default:            break;
            }

            if (app.shuttingDown.load(std::memory_order_acquire)) return;

            auto* done = new OpDone{};
            done->ok = (batch.failCount == 0 && batch.skipCount == 0);
            done->exitCode = proto::ExitCodeFromBatch(batch);
            done->summary = Tf(Str::OpSummary, batch.okCount, batch.failCount, batch.skipCount);
            if (batch.anyReboot) done->summary += T(Str::OpRebootNote);

            std::wstring detail;
            for (const auto& it : batch.items) {
                if (it.ok && !it.skipped) continue;
                if (detail.size() > 4000) break;
                detail += (it.skipped ? T(Str::OpDetailSkipped) : T(Str::OpDetailFailed)) + it.path + L"\n";
                if (!it.rule.empty()) detail += T(Str::OpDetailRule) + it.rule + L"\n";
                if (!it.message.empty()) detail += L"    " + it.message + L"\n";
            }
            done->detail = std::move(detail);
            PostOwned(app, WM_APP_OP_DONE, 1, done);
            return;
        }

        if (app.shuttingDown.load(std::memory_order_acquire)) return;

        std::lock_guard<std::mutex> lk(app.workerMutex);
        std::wstring err;
        if (!app.worker.EnsureStarted(&err)) {
            if (!app.shuttingDown.load(std::memory_order_acquire)) {
                PostOwned(app, WM_APP_OP_DONE, 1, new OpDone{ false, kExitNeedElevation, err, L"" });
            }
            return;
        }
        if (app.shuttingDown.load(std::memory_order_acquire)) return;

        IpcRequest req;
        req.op = op;
        req.items = paths;
        req.arg = arg;
        req.force = force;
        req.caller = "GUI";
        req.lang = Utf16ToUtf8(LangTag(GetLang()));

        json::Value result;
        bool got = false;
        const bool ok = app.worker.Request(req, [&](const json::Value& v) {
            if (v.GetString("evt") == "progress") {
                const int cur = static_cast<int>(v.GetNumber("cur", 0));
                const int tot = static_cast<int>(v.GetNumber("total", 0));
                if (tot > 0) PostStatus(app, Tf(Str::StatusOpProgress, cur, tot));
                else PostStatus(app, T(Str::StatusOpRunning));
                return;
            }
            result = v;
            got = true;
            PostStatus(app, T(Str::StatusOpRunning));
        }, &err, 300000);

        if (!ok || !got) {
            PostOwned(app, WM_APP_OP_DONE, 1, new OpDone{ false, kExitUnlockFailed, err, L"" });
            return;
        }

        auto* done = new OpDone{};
        done->ok = result.GetBool("ok", false);
        done->exitCode = static_cast<int>(result.GetNumber("code", 0));

        std::wstring summary = Tf(Str::OpSummary,
                                  static_cast<int>(result.GetNumber("okCount", 0)),
                                  static_cast<int>(result.GetNumber("failCount", 0)),
                                  static_cast<int>(result.GetNumber("skipCount", 0)));
        if (result.GetBool("reboot", false)) {
            summary += T(Str::OpRebootNote);
        }
        done->summary = summary;

        std::wstring detail;
        const json::Value* results = result.Find("results");
        if (results && results->type == json::Value::Type::Array) {
            for (const auto& it : results->arr) {
                const bool itemOk = it.GetBool("ok");
                const bool skipped = it.GetBool("skipped");
                if (itemOk && !skipped) continue;
                if (detail.size() > 4000) break;
                detail += (skipped ? T(Str::OpDetailSkipped) : T(Str::OpDetailFailed)) +
                          Utf8ToUtf16(it.GetString("path")) + L"\n";
                const std::wstring rule = Utf8ToUtf16(it.GetString("rule"));
                if (!rule.empty()) detail += T(Str::OpDetailRule) + rule + L"\n";
                const std::wstring msg = Utf8ToUtf16(it.GetString("msg"));
                if (!msg.empty()) detail += L"    " + msg + L"\n";
            }
        }
        done->detail = detail;
        PostOwned(app, WM_APP_OP_DONE, 1, done);
    });
}

void ShowDeniedTargetsDialog(HWND hwnd, IpcOp op, const std::vector<const UiItem*>& deniedItems) {
    if (deniedItems.empty()) return;

    const std::wstring opName = Utf8ToUtf16(OpName(op));
    const size_t maxAudit = std::min<size_t>(deniedItems.size(), 20);
    for (size_t i = 0; i < maxAudit; ++i) {
        const UiItem* it = deniedItems[i];
        if (!it) continue;
        LogAudit(L"DENY", it->rule.empty() ? L"BL-000" : it->rule, it->path,
                 it->canonical, opName, L"GUI");
    }

    std::wstring text = T(Str::DlgNoTargetsDenied);
    text += L"\n";
    const size_t shown = std::min<size_t>(deniedItems.size(), 5);
    for (size_t i = 0; i < shown; ++i) {
        const UiItem* it = deniedItems[i];
        if (!it) continue;
        text += L"\n";
        if (!it->rule.empty()) {
            text += it->rule;
            text += L" · ";
        }
        text += it->canonical.empty() ? it->path : it->canonical;
        if (!it->reason.empty()) {
            text += L"\n    ";
            text += it->reason;
        }
    }
    if (deniedItems.size() > shown) {
        text += L"\n" + Tf(Str::DlgDeniedMore, deniedItems.size() - shown);
    }
    text += L"\n";
    text += T(Str::DlgDeniedFooter);

    MessageBoxW(hwnd, text.c_str(), L"Unlocker", MB_ICONWARNING | MB_OK);
}

void StartOp(UiApp& app, const UiViewHooks& view, IpcOp op, const std::wstring& arg) {
    if (app.busy) return;

    auto targets = view.selectedItems ? view.selectedItems() : std::vector<UiItem*>{};
    std::vector<std::wstring> paths;
    std::vector<const UiItem*> deniedItems;
    for (auto* it : targets) {
        if (!it) continue;
        if (it->verdict == Verdict::Deny) { deniedItems.push_back(it); continue; }
        if (it->state == OccupancyState::NotFound) continue;
        paths.push_back(it->path);
    }
    if (paths.empty()) {
        if (!deniedItems.empty()) {
            ShowDeniedTargetsDialog(app.hwnd, op, deniedItems);
        } else {
            MessageBoxW(app.hwnd, T(Str::DlgNoTargets), L"Unlocker", MB_ICONINFORMATION | MB_OK);
        }
        return;
    }

    if (!deniedItems.empty()) {
        const std::wstring opName = Utf8ToUtf16(OpName(op));
        const size_t maxAudit = std::min<size_t>(deniedItems.size(), 20);
        for (size_t i = 0; i < maxAudit; ++i) {
            const UiItem* it = deniedItems[i];
            LogAudit(L"DENY", it->rule.empty() ? L"BL-000" : it->rule, it->path,
                     it->canonical, opName, L"GUI");
        }
    }

    StartOpForPaths(app, view, op, arg, paths);
}

void StartKillProcess(UiApp& app, const UiViewHooks& view, const UiOwner& owner,
                      const std::vector<std::wstring>& relatedPaths) {
    if (app.busy || owner.pid == 0 || owner.pid == 4 || owner.prot) return;

    app.busy = true;
    if (view.updateButtons) view.updateButtons();
    const bool alreadyElevated = app.elevated;
    SetStatus(app, alreadyElevated ? T(Str::StatusOpRunning) : T(Str::StatusOpRequest));

    if (app.opThread.joinable()) app.opThread.join();
    app.opThread = std::thread([&app, owner, relatedPaths, alreadyElevated] {
        if (alreadyElevated) {
            if (app.shuttingDown.load(std::memory_order_acquire)) return;
            KillCheckResult chk = LockBreaker::InspectProcessForKill(owner.pid, owner.fullPath);
            if (!chk.allowed) {
                if (!app.shuttingDown.load(std::memory_order_acquire)) {
                    PostOwned(app, WM_APP_OP_DONE, 1, new OpDone{
                        false, chk.policyDenied ? kExitPolicyDenied : kExitUnlockFailed,
                        T(Str::StatusKillFailed), chk.message
                    });
                }
                return;
            }

            std::wstring prompt;
            prompt += chk.highRiskProc ? T(Str::KillHighRiskWarning) : T(Str::KillConfirmReason);
            prompt += L"\r\n\r\n" + chk.name + L" (PID " + std::to_wstring(owner.pid) + L")\r\n" + chk.fullPath;
            const size_t shown = std::min<size_t>(relatedPaths.size(), 4);
            if (shown > 0) {
                prompt += L"\r\n";
                for (size_t i = 0; i < shown; ++i) prompt += L"\r\n  " + relatedPaths[i];
            }
            if (app.shuttingDown.load(std::memory_order_acquire)) return;
            const int ans = MessageBoxW(nullptr, prompt.c_str(), T(Str::ConfirmDlgTitle),
                                        MB_YESNO | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND | MB_DEFBUTTON2);
            if (app.shuttingDown.load(std::memory_order_acquire)) return;
            if (ans != IDYES) {
                PostOwned(app, WM_APP_OP_DONE, 1, new OpDone{
                    false, kExitNeedConfirm, T(Str::DlgKillCancelled), L""
                });
                return;
            }

            std::wstring msg;
            bool polDenied = false;
            const bool ok = LockBreaker::KillProcessVerified(owner.pid, chk.fullPath, true, &msg, &polDenied);
            if (!app.shuttingDown.load(std::memory_order_acquire)) {
                PostOwned(app, WM_APP_OP_DONE, 1, new OpDone{
                    ok,
                    ok ? kExitOk : (polDenied ? kExitPolicyDenied : kExitUnlockFailed),
                    ok ? (msg.empty() ? std::wstring(T(Str::StatusKillDone)) : msg) : T(Str::StatusKillFailed),
                    ok ? L"" : msg
                });
            }
            return;
        }

        if (app.shuttingDown.load(std::memory_order_acquire)) return;

        std::lock_guard<std::mutex> lk(app.workerMutex);
        std::wstring err;
        if (!app.worker.EnsureStarted(&err)) {
            if (!app.shuttingDown.load(std::memory_order_acquire)) {
                PostOwned(app, WM_APP_OP_DONE, 1, new OpDone{ false, kExitNeedElevation, err, L"" });
            }
            return;
        }
        if (app.shuttingDown.load(std::memory_order_acquire)) return;

        IpcRequest req;
        req.op = IpcOp::Kill;
        req.pid = owner.pid;
        req.expectedImage = owner.fullPath;
        req.items = relatedPaths;
        req.caller = "GUI";
        req.lang = Utf16ToUtf8(LangTag(GetLang()));

        json::Value result;
        bool got = false;
        const bool ok = app.worker.Request(req, [&](const json::Value& v) {
            if (v.GetString("evt") == "progress") {
                PostStatus(app, T(Str::StatusOpRunning));
                return;
            }
            result = v;
            got = true;
            PostStatus(app, T(Str::StatusOpRunning));
        }, &err, 300000);

        if (!ok || !got) {
            PostOwned(app, WM_APP_OP_DONE, 1, new OpDone{ false, kExitUnlockFailed, err, L"" });
            return;
        }

        auto* done = new OpDone{};
        done->ok = result.GetBool("ok", false);
        done->exitCode = static_cast<int>(result.GetNumber("code", 0));

        std::wstring itemMsg;
        std::wstring itemRule;
        const json::Value* results = result.Find("results");
        if (results && results->type == json::Value::Type::Array && !results->arr.empty()) {
            itemMsg = Utf8ToUtf16(results->arr[0].GetString("msg"));
            itemRule = Utf8ToUtf16(results->arr[0].GetString("rule"));
        }

        if (done->ok) {
            done->summary = itemMsg.empty() ? std::wstring(T(Str::StatusKillDone)) : itemMsg;
        } else if (done->exitCode == kExitNeedConfirm) {
            done->summary = itemMsg.empty() ? std::wstring(T(Str::DlgKillCancelled)) : itemMsg;
        } else {
            done->summary = T(Str::StatusKillFailed);
            if (!itemRule.empty()) done->detail += T(Str::OpDetailRule) + itemRule + L"\n";
            if (!itemMsg.empty()) done->detail += itemMsg;
        }
        PostOwned(app, WM_APP_OP_DONE, 1, done);
    });
}

void ShutdownController(UiApp& app) {
    app.shuttingDown.store(true, std::memory_order_release);
    StopUiPipeListener();
    app.worker.CancelActiveIo();
    if (app.opThread.joinable()) app.opThread.join();
    for (auto& task : app.scanThreads) {
        if (task.th.joinable()) task.th.join();
    }
    app.scanThreads.clear();

    std::lock_guard<std::mutex> lk(app.workerMutex);
    app.worker.Stop();
}

}  // namespace ul::ui
