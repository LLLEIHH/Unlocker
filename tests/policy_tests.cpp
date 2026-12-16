// 黑名单断言集（方案 T17-T24 的可执行部分）。
// 每次改 Blacklist.def 都跑一遍：回归成本极低，价值极高 —— 它挡的是蓝屏。
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <cstdio>
#include <string>
#include <vector>

#include "common/ErrorMap.h"
#include "common/Lang.h"
#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/FileOps.h"
#include "core/LockBreaker.h"
#include "core/PathResolver.h"
#include "core/PolicyGuard.h"
#include "core/RebootScheduler.h"
#include "core/rules/BlacklistTable.h"

using namespace ul;

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool ok, const std::wstring& name, const std::wstring& detail = L"") {
    if (ok) {
        ++g_pass;
        wprintf(L"  [PASS] %s\n", name.c_str());
    } else {
        ++g_fail;
        wprintf(L"  [FAIL] %s   %s\n", name.c_str(), detail.c_str());
    }
}

std::wstring TempRoot() {
    wchar_t buf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, buf);
    std::wstring dir = std::wstring(buf) + L"UnlockerPolicyTests";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

void EnsureDir(const std::wstring& d) { CreateDirectoryW(d.c_str(), nullptr); }

void TouchFile(const std::wstring& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, "x", 1, &w, nullptr);
        CloseHandle(h);
    }
}

std::wstring Describe(const PolicyResult& r) {
    wchar_t buf[512];
    swprintf_s(buf, L"verdict=%d rule=%s canonical=%s reason=%s",
               static_cast<int>(r.verdict), PolicyGuard::RuleName(r.ruleId).c_str(),
               r.canonical.c_str(), r.reason.c_str());
    return buf;
}

void ExpectVerdict(const std::wstring& path, Verdict want, const wchar_t* wantRule,
                   const std::wstring& name) {
    PolicyResult r = PolicyGuard::Evaluate(path);
    bool ok = (r.verdict == want);
    std::wstring gotRule = PolicyGuard::RuleName(r.ruleId);
    if (ok && wantRule && gotRule != wantRule) ok = false;
    Check(ok, name, Describe(r));
}

}  // namespace

