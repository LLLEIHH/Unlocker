#include "core/HandleScanner.h"

#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "common/Log.h"
#include "common/NtApi.h"
#include "common/StringUtil.h"
#include "core/PathResolver.h"
#include "core/Privilege.h"

namespace ul {
namespace {

ULONG             g_fileTypeIndex = 0;
std::atomic<bool> g_ready{false};
std::atomic<DWORD> g_excludedPid{0};
std::mutex        g_initMutex;

using HandleEntry = SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX_;

bool EnumHandles(std::vector<HandleEntry>& out) {
    auto fn = nt::QuerySystemInformation();
    if (!fn) return false;

    ULONG size = 1u << 20;
    std::vector<BYTE> buf;
    for (int attempt = 0; attempt < 8; ++attempt) {
        buf.resize(size);
        ULONG need = 0;
        NTSTATUS st = fn(kSystemExtendedHandleInformation, buf.data(), size, &need);
        if (st == STATUS_INFO_LENGTH_MISMATCH) {
            // 防止某些系统版本返回 need==0 或 need<=size 导致无法扩容
            const ULONG grown = (size <= (1u << 28)) ? (size * 2) : (size + (16u << 20));
            size = std::max<ULONG>(need + 64 * 1024, grown);
            continue;
        }
        if (!NT_SUCCESS(st)) return false;

        auto* info = reinterpret_cast<SYSTEM_HANDLE_INFORMATION_EX_*>(buf.data());
        const size_t count = static_cast<size_t>(info->NumberOfHandles);
        out.assign(info->Handles, info->Handles + count);
        return true;
    }
    return false;
}

DWORD ParentPidOf(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD parent = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == pid) { parent = pe.th32ParentProcessID; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return parent;
}

bool IsSameExeProcess(DWORD pid) {
    if (pid == 0) return false;
    const std::wstring self = PathResolver::SelfExePath();
    if (self.empty()) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    const std::wstring img = QueryProcessImagePath(h);
    CloseHandle(h);
    return !img.empty() && IEquals(PathResolver::Normalize(img), PathResolver::Normalize(self));
}

// ---------------------------------------------------------------- 取对象名（带超时、无 TerminateThread）
// NtQueryObject(ObjectNameInformation) 对某些对象（主要是管道/挂起 IRP）可能永久阻塞。
// 用 shared_ptr 托管工作线程上下文：超时时直接放弃旧工作线程并新建上下文，
// 绝不调用 TerminateThread（会锁死进程堆或导致栈上 NameQuery 析构后的 UAF）。
class NameQuery {
public:
    NameQuery() { Start(); }
    ~NameQuery() { Stop(); }
    NameQuery(const NameQuery&)            = delete;
    NameQuery& operator=(const NameQuery&) = delete;

    // 传入句柄引用：若超时放弃线程，句柄所有权移交给后台 WorkerCtx 待内核返回后关闭，杜绝句柄号复用竞态
    bool Query(HANDLE& h, std::wstring* out) {
        if (leaks_ >= 20) return false;
        if (!ctx_ || !ctx_->thread) Start();
        if (!ctx_ || !ctx_->thread) return false;

        ctx_->cur = h;
        ctx_->ok  = false;
        ctx_->name.clear();
        ResetEvent(ctx_->done);
        SetEvent(ctx_->req);

        if (WaitForSingleObject(ctx_->done, 100) == WAIT_TIMEOUT) {
            ctx_->ownedOnAbandon = h;
            h = nullptr;
            ctx_->abandoned.store(true, std::memory_order_release);
            // 唤醒可能恰好在超时临界点完成并回到 WaitForSingleObject(req) 的旧工作线程，
            // 防止该线程永久挂死并泄漏线程栈与 ownedOnAbandon 内核句柄。
            if (ctx_->req) SetEvent(ctx_->req);
            ctx_.reset();
            ++leaks_;
            if (leaks_ >= 20) {
                LogE(L"名称查询线程连续超时 20 次，放弃后续句柄名解析（建议重启工具）");
            } else {
                Start();
            }
            return false;
        }
        if (ctx_->ok && out) *out = ctx_->name;
        return ctx_->ok;
    }

private:
    struct WorkerCtx {
        HANDLE            req            = nullptr;
        HANDLE            done           = nullptr;
        HANDLE            thread         = nullptr;
        HANDLE            cur            = nullptr;
        HANDLE            ownedOnAbandon = nullptr;
        bool              ok             = false;
        std::atomic<bool> quit{false};
        std::atomic<bool> abandoned{false};
        std::wstring      name;

        ~WorkerCtx() {
            if (ownedOnAbandon && ownedOnAbandon != INVALID_HANDLE_VALUE) CloseHandle(ownedOnAbandon);
            if (thread) CloseHandle(thread);
            if (req)    CloseHandle(req);
            if (done)   CloseHandle(done);
        }
    };

