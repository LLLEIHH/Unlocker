// 同一个 exe 三种身份：
//   --worker  内部协议（不对用户公开，必须带 --pipe 与 --parent-pid）
//   有动作参数  CLI
//   其余       GUI
//
// 重要：manifest 里的 asInvoker 是功能依赖，不是风格选择。
// 一旦改成 requireAdministrator，拖放会在 Win10/11 上直接静默失效（收不到 WM_DROPFILES），
// 不报错、不崩溃，排查成本极高。UI 必须留在中完整性，权限属于「动作」，不属于「窗口」。
#include <windows.h>
#include <shellapi.h>

#include <string>
#include <vector>

#include "cli/CliMain.h"
#include "common/Log.h"
#include "common/StringUtil.h"
#include "core/PathResolver.h"
#include "ipc/WorkerMain.h"
#include "ui/MainWindow.h"
#include "ui/UiIpc.h"

namespace {

bool HasFlag(int argc, wchar_t** argv, const wchar_t* flag) {
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], flag) == 0) return true;
    }
    return false;
}

// 兼容 Explorer 右键在盘符根目录展开 "%V" 为 "C:\" 被 CommandLineToArgvW 转义成 C:" 的情况
std::wstring SanitizeShellArg(std::wstring a) {
    if (a.size() == 3 &&
        ((a[0] >= L'A' && a[0] <= L'Z') || (a[0] >= L'a' && a[0] <= L'z')) &&
        a[1] == L':' && a[2] == L'"') {
        a[2] = L'\\';
    }
    return a;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    // 控制台输出（CLI 场景）在 AttachConsole 之后才可用
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;

    if (HasFlag(argc, argv, L"--worker")) {
        const int rc = ul::WorkerMain(argc, argv);
        LocalFree(argv);
        return rc;
    }

    if (ul::CliHasActionFlag(argc, argv)) {
        const int rc = ul::CliMain(argc, argv);
        LocalFree(argv);
        return rc;
    }

    // GUI：单实例按会话语义（Local\ 而不是 Global\）
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\Unlocker.Instance");
    std::vector<std::wstring> paths;
    paths.reserve(argc > 1 ? static_cast<size_t>(argc - 1) : 0u);
    for (int i = 1; i < argc; ++i) paths.push_back(SanitizeShellArg(argv[i]));
    LocalFree(argv);

    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        // 即使无路径参数也要唤醒已有实例（激活/还原窗口）
        ul::SendPathsToRunningInstance(paths);
        CloseHandle(mutex);
        return 0;
    }

    const int rc = ul::GuiMain(hInst, paths, nCmdShow);
    if (mutex) CloseHandle(mutex);
    return rc;
}
