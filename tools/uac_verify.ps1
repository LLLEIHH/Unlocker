# Unlocker 真机 UAC 集成验收辅助脚本（PowerShell 5.1+）
# 负责自动准备隔离锁文件、启动 MakeLock.exe，并在人工完成 UAC 操作后自动检索 unlocker.log 断言结果。
# 用法：powershell -ExecutionPolicy Bypass -File tools\uac_verify.ps1 [-ExePath build-single\Release\Unlocker.exe]

param(
    [string]$ExePath = ""
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($ExePath)) {
    $candidates = @(
        (Join-Path $repoRoot "dist\Unlocker-Single.exe"),
        (Join-Path $repoRoot "build-single\Release\Unlocker.exe"),
        (Join-Path $repoRoot "build\Release\Unlocker.exe")
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { $ExePath = $c; break }
    }
}
$makeLock = Join-Path $repoRoot "build\Release\MakeLock.exe"

if (-not (Test-Path $ExePath)) {
    Write-Error "未找到 Unlocker 可执行文件，请先执行 build.cmd 或 build.cmd single，或通过 -ExePath 指定路径。"
    exit 1
}
if (-not (Test-Path $makeLock)) {
    Write-Error "未找到 $makeLock，请先执行 build.cmd 构建测试工具。"
    exit 1
}

$logPath = Join-Path $env:LOCALAPPDATA "Unlocker\unlocker.log"
# 每次验收使用独立时间戳+PID目录，避免上次中断残留的 MakeLock 句柄导致文件冲突
$verifyDir = Join-Path $env:TEMP ("UnlockerVerify_" + (Get-Date -Format "yyyyMMdd_HHmmss") + "_" + $PID)
New-Item -ItemType Directory -Force -Path $verifyDir | Out-Null

function Get-LogLineCount {
    if (Test-Path $logPath) {
        return @(Get-Content -Path $logPath -Encoding UTF8).Count
    }
    return 0
}

function Get-NewLogLines([int]$fromLine) {
    if (-not (Test-Path $logPath)) { return @() }
    $all = @(Get-Content -Path $logPath -Encoding UTF8)
    if ($fromLine -ge $all.Count) { return @() }
    return @($all[$fromLine..($all.Count - 1)])
}

