# 更新记录

格式参考 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，版本号遵循语义化版本。

## [1.0.0] - 2026-12-07

### 新增

- **进程列表右键菜单与受控单进程结束**：支持在占用进程列表右键「定位进程文件 / 复制进程路径 / 复制 PID / 结束该进程…」，新增协议 v4 `kill` 白名单 op；worker 端强制执行映像路径核验（防 PID 复用）、关键进程与黑名单拦截、二次确认及审计日志。
- **发布校验与真机 UAC 验收体系**：新增零依赖产物校验脚本 `tools/verify_release.py`（校验 PE32+ / 静态 CRT 导入表 / 图标资源 / `RT_VERSION` 中文编码 / `asInvoker` Manifest / CLI 冒烟）、真机 UAC 辅助脚本 `tools/uac_verify.ps1` 与 `docs/RELEASE_CHECKLIST.md`；Release 工作流接入可选代码签名（Azure Trusted Signing / PFX）、`SHA256SUMS.txt` 与 SLSA 构建溯源。

### 变更

- **Win32 前端模块化重构**：将原单体 `MainWindow.cpp` 拆分为 `UiState.h`、`UiRenderer`、`UiController`、`SettingsDialog`、`ShellPromptDialog` 与精简后的 `MainWindow.cpp`。
- **拆锁与保护加固**：批量扫描改用 `ScanBatch` 单次系统句柄快照、替换 `TerminateThread` 为异步协作超时、`PolicyGuard` 引入读写锁与受保护目录祖先防误删、增加目标路径 `EvaluateDestination` 裁决；移除遗留的 `UnlockerShell.dll` COM 扩展目标（卸载清理逻辑保留）。

### 修复

- 修复 `Resource.rc` 缺少 `#pragma code_page(65001)` 导致任务管理器与文件属性页中文描述乱码的问题。
- 修复全量代码审查发现的 UI 回调、并发关闭、命名管道字节流帧同步、符号链接解析、重命名/复制边界及 `PendingFileRenameOperations` 读取等多处缺陷；回归测试扩充至 `40 / 20 / 9` 项全绿。

## [0.9.0] - 2026-11-07

### 新增

- **Win32 界面重做**：自绘标题栏与窗口按钮、卡片式双列表、深色模式、高 DPI 缩放、
  键盘 Tab 焦点链；窗口圆角、最大化补偿、深色标题一并跟进
- **多语言**：简体中文 / 繁体（台湾、香港、澳门）/ 英文，设置窗口内即时切换；
  繁体按各地用语区分（檔案 / 資料夾 / 處理程序 / 控制代碼，港澳用「網絡 / 保安軟件」）
- **外观切换**：设置里可选「跟随系统 / 浅色 / 深色」，立即生效并记住选择
- **设置窗口**：语言下拉、资源管理器右键菜单开关、关于（版本号 / MIT / GitHub 链接）
- **资源管理器右键菜单**：右键文件 / 文件夹 / 文件夹空白处会出现「Unlocker 解锁占用」，
  点击后把选中路径交给 GUI 并自动扫描。实现走 HKCU 的注册表 verb（`*` / `Directory` /
  `Directory\Background`），不加载 DLL、不需要管理员，单文件版同样可用。
  首次启动询问一次是否添加，之后可在设置里随时开关；菜单文字跟随界面语言。

### 变更

- `--install` / `--uninstall` 改为当前用户级（不再需要管理员）；卸载时顺带清理
  旧版 COM 扩展（`UnlockerShell.dll`）在 CLSID 与 `shellex\ContextMenuHandlers` 下的残留。
- 交付改为 **Win32 单文件版**（`Unlocker-Single.exe`，静态 CRT）；WinUI 3 前端与自解压引导器移除，
  发布流程（`.github/workflows/release.yml`）同步切换。

### 移除

- **WinUI 3 前端（`winui/`）**：不再维护，整目录删除；`build.cmd winui`、CMake 的
  `UNLOCKER_BUILD_WINUI` 目标、`tools/check-winui-output.py` 一并移除。
- **自解压引导器（`src/bundle/`）**：只为打包 WinUI 产物而存在，随 WinUI 一起删除；
  `tools/make_bundle.py` 同步移除。单文件交付统一走静态 CRT 的 `Unlocker-Single.exe`。
- 历史代码仍可在 git 历史（v0.9.0 之前）中取回。

### 文档

- README 校正：下载产物名与体积、五种语言与外观切换、右键菜单、构建命令（`build.cmd single`）、
  目录结构；截图换成当前 Win32 界面（含深色 / 繁中 / 设置 / 右键菜单）。
- 新增的 `Theme.*`、`LangTable.cpp`、`ShellIntegration.*`、`tools/gen_lang.py` 纳入版本控制
  （CMake 早已引用，之前漏提交会直接编不过）。

## [0.8.1] - 2026-11-06

### 修复

- **目录扫不出占用、却又改不了名**：重命名或删除目录时，Windows 会连带检查整棵子树——只要目录里
  有任何对象被打开就返回 `ACCESS_DENIED`；而扫描只比对目录自身的路径，于是出现"扫不出占用，
  实际一动就失败"。现在目录默认按子树匹配（命中"等于目标"或"目标\ 前缀"），状态如实报"已锁定"，
  占用者后面标注命中的子项（如 `[子项 主图]`）
- **解锁 / 改名对目录无效**：`FileOps` 的解锁、改名、移动、删除对目录改走子树模式，失败信息带上
  具体子项与持有进程，不再只回一句"拒绝访问"
- 新增回归用例 `tests/subtree_tests.cpp`：以 MakeLock 作跨进程锁源，断言扫描能报出子项占用、
  改名必被拒（复现原故障）、`FileOps::Rename` 能自行松开子树并改名成功

## [0.8.0] - 2026-10-24

首个公开版本。

### 新增

- **占用诊断**：枚举系统句柄定位占用进程，区分 8 种占用状态（可操作 / 已打开 / 已锁定 / 映像占用 /
  权限不足 / 驱动锁定 / 文件不存在 / 无法访问），并把"看不到的占用者"如实标出来
- **分级解锁** L0→L1→L2→L4：能在低级别解决就不动高级别，映像占用会明确告知只能结束进程或重启后删除
- **安全操作**：解锁后删除 / 改名 / 移动 / 复制，支持批量与递归目录；破坏性操作前二次确认
- **黑名单兜底**：内置规则表（系统关键路径、页面文件、注册表配置单元等）不可关闭，
  CRC 自检失败即 fail-closed
- **提权 worker**：命名管道 + 三重身份校验，GUI 以普通权限运行，只在写盘/深扫时拉起
- **WinUI 3 前端**：亚克力背景、自定义标题栏、跟随系统深浅色、键盘加速键、窗口位置记忆
- **中英双语**：系统为中文（含港澳台）默认简中，否则英文；右上角 ZH/EN 即时切换
- **单文件版** `Unlocker-Portable.exe`：自解压引导器，28 MB，静态 CRT，不依赖 VC++ 运行库；
  启动前全量校验文件哈希，不匹配自动重新解压
- **右键菜单扩展**（x64）与 **CLI**（退出码 0-8）

### 已知限制

- Level 3（卸载映像）未实现，映像占用只能结束进程或重启
- 纯用户态，内核态持有的锁无法窥探，只能报告"驱动锁定"
- 只构建了 x64；x86 的右键菜单扩展需要单独编译
- 没有代码签名，杀软可能对行为做启发式告警
