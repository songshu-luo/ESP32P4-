<#
.SYNOPSIS
  安装 Windows 指标 Agent（纯 HTTP + 设备 token）。

.DESCRIPTION
  做四件事：
    1. 把 SmartTerminalAgent.exe（或同目录的 sta.exe）拷到
       C:\ProgramData\SmartTerminal\
    2. 生成 C:\ProgramData\SmartTerminal\agent.env（UTF-8 无 BOM、LF）
    3. 用 icacls 把安装目录收紧到只有 SYSTEM 与 Administrators
    4. 注册开机计划任务 SmartTerminalAgent，以 SYSTEM 身份运行

  重要：这是「任务计划程序」里的计划任务，**不是 Windows 服务**，
  所以在 services.msc 里看不到。查看状态用 schtasks /Query。

  脚本可重复执行：会先删除旧任务、覆盖旧 exe，再重新创建。

.PARAMETER Board
  板子地址，如 http://192.168.0.100（不要带 /api/v1/ingest）。

.PARAMETER Id
  设备 ID，如 windows-a1b2c3；板子用它区分设备。

.PARAMETER Token
  32 位 hex 设备 token（板子 /api/v1/ingest 的 Bearer token）。

.PARAMETER ExePath
  可选。指定要安装的 exe；默认取脚本同目录的 SmartTerminalAgent.exe，
  找不到时回退到 sta.exe（SD 卡分发用的 8.3 短名）。

.EXAMPLE
  .\install-windows.ps1 -Board http://192.168.0.100 -Id windows-a1b2c3 `
      -Token 0123456789abcdef0123456789abcdef

.EXAMPLE
  # 从 SD 卡（E:）安装：先进入 E:\agent，再执行
  .\inst.ps1 -Board http://192.168.0.100 -Id windows-a1b2c3 -Token <32hex>
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Board,

    [Parameter(Mandatory = $true)]
    [string]$Id,

    [Parameter(Mandatory = $true)]
    [string]$Token,

    [string]$ExePath,

    [string]$TaskName = 'SmartTerminalAgent'
)

$ErrorActionPreference = 'Stop'

# ---------------------------------------------------------------- 参数校验

if ($TaskName -notmatch '^[A-Za-z0-9._-]+$') {
    throw "TaskName 非法：'$TaskName'。只允许字母、数字、点、下划线、短横线。"
}

$Board = $Board.Trim().TrimEnd('/')
if ($Board -notmatch '^https?://[^/\s]+$') {
    throw "Board 非法：'$Board'。需要形如 http://192.168.0.100（不要带路径）。"
}

if ($Id -notmatch '^[A-Za-z0-9][A-Za-z0-9._-]*$') {
    throw "Id 非法：'$Id'。只允许字母、数字、点、下划线、短横线，且以字母或数字开头。"
}

if ($Token -notmatch '^[0-9A-Fa-f]{32}$') {
    throw "Token 非法：必须是 32 位 hex（0-9 / a-f）。"
}

$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$ProgramDataDir = if ($env:ProgramData) { $env:ProgramData } else { 'C:\ProgramData' }
$InstallDir = Join-Path $ProgramDataDir 'SmartTerminal'
$EnvPath = Join-Path $InstallDir 'agent.env'
$LogPath = Join-Path $InstallDir 'logs\agent.log'

# 默认用同目录的 SmartTerminalAgent.exe；SD 卡上只有 sta.exe
if (-not $ExePath) {
    $ExePath = Join-Path $Here 'SmartTerminalAgent.exe'
    if (-not (Test-Path -LiteralPath $ExePath)) {
        $ExePath = Join-Path $Here 'sta.exe'
    }
}
if (-not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
    throw "找不到可安装的 exe：$ExePath（也没有同目录的 sta.exe）。请先执行 push-agent-to-sd.ps1 打包。"
}
$ExePath = (Resolve-Path -LiteralPath $ExePath).Path
# 装到 ProgramData 后统一叫 SmartTerminalAgent.exe（8.3 限制只针对 SD 卡上的
# sta.exe；装机目录没有这个限制，统一名字便于日志和排障时对照）
$DestExe = Join-Path $InstallDir 'SmartTerminalAgent.exe'

