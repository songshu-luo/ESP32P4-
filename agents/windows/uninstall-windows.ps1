<#
.SYNOPSIS
  卸载 Windows 指标 Agent。

.DESCRIPTION
  停止并删除计划任务 SmartTerminalAgent，然后清理安装目录。
  默认保留 C:\ProgramData\SmartTerminal\agent.env（里面是设备 token，
  重装时不用再向部署者要）；加 -PurgeToken 连 token 一起删干净。

  这是计划任务，不是服务，services.msc 里本来就不会出现。

.EXAMPLE
  .\uninstall-windows.ps1

.EXAMPLE
  .\uninstall-windows.ps1 -PurgeToken
#>
[CmdletBinding()]
param(
    [switch]$PurgeToken,
    [string]$TaskName = 'SmartTerminalAgent'
)

$ErrorActionPreference = 'Stop'

$ProgramDataDir = if ($env:ProgramData) { $env:ProgramData } else { 'C:\ProgramData' }
$InstallDir = Join-Path $ProgramDataDir 'SmartTerminal'
$EnvPath = Join-Path $InstallDir 'agent.env'

# ---------------------------------------------------------------- 停任务

# 任务不存在时 schtasks 会返回非 0，这里有意忽略（卸载要幂等）
& schtasks.exe /End /TN $TaskName 2>$null | Out-Null
& schtasks.exe /Delete /TN $TaskName /F 2>$null | Out-Null
Start-Sleep -Milliseconds 500
Write-Host "计划任务 $TaskName 已停止并删除（若原本存在）" -ForegroundColor Green

# ---------------------------------------------------------------- 清目录

if (-not (Test-Path -LiteralPath $InstallDir)) {
    Write-Host "安装目录不存在：$InstallDir（无需清理）"
    return
}

if ($PurgeToken) {
    Remove-Item -LiteralPath $InstallDir -Recurse -Force
    Write-Host "已删除整个目录（含 agent.env 与设备 token）：$InstallDir" -ForegroundColor Green
} else {
    # 保留 agent.env，只删 exe / 日志 / 其它残留
    Get-ChildItem -LiteralPath $InstallDir -Force | Where-Object {
        $_.Name -ne 'agent.env'
    } | ForEach-Object {
        Remove-Item -LiteralPath $_.FullName -Recurse -Force
    }
    Write-Host "已删除程序与日志，保留配置：$EnvPath" -ForegroundColor Green
    Write-Host '如需把设备 token 也一起清除，重新执行并加 -PurgeToken。' -ForegroundColor Yellow
}

Write-Host ''
Write-Host '卸载完成。'