    void Start() {
        auto ctx = std::make_shared<WorkerCtx>();
        ctx->req  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ctx->done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ctx->req || !ctx->done) return;

        auto* holder = new std::shared_ptr<WorkerCtx>(ctx);
        ctx->thread = CreateThread(nullptr, 0, &NameQuery::Thunk, holder, 0, nullptr);
        if (!ctx->thread) {
            delete holder;
            return;
        }
        ctx_ = std::move(ctx);
    }

    void Stop() {
        if (!ctx_) return;
        ctx_->quit.store(true, std::memory_order_release);
        if (ctx_->req) SetEvent(ctx_->req);
        if (ctx_->thread) {
            // 若在 200ms 内未退出说明卡在内核态，放弃等待，由子线程自然收尾释放 ctx_
            WaitForSingleObject(ctx_->thread, 200);
        }
        ctx_.reset();
    }

    static DWORD WINAPI Thunk(LPVOID p) {
        std::unique_ptr<std::shared_ptr<WorkerCtx>> holder(
            static_cast<std::shared_ptr<WorkerCtx>*>(p));
        std::shared_ptr<WorkerCtx> ctx = *holder;
        holder.reset();
        Loop(ctx.get());
        return 0;
    }

    static void Loop(WorkerCtx* ctx) {
        auto queryObject = nt::QueryObject();
        if (!queryObject) return;
        std::vector<BYTE> buf(0x8000);
        for (;;) {
            if (WaitForSingleObject(ctx->req, INFINITE) != WAIT_OBJECT_0) return;
            if (ctx->quit.load(std::memory_order_acquire) ||
                ctx->abandoned.load(std::memory_order_acquire)) {
                return;
            }

            // GetFileType 对部分同步命名管道句柄同样可能阻塞，必须放进带超时的工作线程内一并防护
            if (GetFileType(ctx->cur) == FILE_TYPE_DISK) {
                ULONG ret = 0;
                NTSTATUS st = queryObject(ctx->cur, kObjectNameInformation, buf.data(),
                                          static_cast<ULONG>(buf.size()), &ret);
                if (ctx->abandoned.load(std::memory_order_acquire)) return;
                if (NT_SUCCESS(st)) {
                    auto* us = reinterpret_cast<PUNICODE_STRING>(buf.data());
                    if (us->Buffer && us->Length) {
                        ctx->name.assign(us->Buffer, us->Length / sizeof(wchar_t));
                        ctx->ok = true;
                    }
                }
            }
            if (ctx->abandoned.load(std::memory_order_acquire)) return;
            SetEvent(ctx->done);
        }
    }

    std::shared_ptr<WorkerCtx> ctx_;
    int                        leaks_ = 0;
};

// ---------------------------------------------------------------- 进程身份补全
void FillVersionInfo(const std::wstring& path, ProcessInfo& pi) {
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (size == 0) return;

    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return;

    struct LangCp { WORD lang; WORD cp; };
    std::vector<LangCp> langs;
    LangCp* trans = nullptr;
    UINT transLen = 0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation",
                       reinterpret_cast<LPVOID*>(&trans), &transLen) &&
        transLen >= sizeof(LangCp)) {
        const size_t n = transLen / sizeof(LangCp);
        for (size_t i = 0; i < n && langs.size() < 16; ++i) langs.push_back(trans[i]);
    }
    // 语言块必须回退：中文系统上大量程序只有 080404B0
    langs.push_back({0x0804, 0x04B0});
    langs.push_back({0x0409, 0x04B0});
    langs.push_back({0x0409, 0x04E4});
    langs.push_back({0x0000, 0x04B0});

    for (const auto& lc : langs) {
        wchar_t key[128];
        if (pi.description.empty()) {
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", lc.lang, lc.cp);
            wchar_t* v = nullptr;
            UINT len = 0;
            if (VerQueryValueW(buf.data(), key, reinterpret_cast<LPVOID*>(&v), &len) && v && len) {
                pi.description.assign(v, wcsnlen(v, len));
            }
        }
        if (pi.company.empty()) {
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\CompanyName", lc.lang, lc.cp);
            wchar_t* v = nullptr;
            UINT len = 0;
            if (VerQueryValueW(buf.data(), key, reinterpret_cast<LPVOID*>(&v), &len) && v && len) {
                pi.company.assign(v, wcsnlen(v, len));
            }
        }
        if (!pi.description.empty() && !pi.company.empty()) break;
    }
}