Write-Host "安装源：$ExePath" -ForegroundColor Cyan
Write-Host "安装到：$InstallDir" -ForegroundColor Cyan

# ---------------------------------------------------------------- 停旧任务

# 幂等：旧任务可能不存在，也可能正占着 exe 不让我们覆盖。
$savedEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'   # native stderr 在 Stop 下会被当成终止错误
& schtasks.exe /End /TN $TaskName 2>$null | Out-Null
& schtasks.exe /Delete /TN $TaskName /F 2>$null | Out-Null
$ErrorActionPreference = $savedEap
Start-Sleep -Milliseconds 500

# ---------------------------------------------------------------- 拷文件

New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $InstallDir 'logs') | Out-Null

# 旧版本可能以 sta.exe 落盘，清掉避免「任务跑 A、升级的是 B」
$staleExe = Join-Path $InstallDir 'sta.exe'
if ((Test-Path -LiteralPath $staleExe) -and ($staleExe -ne $ExePath)) {
    Remove-Item -LiteralPath $staleExe -Force -ErrorAction SilentlyContinue
}

if ($ExePath -ne $DestExe) {
    # 旧任务刚 /End，exe 可能还被占用几百毫秒，重试几次
    $copied = $false
    for ($i = 0; $i -lt 10; $i++) {
        try {
            Copy-Item -LiteralPath $ExePath -Destination $DestExe -Force
            $copied = $true
            break
        } catch {
            Start-Sleep -Milliseconds 500
        }
    }
    if (-not $copied) {
        throw "拷贝 exe 失败（文件被占用？）：$DestExe。请先 schtasks /End /TN $TaskName 再重试。"
    }
    Write-Host "已拷贝 exe：$DestExe" -ForegroundColor Green
} else {
    Write-Host "exe 已在安装位置，跳过拷贝：$DestExe" -ForegroundColor Green
}

# ---------------------------------------------------------------- 写配置

# 严格三行 KEY=VALUE；UTF-8 无 BOM、LF（Agent 与 Sender 都按 utf-8-sig 读，
# 但无 BOM 更干净，也避免某些工具把 BOM 当成第一行的一部分）。
$envText = "BOARD_URL=$Board`nDEVICE_ID=$Id`nTOKEN=$Token`n"
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText($EnvPath, $envText, $utf8NoBom)
Write-Host "已写入配置：$EnvPath（UTF-8 无 BOM，LF）" -ForegroundColor Green

# ---------------------------------------------------------------- ACL

# 用 SID 而不是名字：中文/英文系统上 Administrators 的显示名不同。
# /inheritance:r 去掉从 C:\ProgramData 继承来的 Users 权限。
# 注意：目录要带 (OI)(CI) 才能让以后新建的日志文件继承；文件不能带 (OI)(CI)，
# 否则 icacls 会把文件的 DACL 置空（实测：exe 连 SYSTEM 都跑不起来，任务 0x80070005）。
$SystemSid = '*S-1-5-18'
$AdminsSid = '*S-1-5-32-544'

& icacls.exe $InstallDir /inheritance:r `
    /grant:r "$($SystemSid):(OI)(CI)F" "$($AdminsSid):(OI)(CI)F" | Out-Null
if ($LASTEXITCODE -ne 0) {
    throw "icacls 收紧目录权限失败（exit=$LASTEXITCODE）：$InstallDir"
}

foreach ($d in (Get-ChildItem -LiteralPath $InstallDir -Recurse -Directory -ErrorAction SilentlyContinue)) {
    & icacls.exe $d.FullName /inheritance:r `
        /grant:r "$($SystemSid):(OI)(CI)F" "$($AdminsSid):(OI)(CI)F" | Out-Null
}