int wmain() {
    LogInit(L"Unlocker");
    SetConsoleOutputCP(CP_UTF8);
    _setmode(_fileno(stdout), _O_U8TEXT);   // 控制台按 UTF-16 输出，中文不乱码
    wprintf(L"=== Unlocker 黑名单断言集 ===\n");

    std::wstring err;
    bool inited = PolicyGuard::Init(&err);
    Check(inited, L"PolicyGuard::Init", err);

    // 规则表自身防重复项（防止编辑 Blacklist.def 时手滑重复）
    {
        bool hasDup = false;
        std::wstring dupDetail;
        for (size_t i = 0; i < kRuleCount && !hasDup; ++i) {
            for (size_t j = i + 1; j < kRuleCount; ++j) {
                if (kRules[i].id == kRules[j].id &&
                    kRules[i].type == kRules[j].type &&
                    IEquals(kRules[i].pattern, kRules[j].pattern)) {
                    hasDup = true;
                    dupDetail = std::wstring(kRules[i].pattern);
                    break;
                }
            }
        }
        Check(!hasDup, L"Blacklist.def 无重复规则行", dupDetail);
    }

    // BL-003 全部内核映像覆盖（含 PAE 多核 ntkrpamp.exe）
    ExpectVerdict(L"C:\\Windows\\System32\\ntkrpamp.exe", Verdict::Deny, L"BL-003",
                  L"BL-003 ntkrpamp.exe -> Deny BL-003");

    // T17 直接命中硬禁
    ExpectVerdict(L"C:\\Windows\\System32\\drivers\\etc\\hosts", Verdict::Deny, L"BL-001",
                  L"T17 驱动目录 -> Deny BL-001");

    // T18 .. 穿越
    ExpectVerdict(L"C:\\Windows\\System32\\..\\System32\\ntoskrnl.exe", Verdict::Deny, L"BL-003",
                  L"T18 .. 相对穿越 -> Deny BL-003");

    // T19 NT 前缀 + 大小写 + \\.\ / GLOBALROOT / ADS 绕过防护
    ExpectVerdict(L"\\\\?\\C:\\WINDOWS\\system32\\NTOSKRNL.EXE", Verdict::Deny, L"BL-003",
                  L"T19 \\\\?\\ + 大小写 -> Deny BL-003");
    ExpectVerdict(L"\\??\\C:\\Windows\\System32\\ntoskrnl.exe", Verdict::Deny, L"BL-003",
                  L"T19 \\??\\ 前缀 -> Deny BL-003");
    ExpectVerdict(L"\\\\.\\C:\\pagefile.sys", Verdict::Deny, L"BL-008",
                  L"\\\\.\\C:\\pagefile.sys 设备前缀 -> Deny BL-008");
    ExpectVerdict(L"\\\\.\\C:\\Windows\\System32\\config\\SYSTEM", Verdict::Deny, L"BL-002",
                  L"\\\\.\\C:\\Windows\\System32\\config\\SYSTEM -> Deny BL-002");
    ExpectVerdict(L"\\\\.\\C:", Verdict::Deny, L"BL-007",
                  L"\\\\.\\C: 卷设备根 -> Deny BL-007");
    {
        const std::wstring devSys = PathResolver::DosToDevice(L"C:\\Windows\\System32\\config\\SYSTEM");
        if (!devSys.empty()) {
            ExpectVerdict(L"\\\\?\\GLOBALROOT" + devSys, Verdict::Deny, L"BL-002",
                          L"\\\\?\\GLOBALROOT\\Device\\...\\config\\SYSTEM -> Deny BL-002");
        }
    }
    ExpectVerdict(L"C:\\Windows\\System32\\ntoskrnl.exe::$DATA", Verdict::Deny, L"BL-003",
                  L"NTFS ADS ntoskrnl.exe::$DATA -> Deny BL-003");
    ExpectVerdict(L"C:\\Windows\\System32\\ntoskrnl.exe:evil_ads", Verdict::Deny, L"BL-003",
                  L"NTFS ADS ntoskrnl.exe:evil_ads -> Deny BL-003");
    ExpectVerdict(L"C:\\pagefile.sys::$DATA", Verdict::Deny, L"BL-008",
                  L"NTFS ADS 独占文件 pagefile.sys::$DATA -> Deny BL-008");
    {
        PolicyResult rAdsDst = PolicyGuard::EvaluateDestination(L"C:\\Windows\\System32\\ntoskrnl.exe:ads");
        Check(rAdsDst.Denied() && PolicyGuard::RuleName(rAdsDst.ruleId) == L"BL-003",
              L"EvaluateDestination 拦截向核心文件写 ADS -> Deny BL-003", Describe(rAdsDst));
    }

    // T20 8.3 短名
    ExpectVerdict(L"C:\\PROGRA~1", Verdict::Confirm, L"BL-017",
                  L"T20 8.3 短名展开 -> Confirm BL-017");

    // 根目录核心 DLL
    ExpectVerdict(L"C:\\Windows\\System32\\ntdll.dll", Verdict::Deny, L"BL-020",
                  L"系统核心 DLL -> Deny BL-020");

    // 内核驱动通配
    ExpectVerdict(L"C:\\Windows\\System32\\win32kfull.sys", Verdict::Deny, L"BL-005",
                  L"win32k*.sys 通配 -> Deny BL-005");
    ExpectVerdict(L"C:\\Windows\\System32\\tcpip.sys", Verdict::Deny, L"BL-006",
                  L"System32\\*.sys -> Deny BL-006");

    // 注册表 hive / 组件存储 / SysWOW64
    ExpectVerdict(L"C:\\Windows\\System32\\config\\SYSTEM", Verdict::Deny, L"BL-002",
                  L"注册表 hive -> Deny BL-002");
    ExpectVerdict(L"C:\\Windows\\WinSxS\\x86_foo", Verdict::Deny, L"BL-010",
                  L"WinSxS -> Deny BL-010");
    ExpectVerdict(L"C:\\Windows\\SysWOW64\\kernel32.dll", Verdict::Deny, L"BL-019",
                  L"SysWOW64 -> Deny BL-019");

    // 卷根
    ExpectVerdict(L"C:\\", Verdict::Deny, L"BL-007", L"卷根 -> Deny BL-007");
    ExpectVerdict(L"C:\\pagefile.sys", Verdict::Deny, L"BL-008",
                  L"任意卷根 pagefile -> Deny BL-008");

    // 系统盘根目录下的其他目录不匹配 BL-008
    ExpectVerdict(L"C:\\Windows\\Temp\\unlocker_test.log", Verdict::Allow, L"BL-030",
                  L"BL-030 显式放行 Temp");

    // PREFIX 必须按分隔符切分：System32X 不能命中 BL-001
    {
        PolicyResult r = PolicyGuard::Evaluate(L"C:\\Windows\\System32X\\a.txt");
        Check(r.verdict == Verdict::Confirm && PolicyGuard::RuleName(r.ruleId) == L"BL-016",
              L"PREFIX 分隔符边界（System32X 不命中 BL-001）", Describe(r));
    }

    // T23 误伤反例：自建同名目录必须放行
    const std::wstring root = TempRoot();
    std::wstring myApp = root + L"\\MyApp\\System32";
    EnsureDir(root + L"\\MyApp");
    EnsureDir(myApp);
    std::wstring myDll = myApp + L"\\a.dll";
    TouchFile(myDll);
    ExpectVerdict(myDll, Verdict::Allow, nullptr, L"T23 D:\\MyApp\\System32\\a.dll 同构路径 -> Allow");

    // 普通用户目录文件
    std::wstring plain = root + L"\\plain.txt";
    TouchFile(plain);
    ExpectVerdict(plain, Verdict::Allow, nullptr, L"用户目录普通文件 -> Allow");

    // T21 junction 重定向
    std::wstring junction = root + L"\\win";
    RemoveDirectoryW(junction.c_str());
    std::wstring cmdline = L"cmd.exe /c mklink /J \"" + junction + L"\" \"C:\\Windows\" >nul 2>&1";
    _wsystem(cmdline.c_str());
    DWORD attrs = GetFileAttributesW(junction.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        ExpectVerdict(junction + L"\\System32\\ntoskrnl.exe", Verdict::Deny, L"BL-003",
                      L"T21 junction 重定向 -> Deny BL-003");
        RemoveDirectoryW(junction.c_str());   // 清理指向 C:\Windows 的临时 junction
    } else {
        Check(true, L"T21 junction 创建被跳过（无权限），跳过用例");
    }

    // 硬链接 + FILE_ID：验证能取到 ID 且至少有一条硬禁 ID
    {
        std::wstring link = root + L"\\self_link.exe";
        DeleteFileW(link.c_str());
        std::wstring exe = PathResolver::SelfExePath();
        std::wstring linkCmd = L"cmd.exe /c mklink /H \"" + link + L"\" \"" + exe + L"\" >nul 2>&1";
        _wsystem(linkCmd.c_str());

        std::wstring id1, id2;
        bool ok1 = PolicyGuard::GetFileIdKey(exe, &id1);
        bool ok2 = PolicyGuard::GetFileIdKey(link, &id2);
        Check(ok1 && (!ok2 || id1 == id2) , L"T22 硬链接 FILE_ID 一致",
              L"exe=" + id1 + L" link=" + id2);
        if (ok2) {
            ExpectVerdict(link, Verdict::Deny, nullptr, L"T22 硬链接指向自身 exe -> Deny");
            DeleteFileW(link.c_str());
        }
    }

    // BL-012：目录自身与子项均须拦截，且不误伤相似前缀
    ExpectVerdict(L"C:\\System Volume Information", Verdict::Deny, L"BL-012",
                  L"BL-012 目录自身 -> Deny BL-012");
    ExpectVerdict(L"C:\\System Volume Information\\tracking.log", Verdict::Deny, L"BL-012",
                  L"BL-012 子项 -> Deny BL-012");
    {
        PolicyResult r = PolicyGuard::Evaluate(L"C:\\System Volume Information2\\a.txt");
        Check(!r.Denied(), L"BL-012 不误伤 System Volume Information2", Describe(r));
    }

    // BL-014：程序自身、所在目录及严格祖先须拦截，但同目录下的兄弟文件与子目录必须放行
    ExpectVerdict(PathResolver::SelfExePath(), Verdict::Deny, L"BL-014",
                  L"BL-014 程序自身 exe -> Deny BL-014");
    ExpectVerdict(PathResolver::SelfDir(), Verdict::Deny, L"BL-014",
                  L"BL-014 程序所在目录自身 -> Deny BL-014");
    {
        const std::wstring selfDir = PathResolver::SelfDir();
        const size_t slash = selfDir.find_last_of(L'\\');
        if (slash != std::wstring::npos && slash > 2) {
            const std::wstring parentOfSelf = selfDir.substr(0, slash);
            PolicyResult rp = PolicyGuard::Evaluate(parentOfSelf);
            Check(rp.Denied(), L"BL-014 程序所在目录的严格祖先 -> Deny", Describe(rp));
        }

        const std::wstring sibFile = selfDir + L"\\_policy_sibling_test.psd";
        const std::wstring sibDir  = selfDir + L"\\_policy_sibling_dir";
        const std::wstring sibSub  = sibDir + L"\\nested.psd";
        TouchFile(sibFile);
        EnsureDir(sibDir);
        TouchFile(sibSub);

        ExpectVerdict(sibFile, Verdict::Allow, nullptr,
                      L"BL-014 不误伤同目录兄弟文件（如桌面单文件版旁的 PSD）-> Allow");
        ExpectVerdict(sibDir, Verdict::Allow, nullptr,
                      L"BL-014 不误伤同目录兄弟子文件夹 -> Allow");
        ExpectVerdict(sibSub, Verdict::Allow, nullptr,
                      L"BL-014 不误伤同目录兄弟子文件夹内文件 -> Allow");

        DeleteFileW(sibSub.c_str());
        RemoveDirectoryW(sibDir.c_str());
        DeleteFileW(sibFile.c_str());
    }

    // BL-009：Boot\BCD 本体仍硬禁，但不含 BCD 的普通 <Drive>:\Boot 目录不应被误伤
    ExpectVerdict(L"C:\\Boot\\BCD", Verdict::Deny, L"BL-009",
                  L"BL-009 Boot\\BCD 本体 -> Deny BL-009");
    {
        wchar_t drives[512]{};
        DWORD n = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(drives)), drives);
        bool checked = false;
        if (n > 0 && n < std::size(drives)) {
            for (wchar_t* p = drives; *p; p += wcslen(p) + 1) {
                const std::wstring bcd = std::wstring(p) + L"Boot\\BCD";
                const DWORD attr = GetFileAttributesW(bcd.c_str());
                const DWORD bcdErr = attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
                if (attr == INVALID_FILE_ATTRIBUTES &&
                    (bcdErr == ERROR_FILE_NOT_FOUND || bcdErr == ERROR_PATH_NOT_FOUND)) {
                    const std::wstring bootDir = std::wstring(p) + L"Boot";
                    PolicyResult rb = PolicyGuard::Evaluate(bootDir);
                    Check(!rb.Denied(), L"BL-009 不误伤不含 BCD 的普通卷根 Boot 目录", Describe(rb));
                    checked = true;
                    break;
                }
            }
        }
        if (!checked) {
            Check(true, L"BL-009 无不含 BCD 的测试卷，跳过用例");
        }
    }

    // 包含硬禁子规则的祖先目录（C:\Windows / C:\Windows\System32）升级为 Deny
    {
        PolicyResult rw = PolicyGuard::Evaluate(L"C:\\Windows");
        Check(rw.Denied(), L"硬禁祖先目录 C:\\Windows -> Deny", Describe(rw));
        PolicyResult rs = PolicyGuard::Evaluate(L"C:\\Windows\\System32");
        Check(rs.Denied(), L"硬禁祖先目录 C:\\Windows\\System32 -> Deny", Describe(rs));
    }

    // EvaluateProcess：空路径/System/自身必须 Deny；SysWOW64 普通 32 位进程降级为 Confirm（与 System32 一致）
    {
        PolicyResult rp = PolicyGuard::EvaluateProcess(L"", 4);
        Check(rp.Denied(), L"EvaluateProcess 空路径/System -> Deny", Describe(rp));

        PolicyResult rSelf = PolicyGuard::EvaluateProcess(PathResolver::SelfExePath(), 12345);
        Check(rSelf.Denied() && PolicyGuard::RuleName(rSelf.ruleId) == L"BL-014",
              L"EvaluateProcess 本程序自身 exe -> Deny BL-014", Describe(rSelf));

        PolicyResult rWowFile = PolicyGuard::Evaluate(L"C:\\Windows\\SysWOW64\\dllhost.exe");
        Check(rWowFile.Denied() && PolicyGuard::RuleName(rWowFile.ruleId) == L"BL-019",
              L"文件侧 SysWOW64\\dllhost.exe 仍硬禁 -> Deny BL-019", Describe(rWowFile));

        PolicyResult rWowProc = PolicyGuard::EvaluateProcess(L"C:\\Windows\\SysWOW64\\dllhost.exe", 12345);
        Check(!rWowProc.Denied() && rWowProc.NeedsConfirm(),
              L"进程侧 SysWOW64\\dllhost.exe 不再硬禁（Confirm）", Describe(rWowProc));
    }

    // StringUtil & Tf 回归
    {
        Check(NormalizeSeparators(L"C:\\\\\\\\") == L"C:\\",
              L"NormalizeSeparators 保留卷根 C:\\");
        std::wstring longStr(1500, L'a');
        std::wstring formatted = Tf(Str::ErrWithCodeFmt, longStr.c_str(), L"0x00000005");
        Check(formatted.size() > 1500, L"Tf() 超过 1024 字符不截断也不返回空");
    }

    // FileOps 改名斜杠穿越 / 目标黑名单 / 复制自递归防护
    {
        ApplyOptions opts;
        opts.quiet = true;
        BatchResult r1 = FileOps::Rename(plain, L"../evil.txt", opts, nullptr);
        Check(r1.failCount == 1 && r1.items.front().code == ERROR_INVALID_NAME,
              L"FileOps::Rename 拦截含 / 的路径穿越新名");

        BatchResult rCon = FileOps::Rename(plain, L"CON.txt", opts, nullptr);
        BatchResult rNul = FileOps::Rename(plain, L"nul", opts, nullptr);
        BatchResult rCom = FileOps::Rename(plain, L"COM1.log", opts, nullptr);
        BatchResult rDot = FileOps::Rename(plain, L"badname.", opts, nullptr);
        BatchResult rSpc = FileOps::Rename(plain, L"badname ", opts, nullptr);
        Check(rCon.failCount == 1 && rCon.items.front().code == ERROR_INVALID_NAME &&
                  rNul.failCount == 1 && rNul.items.front().code == ERROR_INVALID_NAME &&
                  rCom.failCount == 1 && rCom.items.front().code == ERROR_INVALID_NAME &&
                  rDot.failCount == 1 && rDot.items.front().code == ERROR_INVALID_NAME &&
                  rSpc.failCount == 1 && rSpc.items.front().code == ERROR_INVALID_NAME,
              L"FileOps::Rename 拦截设备保留名（CON/NUL/COM1）与末尾空格/小数点");

        DWORD rbErr = 0;
        const bool crossVolScheduled =
            RebootScheduler::ScheduleMove(L"C:\\_ul_test_cross_a.tmp", L"Z:\\_ul_test_cross_b.tmp", &rbErr);
        Check(!crossVolScheduled && rbErr == ERROR_NOT_SAME_DEVICE,
              L"RebootScheduler::ScheduleMove 拒绝跨卷排队重启（ERROR_NOT_SAME_DEVICE）");

        ApplyOptions rbOpts;
        rbOpts.quiet = false;
        rbOpts.allowReboot = true;
        BatchResult rMissing = FileOps::Delete(
            {root + L"\\definitely_missing_99999.tmp"}, rbOpts,
            [](const ConfirmRequest&) { return true; });
        Check(rMissing.failCount == 1 && !rMissing.anyReboot &&
                  !rMissing.items.empty() && rMissing.items.front().code == ERROR_FILE_NOT_FOUND,
              L"FileOps::Delete 不存在的文件不误排重启队列");

        BatchResult r2 = FileOps::Copy({plain}, L"C:\\Windows\\System32\\drivers", opts, nullptr);
        Check(r2.skipCount == 1 && r2.items.front().policyDenied,
              L"FileOps::Copy 目标为受保护目录时被黑名单拒绝");

        std::wstring cycDir = root + L"\\CycleTest";
        std::wstring cycSub = cycDir + L"\\Sub";
        EnsureDir(cycDir);
        EnsureDir(cycSub);
        BatchResult r3 = FileOps::Copy({cycDir}, cycSub, opts, nullptr);
        Check(r3.failCount == 1 && r3.items.front().code == ERROR_INVALID_PARAMETER,
              L"FileOps::Copy 拦截复制目录到自身子目录");
        RemoveDirectoryW(cycSub.c_str());
        RemoveDirectoryW(cycDir.c_str());
    }

    // 符号链接（Symlink）解析回归（需要开发者模式或管理员权限，无权限时优雅跳过）
    {
        std::wstring sym = root + L"\\sym_kernel.exe";
        DeleteFileW(sym.c_str());
        if (CreateSymbolicLinkW(sym.c_str(), L"C:\\Windows\\System32\\ntoskrnl.exe", 0)) {
            std::wstring resolved = PathResolver::ResolveReparseLoops(sym);
            Check(IEquals(resolved, L"C:\\Windows\\System32\\ntoskrnl.exe"),
                  L"Symlink ResolveReparseLoops 正确解引用（含 4 字节 Flags 偏移）", resolved);
            ExpectVerdict(sym, Verdict::Deny, L"BL-003", L"Symlink 指向 ntoskrnl -> Deny BL-003");
            DeleteFileW(sym.c_str());
        } else {
            Check(true, L"Symlink 创建被跳过（无权限），跳过用例");
        }
    }

    // T24 规则表篡改 -> fail-closed
    PolicyGuard::TestForceCrcFailure(true);
    {
        PolicyResult r = PolicyGuard::Evaluate(plain);
        Check(r.verdict == Verdict::Deny, L"T24 CRC 失败 -> fail-closed（普通文件也 Deny）", Describe(r));
    }
    PolicyGuard::TestForceCrcFailure(false);
    PolicyGuard::Init(nullptr);
    {
        PolicyResult r = PolicyGuard::Evaluate(plain);
        Check(r.verdict == Verdict::Allow, L"T24 恢复后重新放行", Describe(r));
    }

    // COUNT 规则：>500 才确认，且在 PolicyGuard 与 FileOps（Unlock/Delete）真实路径均生效
    {
        std::vector<std::wstring> many(501, plain);
        PolicyResult r = PolicyGuard::EvaluateBatch(many);
        Check(r.verdict == Verdict::Confirm && PolicyGuard::RuleName(r.ruleId) == L"BL-018",
              L"BL-018 批量 >500 -> Confirm", Describe(r));

        PolicyResult single = PolicyGuard::Evaluate(plain);
        Check(single.verdict == Verdict::Allow, L"COUNT 不参与单路径裁决", Describe(single));

        ApplyOptions qopts;
        qopts.quiet = true;
        BatchResult bu = FileOps::Unlock(many, qopts, nullptr);
        Check(bu.needConfirm && bu.skipCount == 501 && !bu.items.empty() &&
                  bu.items.front().needConfirm && bu.items.front().rule == L"BL-018",
              L"FileOps::Unlock 批量 >500 触发 BL-018（quiet 跳过）");

        // 递归删除 >500 项的目录：未确认时一个都不删，确认后正常删干净
        const std::wstring bigDir = root + L"\\BigBatch501";
        EnsureDir(bigDir);
        for (int i = 0; i < 501; ++i) {
            TouchFile(bigDir + L"\\f_" + std::to_wstring(i) + L".tmp");
        }
        BatchResult bdQuiet = FileOps::Delete({bigDir}, qopts, nullptr);
        const bool stillExists = GetFileAttributesW((bigDir + L"\\f_0.tmp").c_str()) != INVALID_FILE_ATTRIBUTES;
        Check(bdQuiet.needConfirm && bdQuiet.okCount == 0 && bdQuiet.skipCount >= 501 &&
                  stillExists && !bdQuiet.items.empty() && bdQuiet.items.front().rule == L"BL-018",
              L"FileOps::Delete 递归展开 >500 项触发 BL-018 且未确认不删文件");

        ApplyOptions iopts;
        iopts.quiet = false;
        bool confirmCalled = false;
        std::wstring seenRule;
        BatchResult bdOk = FileOps::Delete({bigDir}, iopts, [&](const ConfirmRequest& req) {
            confirmCalled = true;
            seenRule = req.rule;
            return true;
        });
        Check(confirmCalled && seenRule == L"BL-018" && bdOk.okCount >= 502 && bdOk.failCount == 0 &&
                  GetFileAttributesW(bigDir.c_str()) == INVALID_FILE_ATTRIBUTES,
              L"FileOps::Delete 确认 BL-018 后正常递归删除全部对象");
    }

    // CloseRemoteHandle 在 fail-closed 保护模式下必须直接拒绝
    {
        PolicyGuard::TestForceCrcFailure(true);
        PolicyGuard::Init(nullptr);
        const bool closed = LockBreaker::CloseRemoteHandle(12345, reinterpret_cast<HANDLE>(0x10));
        const DWORD ce = GetLastError();
        PolicyGuard::TestForceCrcFailure(false);
        PolicyGuard::Init(nullptr);
        Check(!closed && ce == ERROR_ACCESS_DENIED,
              L"CloseRemoteHandle 在 fail-closed 下直接拒绝（ERROR_ACCESS_DENIED）");
    }

    // 显式 Allow 目录（C:\Windows\Temp）中的联接点指向 Program Files 时，不得压过真身的 Confirm
    {
        const std::wstring tempJunc = L"C:\\Windows\\Temp\\UnlockerPolicyTestJunc";
        RemoveDirectoryW(tempJunc.c_str());
        const std::wstring jcmd = L"cmd.exe /c mklink /J \"" + tempJunc + L"\" \"C:\\Program Files\" >nul 2>&1";
        _wsystem(jcmd.c_str());
        const DWORD ja = GetFileAttributesW(tempJunc.c_str());
        if (ja != INVALID_FILE_ATTRIBUTES && (ja & FILE_ATTRIBUTE_REPARSE_POINT)) {
            PolicyResult rj = PolicyGuard::Evaluate(tempJunc);
            Check(rj.NeedsConfirm() && PolicyGuard::RuleName(rj.ruleId) == L"BL-017",
                  L"Windows\\Temp 内联接点指向 Program Files 不得被 BL-030 Allow 覆盖 -> Confirm BL-017",
                  Describe(rj));
            RemoveDirectoryW(tempJunc.c_str());
        } else {
            Check(true, L"Windows\\Temp 联接点创建无权限，跳过用例");
        }
    }

    // CopyTree 子项命中黑名单时正确回传 policyDenied（kExitPolicyDenied）
    {
        const std::wstring copySrc = root + L"\\CopyNestedDenySrc";
        const std::wstring copyDst = root + L"\\CopyNestedDenyDst";
        const std::wstring nestedLink = copySrc + L"\\self_hardlink.exe";
        DeleteFileW(nestedLink.c_str());
        RemoveDirectoryW(copySrc.c_str());
        RemoveDirectoryW(copyDst.c_str());
        EnsureDir(copySrc);
        EnsureDir(copyDst);
        const std::wstring exe = PathResolver::SelfExePath();
        const std::wstring mkLink = L"cmd.exe /c mklink /H \"" + nestedLink + L"\" \"" + exe + L"\" >nul 2>&1";
        _wsystem(mkLink.c_str());
        if (GetFileAttributesW(nestedLink.c_str()) != INVALID_FILE_ATTRIBUTES) {
            ApplyOptions qopts;
            qopts.quiet = true;
            BatchResult rc = FileOps::Copy({copySrc}, copyDst, qopts, nullptr);
            Check(rc.skipCount == 1 && !rc.items.empty() && rc.items.front().policyDenied &&
                      rc.items.front().code == kExitPolicyDenied,
                  L"FileOps::Copy 嵌套子项命中黑名单回传 policyDenied (code=4)");
            DeleteFileW(nestedLink.c_str());
        } else {
            Check(true, L"嵌套硬链接创建被跳过（跨卷或无权限），跳过用例");
        }
        RemoveDirectoryW((copyDst + L"\\CopyNestedDenySrc").c_str());
        RemoveDirectoryW(copyDst.c_str());
        RemoveDirectoryW(copySrc.c_str());
    }

    // FileOps::Delete 支持取消令牌（已取消时不删除目标）
    {
        const std::wstring cancelFile = root + L"\\cancel_guard.tmp";
        TouchFile(cancelFile);
        std::atomic<bool> cancelFlag{true};
        ApplyOptions copts;
        copts.quiet = true;
        copts.cancel = &cancelFlag;
        BatchResult rb = FileOps::Delete({cancelFile}, copts, nullptr);
        const bool stillThere = GetFileAttributesW(cancelFile.c_str()) != INVALID_FILE_ATTRIBUTES;
        Check(rb.cancelled && stillThere, L"FileOps::Delete 取消令牌生效且未误删文件");
        DeleteFileW(cancelFile.c_str());
    }

    // System32 非硬禁进程（如 cmd.exe）须被 InspectProcessForKill 标为 highRiskProc（BL-016），
    // 且 KillProcess(confirmed=false) 与 fail-closed 均不得误杀
    {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"C:\\Windows\\System32\\cmd.exe /c ping -n 10 127.0.0.1 >nul";
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');
        if (CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            KillCheckResult chk = LockBreaker::InspectProcessForKill(pi.dwProcessId, L"C:\\Windows\\System32\\cmd.exe");
            Check(chk.allowed && chk.highRiskProc && chk.rule == L"BL-016",
                  L"InspectProcessForKill 将 System32\\cmd.exe 标为高危确认进程（BL-016）", chk.rule);

            std::wstring kmsg;
            const bool killedNoConfirm = LockBreaker::KillProcess(pi.dwProcessId, false, &kmsg);
            const bool aliveAfterDeny = WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT;
            Check(!killedNoConfirm && aliveAfterDeny,
                  L"LockBreaker::KillProcess 未确认时拒绝终止 System32 进程（BL-016）", kmsg);

            PolicyGuard::TestForceCrcFailure(true);
            PolicyGuard::Init(nullptr);
            const bool killedFailClosed = LockBreaker::KillProcess(pi.dwProcessId, true, &kmsg);
            PolicyGuard::TestForceCrcFailure(false);
            PolicyGuard::Init(nullptr);
            Check(!killedFailClosed && WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT,
                  L"LockBreaker::KillProcess 在 fail-closed 保护模式下直接拒绝", kmsg);

            TerminateProcess(pi.hProcess, 0);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseHandle(pi.hProcess);
        } else {
            Check(true, L"无法启动临时 cmd.exe 子进程，跳过 BL-016 进程确认用例");
        }
    }

    // 批量确认多规则聚合：同批命中 BL-016 与 BL-017 时，确认弹窗应完整展示两条规则与原因
    {
        ApplyOptions mopts;
        mopts.quiet = false;
        std::wstring seenRules, seenReasons;
        size_t seenCount = 0;
        BatchResult bm = FileOps::Unlock(
            {L"C:\\Windows\\System32\\notepad.exe", L"C:\\Program Files"}, mopts,
            [&](const ConfirmRequest& req) {
                seenRules = req.rule;
                seenReasons = req.reason;
                seenCount = req.paths.size();
                return false;   // 取消执行，不碰真实系统文件
            });
        Check(bm.cancelled && seenCount == 2 &&
                  seenRules.find(L"BL-016") != std::wstring::npos &&
                  seenRules.find(L"BL-017") != std::wstring::npos &&
                  seenReasons.find(L"；") != std::wstring::npos,
              L"FileOps 批量确认聚合多条不同 Confirm 规则（BL-016 + BL-017）", seenRules);
    }

    // SetLangByTag 与 5 语言新文案表校验
    {
        const Lang saved = GetLang();
        Check(SetLangByTag(L"en") && GetLang() == Lang::En &&
                  std::wstring(T(Str::BtnOk)) == L"OK" &&
                  std::wstring(T(Str::MenuRemoveFromList)) == L"Remove from list",
              L"SetLangByTag(en) 切换并读取英文文案");
        Check(SetLangByTag(L"zh-TW") && GetLang() == Lang::ZhTW &&
                  std::wstring(T(Str::BtnOk)) == L"確定",
              L"SetLangByTag(zh-TW) 切换并读取繁体台湾文案");
        SetLang(saved);
    }

    // 三段式提示
    {
        PolicyResult r = PolicyGuard::Evaluate(L"C:\\Windows\\System32\\drivers\\etc\\hosts");
        std::wstring msg = PolicyGuard::ThreePartMessage(r);
        Check(msg.find(L"BL-001") != std::wstring::npos &&
                  msg.find(L"无法关闭") != std::wstring::npos,
              L"三段式拒绝提示包含规则 ID 与不可关闭说明", msg);
    }

    wprintf(L"\n=== 结果: %d 通过, %d 失败 ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