ProcessInfo QueryProcessInfo(DWORD pid) {
    ProcessInfo pi;
    pi.pid = pid;

    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    }
    if (!h) {
        pi.protectedProc = true;
        pi.name = L"[无法读取进程信息]";
        return pi;
    }

    pi.fullPath = QueryProcessImagePath(h);
    if (pi.fullPath.empty()) {
        HMODULE mod = nullptr;
        DWORD need = 0;
        if (EnumProcessModules(h, &mod, sizeof(mod), &need) && mod) {
            wchar_t mpath[MAX_PATH * 4]{};
            if (GetModuleFileNameExW(h, mod, mpath, static_cast<DWORD>(std::size(mpath)))) {
                pi.fullPath = mpath;
            }
        }
    }

    if (!pi.fullPath.empty()) {
        size_t pos = pi.fullPath.find_last_of(L'\\');
        pi.name = (pos == std::wstring::npos) ? pi.fullPath : pi.fullPath.substr(pos + 1);
        FillVersionInfo(pi.fullPath, pi);
    } else {
        pi.name = L"[无法读取进程信息]";
    }

    HANDLE tok = nullptr;
    if (OpenProcessToken(h, TOKEN_QUERY, &tok)) {
        TOKEN_ELEVATION e{};
        DWORD n = 0;
        if (GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n)) pi.elevated = e.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    CloseHandle(h);
    return pi;
}

const wchar_t* BaseNamePtr(const wchar_t* path) {
    if (!path) return L"";
    const wchar_t* slash = wcsrchr(path, L'\\');
    return slash ? (slash + 1) : path;
}

HANDLE SnapshotModules(DWORD pid) {
    // MSDN：目标进程正在加载/卸载模块时 TH32CS_SNAPMODULE 可能瞬态返回 ERROR_BAD_LENGTH，需短重试
    for (int attempt = 0; attempt < 5; ++attempt) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap != INVALID_HANDLE_VALUE) return snap;
        if (GetLastError() != ERROR_BAD_LENGTH) return INVALID_HANDLE_VALUE;
        Sleep(10);
    }
    return INVALID_HANDLE_VALUE;
}

bool ModulePathMatches(const wchar_t* modPath, const std::wstring& canonical) {
    if (!modPath || !modPath[0]) return false;
    if (IEquals(PathResolver::Normalize(modPath), canonical)) return true;
    // 经由目录联接点或符号链接加载的模块：仅 Normalize 不会解重解析点，补一次真身比对
    const std::wstring modCanon = PathResolver::CanonicalPath(modPath, nullptr);
    return !modCanon.empty() && IEquals(modCanon, canonical);
}

