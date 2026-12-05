<#
.SYNOPSIS
  把 Agent 与安装/卸载脚本推到 SD 卡，文件名必须是 8.3 短名。

.DESCRIPTION
  板子的 FATFS 没开长文件名（VFAT LFN），所以写到卡上的文件名不能超过
  8.3：sta.exe / inst.ps1 / uninst.ps1。

  源文件：
    dist\agent\SmartTerminalAgent.exe  ->  <Drive>:\agent\sta.exe
    install-windows.ps1                ->  <Drive>:\agent\inst.ps1
    uninstall-windows.ps1              ->  <Drive>:\agent\uninst.ps1

  最后打印每个文件的字节数，可与 GET /agent/sta.exe 的 Content-Length 对账。

.PARAMETER Drive
  SD 卡盘符，如 E: 或 E:\。

.PARAMETER SourceDir
  可选。exe 所在目录，默认脚本同目录下的 dist\agent。

.EXAMPLE
  .\push-agent-to-sd.ps1 -Drive E:
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Drive,

    [string]$SourceDir
)

$ErrorActionPreference = 'Stop'

$Drive = $Drive.Trim().TrimEnd('\')
if ($Drive -notmatch '^[A-Za-z]:$') {
    throw "Drive 非法：'$Drive'。应形如 E:（只要盘符，不要路径）。"
}
if (-not (Test-Path -LiteralPath "$Drive\")) {
    throw "盘符不存在：$Drive\。请确认 SD 卡已插入并分配了盘符。"
}

$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $SourceDir) {
    $SourceDir = Join-Path $Here 'dist\agent'
}
if (-not (Test-Path -LiteralPath $SourceDir)) {
    throw "找不到 exe 目录：$SourceDir。请先打包出 dist\agent\SmartTerminalAgent.exe。"
}

$DestDir = Join-Path "$Drive\" 'agent'
New-Item -ItemType Directory -Force -Path $DestDir | Out-Null

$files = @(
    @{ Source = (Join-Path $SourceDir 'SmartTerminalAgent.exe'); Dest = 'sta.exe';    Desc = 'Agent 主程序' },
    @{ Source = (Join-Path $Here 'install-windows.ps1');          Dest = 'inst.ps1';   Desc = '安装脚本' },
    @{ Source = (Join-Path $Here 'uninstall-windows.ps1');        Dest = 'uninst.ps1'; Desc = '卸载脚本' }
)

Write-Host "目标目录：$DestDir" -ForegroundColor Cyan

foreach ($item in $files) {
    if (-not (Test-Path -LiteralPath $item.Source -PathType Leaf)) {
        throw "找不到源文件：$($item.Source)"
    }
    $target = Join-Path $DestDir $item.Dest
    Copy-Item -LiteralPath $item.Source -Destination $target -Force

    $bytes = (Get-Item -LiteralPath $target).Length
    Write-Host ("{0,-12} {1,10} 字节  ({2})" -f $item.Dest, $bytes, $item.Desc) -ForegroundColor Green

    # 8.3 检查：主名 <= 8、扩展名 <= 3，且只有一个点
    $leaf = Split-Path -Leaf $target
    if ($leaf -notmatch '^[^.]{1,8}\.[^.]{1,3}$') {
        throw "文件名不符合 8.3 短名：$leaf（板子 FATFS 不支持长文件名）"
    }
}

Write-Host ''
Write-Host '核对：GET /agent/sta.exe 的 Content-Length 应与上面 sta.exe 的字节数一致。' -ForegroundColor Yellow
Write-Host '在目标 Windows 上：进入 SD 卡 agent 目录，执行 .\inst.ps1 -Board ... -Id ... -Token ...' -ForegroundColor Yellow