foreach ($f in (Get-ChildItem -LiteralPath $InstallDir -Recurse -File -ErrorAction SilentlyContinue)) {
    & icacls.exe $f.FullName /inheritance:r `
        /grant:r "$($SystemSid):F" "$($AdminsSid):F" | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "icacls 收紧文件权限失败（exit=$LASTEXITCODE）：$($f.FullName)"
    }
}

& icacls.exe $EnvPath /inheritance:r `
    /grant:r "$($SystemSid):F" "$($AdminsSid):F" | Out-Null
if ($LASTEXITCODE -ne 0) {
    throw "icacls 收紧配置文件权限失败（exit=$LASTEXITCODE）：$EnvPath"
}
Write-Host '已收紧 ACL：仅 SYSTEM 与 Administrators 完全控制' -ForegroundColor Green

# ---------------------------------------------------------------- 建任务

# schtasks 的 /TR 需要这样的命令行（含内嵌引号）：
#   "C:\ProgramData\SmartTerminal\SmartTerminalAgent.exe" --config "C:\ProgramData\SmartTerminal\agent.env"
# PowerShell 5.1 向原生 exe 传参时会重排引号，直接传字符串容易把 /TR 拆坏。
# 因此把这一条命令原样写进临时 .cmd 再执行，引号由 cmd 原样交给 schtasks。
$cmdPath = Join-Path $env:TEMP ("st-install-{0}.cmd" -f ([guid]::NewGuid().ToString('N')))
$taskLine = 'schtasks /Create /SC ONSTART /RU SYSTEM /TN {0} /TR "\"{1}\" --config \"{2}\"" /F' -f `
    $TaskName, $DestExe, $EnvPath
Set-Content -LiteralPath $cmdPath -Value @('@echo off', $taskLine) -Encoding ASCII

try {
    Write-Host "创建计划任务：$TaskName（开机启动，SYSTEM 身份）" -ForegroundColor Cyan
    # 单个参数交给 PowerShell 自动加引号；路径含空格也不会被 cmd 拆开
    & cmd.exe /d /c $cmdPath | Out-Null
    $createExit = $LASTEXITCODE
} finally {
    Remove-Item -LiteralPath $cmdPath -Force -ErrorAction SilentlyContinue
}
if ($createExit -ne 0) {
    throw "schtasks /Create 失败（exit=$createExit）。可在管理员 PowerShell 里手动执行：$taskLine"
}
Write-Host "计划任务 $TaskName 已创建（注意：services.msc 里看不到，它不是服务）" -ForegroundColor Green

# ---------------------------------------------------------------- 启动并检查

& schtasks.exe /Run /TN $TaskName | Out-Null
Start-Sleep -Seconds 2

$query = & schtasks.exe /Query /TN $TaskName /V /FO LIST 2>&1
Write-Host ''
Write-Host '----- schtasks /Query /V /FO LIST -----' -ForegroundColor DarkGray
foreach ($line in $query) { Write-Host $line }
Write-Host '---------------------------------------' -ForegroundColor DarkGray

# LastTaskResult 0/267009=正在运行，267011=尚未运行；其余视为失败线索
$resultText = $null
foreach ($line in $query) {
    # 英文 "Last Result:"，中文 "上次结果:"；解析不到时走下面的模块兜底
    if ("$line" -match '^\s*(Last Result|Last Task Result|上次结果|上次运行结果)\s*[:：]\s*(\S+)') {
        $resultText = $Matches[2]
        break
    }
}
$lastResult = $null
if ($resultText -and $resultText -match '^(0x[0-9A-Fa-f]+|\d+)') {
    $raw = $Matches[1]
    $lastResult = if ($raw -like '0x*') { [Convert]::ToInt32($raw, 16) } else { [int]$raw }
}

if ($null -eq $lastResult) {
    # 本地化输出没解析出来时，用 ScheduledTasks 模块兜底（不依赖语言）
    $info = Get-ScheduledTaskInfo -TaskName $TaskName -ErrorAction SilentlyContinue
    if ($info) { $lastResult = $info.LastTaskResult }
}

if ($null -ne $lastResult -and $lastResult -notin @(0, 267009, 267011, 267014)) {
    Write-Warning "任务已创建，但 LastTaskResult=$lastResult。请查看日志：$LogPath"
    Write-Warning "可手动重跑：schtasks /Run /TN $TaskName"
} else {
    Write-Host "已启动，约 2 秒后板子上应出现该设备（$Id）。" -ForegroundColor Green
}

Write-Host ''
Write-Host '后续：'
Write-Host "  日志：$LogPath（5 MB × 3 轮转）"
Write-Host "  状态：schtasks /Query /TN $TaskName /V /FO LIST"
Write-Host "  停止：schtasks /End /TN $TaskName"
Write-Host "  卸载：.\uninstall-windows.ps1（保留 token）或 -PurgeToken（连 token 一起删）"