bool ProcessMapsPath(DWORD pid, const std::wstring& canonical) {
    HANDLE snap = SnapshotModules(pid);
    if (snap == INVALID_HANDLE_VALUE) return false;

    const std::wstring targetBase = BaseNamePtr(canonical.c_str());
    bool found = false;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
        do {
            if (!me.szExePath[0]) continue;
            // 先按文件名 O(1) 字符串预筛，跳过 99.9% 无关模块，避免数万次 GetLongPathNameW 磁盘 I/O
            const wchar_t* modBase = BaseNamePtr(me.szExePath);
            if (!IEquals(modBase, targetBase) && wcschr(me.szExePath, L'~') == nullptr) {
                continue;
            }
            if (ModulePathMatches(me.szExePath, canonical)) {
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

// 快速判断文件是否是 PE 映像（EXE/DLL/SYS/OCX 等）：只读 2 字节 'MZ'，对普通文档零额外扫描开销
bool HasPeHeader(const std::wstring& path, bool* accessDenied = nullptr) {
    if (accessDenied) *accessDenied = false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (accessDenied && GetLastError() == ERROR_ACCESS_DENIED) *accessDenied = true;
        return false;
    }
    char sig[2]{};
    DWORD got = 0;
    const bool ok = ReadFile(h, sig, 2, &got, nullptr) && got == 2 && sig[0] == 'M' && sig[1] == 'Z';
    CloseHandle(h);
    return ok;
}

// 运行中的 EXE / 加载中的 DLL 被内核 Mm 标记写冲突：即便 DELETE 打开成功且非提权枚举不到高权限进程模块，
// FILE_WRITE_DATA 仍会精确返回 ERROR_SHARING_VIOLATION（只读文件/ACL 拒绝返回的是 ERROR_ACCESS_DENIED）。
bool IsPeImageWriteLocked(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return false;
    }
    return GetLastError() == ERROR_SHARING_VIOLATION;
}

std::vector<DWORD> AllPids() {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do { pids.push_back(pe.th32ProcessID); } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

struct HitRecord {
    size_t       targetIdx = 0;
    DWORD        pid = 0;
    HANDLE       handleValue = nullptr;
    ULONG        grantedAccess = 0;
    std::wstring viaPath;   // 空 = 命中目标自身；非空 = 命中的子项
};

struct TargetMatcher {
    std::unordered_set<std::wstring> keySet;
    std::vector<std::wstring>        prefixes;   // 子树：key + '\'（卷根保留单反斜杠）
    bool                             includeDescendants = false;

    void Init(const std::wstring& path, bool descendants) {
        includeDescendants = descendants;
        for (const auto& k : PathResolver::ComparisonKeys(path)) {
            if (!keySet.insert(k).second) continue;
            if (descendants) {
                prefixes.push_back((!k.empty() && k.back() == L'\\') ? k : (k + L'\\'));
            }
        }
    }

    bool MatchUpper(const std::wstring& upper, const std::wstring& raw, std::wstring* via) const {
        if (upper.empty()) return false;
        if (keySet.count(upper)) {
            via->clear();
            return true;
        }
        for (const auto& p : prefixes) {
            if (upper.size() > p.size() && upper.compare(0, p.size(), p) == 0) {
                *via = raw;
                return true;
            }
        }
        return false;
    }
};

std::set<DWORD> BuildSkipPidSet() {
    std::set<DWORD> skip;
    const DWORD selfPid = GetCurrentProcessId();
    skip.insert(selfPid);

    const DWORD excl = g_excludedPid.load(std::memory_order_acquire);
    if (excl) skip.insert(excl);

    // 只有父进程也是本程序自身（worker 对应的 UI）时才排除父进程，
    // 绝不无条件跳过 explorer.exe / powershell.exe / cmd.exe。
    const DWORD parent = ParentPidOf(selfPid);
    if (parent && parent != excl && IsSameExeProcess(parent)) {
        skip.insert(parent);
    }
    return skip;
}

// 批量扫描核心：单次枚举句柄表 + 无锁卷前缀预筛 + GetFileType 过滤管道/设备句柄
void FindOwnersMulti(const std::vector<std::pair<std::wstring, bool>>& targets,
                     std::vector<std::vector<HandleOwner>>& outOwners,
                     std::vector<DWORD>* skippedPids,
                     std::atomic<bool>* cancel) {
    outOwners.assign(targets.size(), {});
    if (targets.empty()) return;

    if (!g_ready.load(std::memory_order_acquire)) {
        std::wstring e;
        HandleScanner::Init(&e);
    }
    if (!g_ready.load(std::memory_order_acquire)) return;

    std::vector<HandleEntry> handles;
    if (!EnumHandles(handles)) return;

    // 刷新并拿一份无锁设备映射快照，工作线程不再争抢 g_mapMutex
    const auto devMap = PathResolver::DeviceMapSnapshot();

    std::vector<TargetMatcher> matchers(targets.size());
    std::vector<std::wstring>  wantedDevPrefixes;   // 大写 \DEVICE\HARDDISKVOLUMEX
    bool                       canFilterByVolume = true;

    for (size_t idx = 0; idx < targets.size(); ++idx) {
        matchers[idx].Init(targets[idx].first, targets[idx].second);
        bool targetHasDev = false;
        for (const auto& k : matchers[idx].keySet) {
            if (IStartsWith(k, L"\\DEVICE\\")) {
                // 提取 \DEVICE\<VolumeName> 前缀
                size_t p1 = k.find(L'\\', 8);
                std::wstring vol = (p1 == std::wstring::npos) ? k : k.substr(0, p1);
                if (std::find(wantedDevPrefixes.begin(), wantedDevPrefixes.end(), vol) ==
                    wantedDevPrefixes.end()) {
                    wantedDevPrefixes.push_back(std::move(vol));
                }
                targetHasDev = true;
            }
        }
        if (!targetHasDev) canFilterByVolume = false;
    }
    if (wantedDevPrefixes.empty()) canFilterByVolume = false;

    std::unordered_map<DWORD, std::vector<HandleEntry>> byPid;
    for (const auto& e : handles) {
        if (e.ObjectTypeIndex != g_fileTypeIndex) continue;
        byPid[static_cast<DWORD>(e.UniqueProcessId)].push_back(e);
    }

    const std::set<DWORD> skip = BuildSkipPidSet();

    std::vector<std::pair<DWORD, std::vector<HandleEntry>*>> work;
    work.reserve(byPid.size());
    for (auto& kv : byPid) {
        if (skip.count(kv.first)) continue;
        work.emplace_back(kv.first, &kv.second);
    }

    const unsigned hw = std::max(1u, std::min<unsigned>(8u, std::thread::hardware_concurrency()));
    std::vector<std::vector<HitRecord>> hits(hw);
    std::vector<std::vector<DWORD>>     skipped(hw);
    std::atomic<size_t> next{0};

    auto worker = [&](unsigned slot) {
        NameQuery nq;
        for (;;) {
            if (cancel && cancel->load(std::memory_order_acquire)) return;
            const size_t i = next.fetch_add(1);
            if (i >= work.size()) return;

            const DWORD pid = work[i].first;
            const auto& entries = *work[i].second;

            HANDLE h = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!h) {
                skipped[slot].push_back(pid);
                continue;
            }

            for (const auto& e : entries) {
                if (cancel && cancel->load(std::memory_order_acquire)) break;
                HANDLE dup = nullptr;
                if (!DuplicateHandle(h, e.HandleValue, GetCurrentProcess(), &dup,
                                     0, FALSE, 0)) {
                    continue;
                }

                std::wstring name;
                if (nq.Query(dup, &name) && !name.empty()) {
                    const std::wstring upperName = ToUpper(name);
                    bool volumeMatch = !canFilterByVolume;
                    if (canFilterByVolume) {
                        for (const auto& vp : wantedDevPrefixes) {
                            if (upperName.size() >= vp.size() &&
                                upperName.compare(0, vp.size(), vp) == 0 &&
                                (upperName.size() == vp.size() || upperName[vp.size()] == L'\\')) {
                                volumeMatch = true;
                                break;
                            }
                        }
                    }

                    if (volumeMatch) {
                        const std::wstring dos = PathResolver::DeviceToDosWithMap(devMap, name);
                        const std::wstring upperDos = dos.empty() ? std::wstring() : ToUpper(dos);
                        std::wstring longDos;
                        std::wstring upperLongDos;
                        bool longComputed = false;

                        for (size_t tIdx = 0; tIdx < matchers.size(); ++tIdx) {
                            std::wstring via;
                            bool matched = false;

                            if (!upperDos.empty() && matchers[tIdx].MatchUpper(upperDos, dos, &via)) {
                                matched = true;
                                if (!via.empty()) via = dos;
                            } else if (matchers[tIdx].MatchUpper(upperName, name, &via)) {
                                matched = true;
                                if (!via.empty()) via = dos.empty() ? name : dos;
                            } else if (!dos.empty() && dos.find(L'~') != std::wstring::npos) {
                                if (!longComputed) {
                                    longComputed = true;
                                    longDos = PathResolver::ExpandShortNames(dos);
                                    if (!longDos.empty() && longDos != dos) {
                                        upperLongDos = ToUpper(longDos);
                                    }
                                }
                                if (!upperLongDos.empty() &&
                                    matchers[tIdx].MatchUpper(upperLongDos, longDos, &via)) {
                                    matched = true;
                                    if (!via.empty()) via = longDos;
                                }
                            }

                            if (matched) {
                                hits[slot].push_back({tIdx, pid, e.HandleValue, e.GrantedAccess, via});
                            }
                        }
                    }
                }
                if (dup) CloseHandle(dup);
            }
            CloseHandle(h);
        }
    };

    {
        std::vector<std::thread> pool;
        pool.reserve(hw);
        for (unsigned i = 0; i < hw; ++i) pool.emplace_back(worker, i);
        for (auto& t : pool) t.join();
    }

    std::map<DWORD, ProcessInfo> infoCache;
    for (auto& vec : hits) {
        for (const auto& hit : vec) {
            auto it = infoCache.find(hit.pid);
            if (it == infoCache.end()) {
                ProcessInfo pi = QueryProcessInfo(hit.pid);
                it = infoCache.emplace(hit.pid, std::move(pi)).first;
            }
            HandleOwner o;
            o.proc          = it->second;
            o.handleValue   = hit.handleValue;
            o.grantedAccess = hit.grantedAccess;
            o.viaPath       = hit.viaPath;
            outOwners[hit.targetIdx].push_back(std::move(o));
        }
    }

    for (auto& owners : outOwners) {
        std::map<DWORD, int> counts;
        for (const auto& o : owners) ++counts[o.proc.pid];
        for (auto& o : owners) o.proc.handleCount = counts[o.proc.pid];

        // 句柄数降序，同句柄数按 PID 聚合保持同进程连续
        std::stable_sort(owners.begin(), owners.end(), [&counts](const HandleOwner& a, const HandleOwner& b) {
            const int ca = counts[a.proc.pid];
            const int cb = counts[b.proc.pid];
            if (ca != cb) return ca > cb;
            return a.proc.pid < b.proc.pid;
        });
    }

    if (skippedPids) {
        for (auto& s : skipped) skippedPids->insert(skippedPids->end(), s.begin(), s.end());
        std::sort(skippedPids->begin(), skippedPids->end());
        skippedPids->erase(std::unique(skippedPids->begin(), skippedPids->end()), skippedPids->end());
    }
}

// 批量映像映射扫描：对多个 PE 目标只枚举一次全系统进程与模块快照，并按文件名 O(1) 预筛
std::vector<std::set<DWORD>> FindImageMappersBatch(const std::vector<std::wstring>& canonicals,
                                                   std::atomic<bool>* cancel) {
    std::vector<std::set<DWORD>> out(canonicals.size());
    if (canonicals.empty()) return out;

    std::unordered_map<std::wstring, std::vector<size_t>> byBase;
    for (size_t i = 0; i < canonicals.size(); ++i) {
        if (canonicals[i].empty()) continue;
        byBase[ToUpper(BaseNamePtr(canonicals[i].c_str()))].push_back(i);
    }
    if (byBase.empty()) return out;

    const std::set<DWORD> skip = BuildSkipPidSet();
    for (DWORD pid : AllPids()) {
        if (cancel && cancel->load(std::memory_order_acquire)) break;
        if (skip.count(pid)) continue;

        HANDLE snap = SnapshotModules(pid);
        if (snap == INVALID_HANDLE_VALUE) continue;

        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                if (!me.szExePath[0]) continue;
                std::wstring key = ToUpper(BaseNamePtr(me.szExePath));
                auto it = byBase.find(key);
                if (it == byBase.end()) {
                    if (wcschr(me.szExePath, L'~') == nullptr) continue;
                    const std::wstring expanded = PathResolver::Normalize(me.szExePath);
                    it = byBase.find(ToUpper(BaseNamePtr(expanded.c_str())));
                    if (it == byBase.end()) continue;
                }
                for (size_t idx : it->second) {
                    if (ModulePathMatches(me.szExePath, canonicals[idx])) {
                        out[idx].insert(pid);
                    }
                }
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }
    return out;
}

void FinalizeReport(FileReport& rep, OccupancyState probeState, const ScanOptions& opts,
                    std::atomic<bool>* cancel, bool isPe,
                    const std::set<DWORD>* precomputedMappers) {
    rep.totalFileHandles = static_cast<int>(rep.owners.size());
    rep.descendantHandles = 0;
    for (const auto& o : rep.owners) {
        if (!o.viaPath.empty()) ++rep.descendantHandles;
    }
    rep.subtreeLocked = rep.directory && rep.descendantHandles > 0;

    // 映像映射检测：
    // 1) 批量扫全系统时直接使用 precomputedMappers（避免 N 个 PE 文件重复扫描全系统进程）；
    // 2) 未走全系统扫描时仅检查已有句柄持有者。
    bool imageMapped = false;
    if (opts.detectImageMapping && !rep.directory && !rep.canonical.empty() &&
        !(cancel && cancel->load(std::memory_order_acquire))) {
        std::set<DWORD> mapped;
        if (precomputedMappers) {
            mapped = *precomputedMappers;
        } else {
            std::set<DWORD> ownerPids;
            for (const auto& o : rep.owners) ownerPids.insert(o.proc.pid);
            for (DWORD pid : ownerPids) {
                if (cancel && cancel->load(std::memory_order_acquire)) break;
                if (ProcessMapsPath(pid, rep.canonical)) mapped.insert(pid);
            }
        }

        if (!mapped.empty()) {
            imageMapped = true;
            std::set<DWORD> existing;
            for (auto& o : rep.owners) {
                existing.insert(o.proc.pid);
                if (mapped.count(o.proc.pid)) o.isImageMapping = true;
            }
            for (DWORD pid : mapped) {
                if (existing.count(pid)) continue;
                HandleOwner mo;
                mo.proc = QueryProcessInfo(pid);
                mo.proc.handleCount = 1;
                mo.isImageMapping = true;
                rep.owners.push_back(std::move(mo));
            }
        }
    }

    // 非提权扫描高权限运行中的 EXE/DLL：Probe(DELETE) 返回 Opened 且打不开高权限进程模块快照，
    // 补一次 FILE_WRITE_DATA 写共享探测，避免误报成「可操作」。
    bool peWriteLocked = false;
    if (!imageMapped && isPe && !rep.directory && probeState == OccupancyState::Opened &&
        rep.owners.empty() && !rep.canonical.empty() &&
        !(cancel && cancel->load(std::memory_order_acquire))) {
        peWriteLocked = IsPeImageWriteLocked(rep.canonical);
    }

    switch (probeState) {
        case OccupancyState::Opened:
            if (imageMapped || peWriteLocked) rep.state = OccupancyState::ImageMapped;
            else rep.state = rep.owners.empty() ? OccupancyState::Free : OccupancyState::Opened;
            break;
        case OccupancyState::Locked:
            if (imageMapped)             rep.state = OccupancyState::ImageMapped;
            else if (rep.owners.empty()) rep.state = OccupancyState::LockedByKernel;
            else                         rep.state = OccupancyState::Locked;
            break;
        case OccupancyState::AccessDenied:
            rep.state = OccupancyState::AccessDenied;
            break;
        default:
            break;
    }

    if (rep.subtreeLocked &&
        (rep.state == OccupancyState::Free || rep.state == OccupancyState::Opened)) {
        rep.state = OccupancyState::Locked;
    }

    if (!opts.elevated) {
        if (probeState == OccupancyState::AccessDenied) rep.needElevation = true;
        if (peWriteLocked) rep.needElevation = true;
        if (!rep.skippedPids.empty() &&
            (rep.state == OccupancyState::Locked || rep.state == OccupancyState::LockedByKernel ||
             (rep.state == OccupancyState::ImageMapped && rep.owners.empty()))) {
            rep.needElevation = true;
        }
    }
}

}  // namespace

