# Unlocker

**Windows 文件占用解锁工具** —— 删不掉的文件夹、改不了名的文件、移动时提示"正被使用"？先看清楚是谁占着，再决定怎么解开。

纯用户态实现，**不加载内核驱动**；权限按「动作」分配，而不是整个窗口一直以管理员身份运行。

**受IObit Unlocker启发，使用DeepSeek V4.1 FLASH和GLM5.3完成，可能是狗*代码，除了想法和这句话，都是AI完成**

**V1.0更新，使用neon修复了一些问题**

[![CI](https://github.com/LLLEIHH/Unlocker/actions/workflows/build.yml/badge.svg)](https://github.com/LLLEIHH/Unlocker/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![Platform](https://img.shields.io/badge/platform-Windows%2010%20%7C%2011%20x64-lightgrey)

![Unlocker 界面](docs/screenshot-zh.png)

<details>
<summary>深色模式 / 英文 / 繁体中文</summary>

![深色模式](docs/screenshot-dark.png)

![English UI](docs/screenshot-en.png)

![繁體中文（台灣）](docs/screenshot-zh-tw.png)

</details>

<details>
<summary>设置窗口 / 右键菜单</summary>

![设置窗口](docs/screenshot-settings.png)

![右键菜单](docs/screenshot-menu.png)

</details>

## 下载与安装

到 [Releases](https://github.com/LLLEIHH/Unlocker/releases/latest) 下载 **`Unlocker-Single.exe`**（约 850 KB），双击即用：

- **单文件免运行库**：静态链接 CRT，只依赖 12 个 Windows 系统 DLL，不需要安装 VC++ 运行库
- **免安装免解压**：原地直接运行，不向临时目录释放程序文件（运行日志位于 `%LOCALAPPDATA%\Unlocker\unlocker.log`）
- **卸载干净**：若启用过右键菜单，先在「设置」中关闭或执行 `Unlocker-Single.exe --uninstall`，再删除 exe 即可。偏好保存在 `HKCU\Software\Unlocker`（语言 / 外观 / 上次目录 / 询问状态），右键菜单项位于 `HKCU\Software\Classes\` 下的 `*`、`Directory` 与 `Directory\Background`
- **右键菜单**：首次启动会询问是否添加，也可在「设置」里随时开关；若移动了 exe 位置，再次打开会自动修正菜单路径

## 核心能力

| 能力         | 说明                                                                                                                      |
| ------------ | ------------------------------------------------------------------------------------------------------------------------- |
| 占用诊断     | 枚举系统句柄并支持目录子树占用检测，明确列出占用进程、句柄数与命中的子项                                                  |
| 8 种占用状态 | 可操作 / 已打开 / 已锁定 / 映像占用 / 权限不足 / 驱动锁定 / 文件不存在 / 无法访问 —— 先探测再枚举，不把可删打开误报成锁定 |
| 分级拆锁     | `L0` 常规操作 → `L1` POSIX 语义删 → `L2` 关闭远程句柄 → `L4` 终止进程 → `L5` 重启后执行，能低级别解决绝不升级             |
| 文件操作     | 解锁 / 解锁并删除 / 改名 / 移动 / 复制，支持批量与递归目录（先预检汇总确认，再统一执行）                                  |
| 精准控进程   | 占用进程列表支持右键「定位进程文件 / 复制路径 / 复制 PID / 结束该进程…」，经 worker 映像核验与二次确认后执行              |
| 内置黑名单   | 系统关键路径、核心 DLL、引导链、页面文件、注册表配置单元等硬性保护，含 `FILE_ID` 防硬链接绕过，`--force` 不可关闭         |
| 多语言与外观 | 简体中文 / 繁体（台湾、香港、澳门）/ 英文与跟随系统 / 浅色 / 深色即时切换，支持高 DPI                                     |
| 命令行与深扫 | 完整 CLI（支持 `--json` 与 0–8 语义退出码）；普通权限可 L1 浅扫，按需提权 L2 深扫                                         |

## 使用方式

### 图形界面

直接以**普通权限**双击运行（不要长期勾选"以管理员身份运行"，否则 Win10/11 的 UIPI 会拦截资源管理器拖放）。拖入文件或文件夹即自动浅扫；只有点击「管理员深扫」、写操作或右键「结束该进程…」时才会按需弹 UAC 并复用提权 worker（空闲 5 分钟自动退出）。

### 命令行（CLI）

单文件版将命令中的 `Unlocker.exe` 替换为 `Unlocker-Single.exe` 即可：

| 命令                                     | 说明                                     |
| ---------------------------------------- | ---------------------------------------- |
| `Unlocker.exe --list <路径...>`          | 只读列出占用者（免提权）                 |
| `Unlocker.exe --list --json <路径...>`   | 机器可读 JSON 输出                       |
| `Unlocker.exe /u <路径...>`              | 仅解锁（关闭句柄）                       |
| `Unlocker.exe /d <路径...>`              | 解锁并删除                               |
| `Unlocker.exe /r <新名> <路径>`          | 解锁并改名                               |
| `Unlocker.exe /m <目标目录> <路径...>`   | 解锁并移动                               |
| `Unlocker.exe /c <目标目录> <路径...>`   | 解锁并复制                               |
| `Unlocker.exe --install` / `--uninstall` | 添加或移除当前用户右键菜单（无需管理员） |
| `Unlocker.exe --version` / `--help`      | 输出版本号与协议号，或查看完整帮助       |

常用附加选项：

- `--force`：允许在解锁失败时升级到终止占用进程（**不能**绕过黑名单）
- `--reboot`：解锁失败时排队到下次重启执行（`PendingFileRenameOperations`）
- `--quiet`：静默运行且禁止一切 UAC 与确认弹窗（需要提权返回 `8`，需要确认返回 `7`）

退出码：`0` 成功 / `1` 参数错误 / `2` 未找到占用者 / `3` 权限不足 / `4` 黑名单拦截 / `5` 解锁失败 / `6` 需要重启 / `7` 需要确认但 quiet / `8` 需要提权但 quiet。

## 安全模型与已知边界

详细威胁模型见 [SECURITY.md](SECURITY.md)，核心设计边界如下：

- **纯用户态、无驱动**：不安装驱动或系统服务，因此无法绕过文件系统过滤驱动或受保护进程（PPL），此类情况会如实报告「驱动锁定」或「受保护」。
- **最小权限与三重校验**：GUI 保持中完整性（`asInvoker`），提权操作由同一 exe 的 `--worker` 身份经命名管道执行；管道 SACL/DACL 限制访问，并对客户端执行 PID + 映像路径 + 创建时间三重校验，且仅开放白名单 op（`hello/ping/scan/unlock/delete/rename/move/copy/reboot/kill/cancel/shutdown`）。
- **worker 端权威裁决**：路径归一化、黑名单裁决、进程映像防复用核验及 Confirm 弹窗均在提权侧独立执行，不信任 UI 传参；内置规则表带构建期 CRC 自检，校验失败自动进入 **fail-closed（全表拒绝）**。
- **刻意不做的能力**：
  - 不实现远程卸载 DLL 映像（Level 3）：跨进程注入 `FreeLibrary` 极易触发安全软件误报且易导致宿主进程崩溃，映像占用统一提示结束进程或重启后删除。
  - 仅支持 Windows 10 / 11 x64；右键菜单采用免安装的 HKCU 注册表 verb，在 Windows 11 新版右键菜单中位于「显示更多选项」内。
  - CLI 不暴露独立 `--kill <PID>` 参数，单进程终止仅通过 GUI 进程列表右键菜单触发。

## 从源码构建与测试

环境要求：**Visual Studio 2022**（含 C++ 桌面工作负载）、**CMake ≥ 3.20**、**Windows 10 / 11 SDK**、**Python 3**。

```bat
:: 常规构建（动态 CRT）+ 单元测试，产物在 build\Release\
build.cmd

:: 单文件版（静态 CRT），产物在 build-single\Release\
build.cmd single
```

运行回归测试与产物校验：

```bat
:: 黑名单裁决、规则去重、重解析点与 fail-closed（40 项）
build\Release\policy_tests.exe

:: 命名管道、协议 v4、受控 kill 与畸形帧（20 项）
build\Release\ipc_tests.exe

:: 目录子树占用与解锁改名（9 项）
build\Release\subtree_tests.exe

:: PE / 静态 CRT / 图标 / 版本编码 / CLI 冒烟强校验
python tools\verify_release.py build-single\Release\Unlocker.exe
```

真机 UAC 交互验证（取消 UAC、会话复用、右键结束进程、空闲自退与跨用户提权）请参考 [docs/RELEASE_CHECKLIST.md](docs/RELEASE_CHECKLIST.md) 并运行 `tools\uac_verify.ps1`。

## 目录结构

```text
src/core/      句柄扫描、路径归一化、黑名单裁决、分级拆锁、文件操作、重启调度（纯逻辑库）
src/common/    NTAPI 封装、字符串、日志、错误映射与 5 地区多语言表
src/ipc/       JSON 编解码、命名管道协议（v4）与提权 worker
src/ui/        Win32 前端（MainWindow / UiRenderer / UiController / SettingsDialog / ShellPromptDialog / Theme）
src/shell/     HKCU 资源管理器右键菜单注册
src/cli/       命令行入口与 JSON 输出
tools/         规则 CRC / 图标 / 语言表生成、MakeLock 造锁工具、verify_release.py 与 uac_verify.ps1
tests/         policy / ipc / subtree 三套自动化回归
docs/          界面截图与发布验收清单
```

## 贡献与许可

- 更新历史见 [CHANGELOG.md](CHANGELOG.md)，参与开发请先阅读 [CONTRIBUTING.md](CONTRIBUTING.md)。
- 安全漏洞请通过 [SECURITY.md](SECURITY.md) 私下报告，不要提交公开 Issue。
- 本项目采用 [MIT](LICENSE) 许可证。工具具备关闭句柄、结束进程与删除文件能力，建议先在测试目录或虚拟机中验证。