function Start-LockTarget([string]$filePath, [int]$seconds = 180) {
    Set-Content -Path $filePath -Value "unlocker uac verification payload" -Encoding UTF8
    $proc = Start-Process -FilePath $makeLock -ArgumentList "`"$filePath`" $seconds" -PassThru -WindowStyle Hidden
    Start-Sleep -Milliseconds 400
    if ($proc.HasExited) {
        throw "MakeLock.exe 提前退出（退出码 $($proc.ExitCode)），无法锁定 $filePath"
    }
    return $proc
}

$spawned = New-Object System.Collections.ArrayList

try {
    Write-Host "============================================================" -ForegroundColor Cyan
    Write-Host " Unlocker 真机 UAC 集成验收辅助脚本" -ForegroundColor Cyan
    Write-Host " 被测程序: $ExePath"
    Write-Host " 日志路径: $logPath"
    Write-Host " 测试目录: $verifyDir"
    Write-Host "============================================================`n" -ForegroundColor Cyan

    $existing = @(Get-Process -Name "Unlocker*" -ErrorAction SilentlyContinue)
    if ($existing.Count -gt 0) {
        Write-Host "[提示] 检测到已有 Unlocker 进程在运行（PID: $(($existing.Id) -join ', ')），建议先关闭它们再按提示执行 T32/T33，以免复用旧会话。`n" -ForegroundColor Yellow
    }

    # 造两份排他锁：一份给 T32/T33 解锁删除，一份给 T-Kill 右键结束进程
    $fileReuse = Join-Path $verifyDir "t32_t33_locked.txt"
    $fileKill  = Join-Path $verifyDir "tkill_locked.txt"
    $p1 = Start-LockTarget $fileReuse 300
    [void]$spawned.Add($p1)
    $p2 = Start-LockTarget $fileKill 300
    [void]$spawned.Add($p2)

    Write-Host "[已就绪] MakeLock 锁源进程："
    Write-Host "  - PID $($p1.Id) 锁定 $fileReuse"
    Write-Host "  - PID $($p2.Id) 锁定 $fileKill`n"

    $logStart = Get-LogLineCount

    Write-Host "请按顺序执行以下手工验证（完成后按 Enter 校验日志）：" -ForegroundColor Yellow
    Write-Host "  1) [T32 取消 UAC]  已自动打开 Unlocker（载入两个测试文件）。"
    Write-Host "     点击「管理员深扫」，在 UAC 弹窗点「否」，确认界面恢复可点击且不卡死。"
    Write-Host "  2) [T33 会话复用]  再次点击「管理员深扫」并点「是」批准 UAC；"
    Write-Host "     然后选中 t32_t33_locked.txt 点击「解锁并删除」，确认不再重复弹 UAC。"
    Write-Host "  3) [T-Kill 右键结束] 选中 tkill_locked.txt，在下方进程列表右键 MakeLock.exe -> 「结束该进程…」，"
    Write-Host "     在 worker 确认框点「是」，确认文件列表自动刷新为「可操作」。"
    Write-Host "  4) 完成后关闭 Unlocker 窗口，回到终端按 Enter 查看自动断言。`n"

    Start-Process -FilePath $ExePath -ArgumentList "`"$fileReuse`" `"$fileKill`""
    Read-Host "完成以上步骤并关闭 Unlocker 后，按 Enter 开始校验"

    $lines = @(Get-NewLogLines $logStart)
    $workerReadyCount = @($lines | Where-Object { $_ -match "worker 已就绪" }).Count
    $handshakeCount   = @($lines | Where-Object { $_ -match "握手完成，协议版本" }).Count
    $killAuditCount   = @($lines | Where-Object { $_ -match "KILL-PROC" -and $_ -match "ALLOW" }).Count

    Write-Host "`n=== 日志与状态断言 ===" -ForegroundColor Cyan
    Write-Host ("  [INFO] 新增日志行数: {0}" -f $lines.Count)

    if ($workerReadyCount -eq 1 -and $handshakeCount -eq 1) {
        Write-Host "  [PASS] T33 会话复用：整个会话仅拉起 1 次 worker 并完成 1 次握手" -ForegroundColor Green
    } else {
        Write-Host ("  [WARN] worker 就绪={0}, 握手={1}（若期间重启过多次可核对日志）" -f $workerReadyCount, $handshakeCount) -ForegroundColor Yellow
    }

    if (-not (Test-Path $fileReuse)) {
        Write-Host "  [PASS] T33 解锁并删除：$fileReuse 已从磁盘删除" -ForegroundColor Green
    } else {
        Write-Host "  [FAIL] T33 目标文件仍然存在: $fileReuse" -ForegroundColor Red
    }

    if ($p2.HasExited -and $killAuditCount -ge 1) {
        Write-Host "  [PASS] T-Kill 右键结束进程：MakeLock (PID $($p2.Id)) 已退出且写入 KILL-PROC ALLOW 审计" -ForegroundColor Green
    } else {
        Write-Host ("  [FAIL] T-Kill 未通过：HasExited={0}, killAudit={1}" -f $p2.HasExited, $killAuditCount) -ForegroundColor Red
    }

    Write-Host "`n其余独立项请参考 docs\RELEASE_CHECKLIST.md 完成（T34 5分钟空闲自退 / T48 管理员启动横幅 / T52 跨用户提权）。"
} finally {
    foreach ($p in $spawned) {
        if ($p -and -not $p.HasExited) {
            Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
        }
    }
    Remove-Item -Path $verifyDir -Recurse -Force -ErrorAction SilentlyContinue
}
