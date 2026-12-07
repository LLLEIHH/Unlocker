# Unlocker 发布验收清单（Release Checklist）

发布新版本（推 `v*` tag）前，需完成**自动化门禁**与**真机 UAC 人工验收**两部分。

---

## 一、自动化门禁（CI 与本地一致）

- [ ] **常规构建与单元测试**（`cmd /c build.cmd`）：0 warning / 0 error，三套回归全绿：
  - `build\Release\policy_tests.exe`（规则防重复、黑名单、重解析点、fail-closed）
  - `build\Release\ipc_tests.exe`（管道 SACL、协议版本握手、op 白名单、受控 `kill`、畸形帧）
  - `build\Release\subtree_tests.exe`（目录子树锁与解锁改名）
- [ ] **单文件版静态 CRT 构建**（`cmd /c build.cmd single`）：0 warning / 0 error
- [ ] **发布产物强校验**（`python tools/verify_release.py dist/Unlocker-Single.exe`）：
  - PE 架构 `AMD64`、子系统 `WINDOWS_GUI`
  - 导入表无 `vcruntime*` / `msvcp*` / `ucrtbase`（纯静态 CRT）
  - 资源表存在图标 `RT_GROUP_ICON(101)` 与 `asInvoker` Manifest
  - CLI 冒烟通过：`--version`（exit 0）、`--worker`（exit 2）、`/d --quiet --json C:\Windows\System32`（exit 4 + 合法 JSON）
- [ ] **校验和与溯源**：Release 附带 `SHA256SUMS.txt` 与 GitHub Build Provenance Attestation

---

## 二、真机 UAC 集成验收（半自动辅助：`tools\uac_verify.ps1`）

由于 Windows UAC 安全桌面不可由脚本绕过，发版前在真实 Win10/Win11 桌面进入仓库根目录后运行一次：

```powershell
# PowerShell 7+
pwsh -ExecutionPolicy Bypass -File tools\uac_verify.ps1

# 或 Windows PowerShell 5.1
powershell -ExecutionPolicy Bypass -File tools\uac_verify.ps1
```

核对以下 6 项核心场景：

| 编号 | 场景 | 预期结果 | 通过 |
| --- | --- | --- | --- |
| **T32** | 取消 UAC | 点击「管理员深扫」后在 UAC 点「否」：提示可重试、按钮恢复可点、界面不卡死、无残留 `--worker` | [ ] |
| **T33** | 会话复用 | 批准一次 UAC 后连续执行「深扫 + 解锁并删除」：不重复弹 UAC，日志仅 1 次 `worker 已就绪` | [ ] |
| **T-Kill** | 右键结束进程 | 进程列表右键 `MakeLock.exe` →「结束该进程…」→ worker 弹确认框点「是」→ 写入 `KILL-PROC` 审计并自动刷新为「可操作」 | [ ] |
| **T34** | 空闲 5 分钟自退 | 批准 UAC 后静置超过 5 分钟：日志出现 `空闲超过 5 分钟，worker 自行退出`；再次操作可透明重拉 | [ ] |
| **T48** | 手动提权启动 | 右键「以管理员身份运行」启动 GUI：顶部出现降权建议横幅，写操作本地直连不重复弹 UAC | [ ] |
| **T52** | 跨用户提权 | 标准用户账户登录，触发 UAC 输入管理员账户凭据：DACL 放行 `UI_SID`，管道握手与写操作成功 | [ ] |

---

## 三、代码签名配置说明（GitHub Actions Secrets）

[.github/workflows/release.yml](../.github/workflows/release.yml) 支持**条件化代码签名**（未配置 Secrets 时自动跳过，不阻塞 PR 与 fork 构建）。任选其一配置到仓库 Secrets 即可自动生效：

1. **方案 A（推荐）：Azure Trusted Signing**
   - `AZURE_CLIENT_ID`、`AZURE_TENANT_ID`、`AZURE_CLIENT_SECRET`
   - `TRUSTED_SIGNING_ENDPOINT`、`TRUSTED_SIGNING_ACCOUNT`、`TRUSTED_SIGNING_CERT_PROFILE`
2. **方案 B：标准 PFX 代码签名证书**
   - `CODESIGN_PFX_BASE64`（Base64 编码的 `.pfx` 文件）
   - `CODESIGN_PFX_PASSWORD`（证书密码）
   - 签名采用 `SHA256` 摘要与 RFC3161 时间戳（`http://timestamp.digicert.com`），签后强制执行 `signtool verify /pa /v` 验收。