int  HandleScanner::FileTypeIndex() { return static_cast<int>(g_fileTypeIndex); }
bool HandleScanner::Ready()         { return g_ready.load(std::memory_order_acquire); }
void HandleScanner::SetExcludedPid(DWORD pid) { g_excludedPid.store(pid, std::memory_order_release); }

bool HandleScanner::Init(std::wstring* err) {
    std::lock_guard<std::mutex> lk(g_initMutex);
    if (g_ready.load(std::memory_order_acquire)) return true;
    if (!nt::Init()) {
        if (err) *err = L"无法解析 ntdll 导出（NtQuerySystemInformation 不可用）";
        return false;
    }

    // 对象类型索引每次开机都变，不能硬编码：打开自身 exe，在句柄表里找到它，取 ObjectTypeIndex
    const std::wstring self = PathResolver::SelfExePath();
    HANDLE hSelf = CreateFileW(self.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    if (hSelf == INVALID_HANDLE_VALUE) {
        hSelf = CreateFileW(self.c_str(), FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    }
    if (hSelf != INVALID_HANDLE_VALUE) {
        std::vector<HandleEntry> handles;
        if (EnumHandles(handles)) {
            const DWORD selfPid = GetCurrentProcessId();
            for (const auto& e : handles) {
                if (static_cast<DWORD>(e.UniqueProcessId) == selfPid && e.HandleValue == hSelf) {
                    g_fileTypeIndex = e.ObjectTypeIndex;
                    break;
                }
            }
        }
        CloseHandle(hSelf);
    }

    if (g_fileTypeIndex == 0) {
        if (err) *err = L"无法探测文件对象类型索引";
        return false;
    }
    g_ready.store(true, std::memory_order_release);
    LogI(L"HandleScanner 就绪，文件对象类型索引=" + std::to_wstring(g_fileTypeIndex));
    return true;
}

bool HandleScanner::Probe(const std::wstring& path, OccupancyState* state, DWORD* win32Error) {
    if (state) *state = OccupancyState::Error;
    if (win32Error) *win32Error = 0;

    // 这里要删的是链接本身，所以必须带 FILE_FLAG_OPEN_REPARSE_POINT（与 4.6.4 归一化相反）
    HANDLE h = CreateFileW(path.c_str(), DELETE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                           nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        if (state) *state = OccupancyState::Opened;
        return true;
    }

    const DWORD e = GetLastError();
    if (win32Error) *win32Error = e;

    switch (e) {
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            if (state) *state = OccupancyState::Locked;
            break;
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
            if (state) *state = OccupancyState::AccessDenied;
            break;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
            if (state) *state = OccupancyState::NotFound;
            break;
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME:
        case ERROR_INVALID_PARAMETER:
        default:
            // default 绝对不能返回 Free：未知失败一律从严，让上层如实报错
            if (state) *state = OccupancyState::Error;
            break;
    }
    return false;
}

std::vector<HandleOwner> HandleScanner::FindOwners(const std::wstring& path,
                                                   std::vector<DWORD>* skippedPids,
                                                   std::atomic<bool>* cancel,
                                                   bool includeDescendants) {
    std::vector<std::vector<HandleOwner>> batch;
    FindOwnersMulti({{path, includeDescendants}}, batch, skippedPids, cancel);
    return batch.empty() ? std::vector<HandleOwner>{} : std::move(batch.front());
}

std::vector<DWORD> HandleScanner::FindImageMappers(const std::wstring& canonical,
                                                   std::atomic<bool>* cancel) {
    std::vector<DWORD> out;
    if (canonical.empty()) return out;
    const std::wstring norm = PathResolver::Normalize(canonical);
    if (norm.empty()) return out;
    bool accessDenied = false;
    if (!HasPeHeader(norm, &accessDenied) && !accessDenied) return out;
    const std::set<DWORD> skip = BuildSkipPidSet();
    for (DWORD pid : AllPids()) {
        if (cancel && cancel->load(std::memory_order_acquire)) break;
        if (skip.count(pid)) continue;
        if (ProcessMapsPath(pid, norm)) out.push_back(pid);
    }
    return out;
}

std::vector<FileReport> HandleScanner::ScanBatch(const std::vector<std::wstring>& paths,
                                                 const ScanOptions& opts,
                                                 const ProgressFn& progress,
                                                 std::atomic<bool>* cancel) {
    std::vector<FileReport> reports(paths.size());
    if (paths.empty()) return reports;

    if (!g_ready.load(std::memory_order_acquire)) {
        std::wstring e;
        if (!Init(&e)) {
            LogE(L"HandleScanner 初始化失败：" + e);
            for (size_t i = 0; i < paths.size(); ++i) {
                reports[i].path = paths[i];
                reports[i].state = OccupancyState::Error;
                reports[i].error = ERROR_NOT_SUPPORTED;
            }
            return reports;
        }
    }

    std::vector<size_t> activeIndices;
    std::vector<std::pair<std::wstring, bool>> activeTargets;
    std::vector<OccupancyState> probeStates(paths.size(), OccupancyState::Error);

    for (size_t i = 0; i < paths.size(); ++i) {
        FileReport& rep = reports[i];
        rep.path = paths[i];

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(paths[i].c_str(), GetFileExInfoStandard, &fad)) {
            rep.directory = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            rep.size = (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            if (rep.directory) rep.size = 0;
        }

        OccupancyState st = OccupancyState::Error;
        DWORD err = 0;
        Probe(paths[i], &st, &err);
        rep.state = st;
        rep.error = err;
        probeStates[i] = st;

        bool resolved = false;
        rep.canonical = PathResolver::CanonicalPath(paths[i], &resolved);
        if (rep.canonical.empty()) rep.canonical = PathResolver::Normalize(paths[i]);

        if (st != OccupancyState::NotFound && st != OccupancyState::Error) {
            activeIndices.push_back(i);
            activeTargets.emplace_back(paths[i], rep.directory);
        }
    }

    if (activeTargets.empty() || (cancel && cancel->load(std::memory_order_acquire))) {
        return reports;
    }

    if (progress) progress(L"枚举系统句柄", 0, static_cast<int>(paths.size()));
    std::vector<std::vector<HandleOwner>> ownersBatch;
    std::vector<DWORD> sharedSkipped;
    FindOwnersMulti(activeTargets, ownersBatch, &sharedSkipped, cancel);

    std::vector<bool> activeIsPe(activeIndices.size(), false);
    std::vector<size_t> peBatchPos(activeIndices.size(), static_cast<size_t>(-1));
    std::vector<std::wstring> peBatchCanonicals;

    for (size_t k = 0; k < activeIndices.size(); ++k) {
        const size_t idx = activeIndices[k];
        reports[idx].owners = std::move(ownersBatch[k]);
        reports[idx].skippedPids = sharedSkipped;

        if (opts.detectImageMapping && !reports[idx].directory && !reports[idx].canonical.empty()) {
            const bool isPe = HasPeHeader(reports[idx].canonical);
            activeIsPe[k] = isPe;
            const OccupancyState pst = probeStates[idx];
            const bool shouldScanAll =
                (reports[idx].owners.empty() && pst == OccupancyState::Locked) ||
                (isPe && (pst == OccupancyState::Locked || pst == OccupancyState::Opened));
            if (shouldScanAll) {
                peBatchPos[k] = peBatchCanonicals.size();
                peBatchCanonicals.push_back(reports[idx].canonical);
            }
        }
    }

    std::vector<std::set<DWORD>> peMappersBatch;
    if (!peBatchCanonicals.empty() && !(cancel && cancel->load(std::memory_order_acquire))) {
        peMappersBatch = FindImageMappersBatch(peBatchCanonicals, cancel);
    }

    for (size_t k = 0; k < activeIndices.size(); ++k) {
        if (cancel && cancel->load(std::memory_order_acquire)) break;
        const size_t idx = activeIndices[k];
        const std::set<DWORD>* pre =
            (peBatchPos[k] < peMappersBatch.size()) ? &peMappersBatch[peBatchPos[k]] : nullptr;
        FinalizeReport(reports[idx], probeStates[idx], opts, cancel, activeIsPe[k], pre);
        if (progress) progress(L"完成", static_cast<int>(k + 1), static_cast<int>(activeIndices.size()));
    }
    return reports;
}

FileReport HandleScanner::Scan(const std::wstring& path, const ScanOptions& opts,
                               const ProgressFn& progress, std::atomic<bool>* cancel) {
    auto batch = ScanBatch({path}, opts, progress, cancel);
    return batch.empty() ? FileReport{} : std::move(batch.front());
}

}  // namespace ul
