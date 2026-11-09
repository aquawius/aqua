<#
.SYNOPSIS
    采集侧"静默 / 混合引擎切换"压力测试：验证 marker 语义与切换时的稳定性。

.DESCRIPTION
    这个脚本需要人配合操作，因为要制造的真实条件是：

      1. **没有任何程序在放声音** → 采集端点进入 quiescent，由定时器 tick 驱动，
         服务端会发出 PT=98 零负载 marker（客户端应把它当作静音时间线推进，
         而不是丢包）；
      2. **周期点击音量滑块** → 混合引擎在"定时器驱动 / 实时驱动"之间切换，
         采集流重启，客户端看到时间线与序号跳变。

    脚本只采集数据，不判定对错；跑完打印关键计数器，原始日志留在 temp/e2e/。

    注意：只要有任何程序在放声音，条件 1 就不成立，marker 不会出现。

.PARAMETER SilenceSeconds
    第一阶段时长：保持完全静音（不播放任何声音）。

.PARAMETER ClickSeconds
    第二阶段时长：每约 5 秒点一次音量滑块。

.EXAMPLE
    .\scripts\capture_switch_stress.ps1
#>
[CmdletBinding()]
param(
    [int]$SilenceSeconds = 20,
    [int]$ClickSeconds = 60,
    [int]$TailSeconds = 15,
    [string]$BuildDir = '',
    [string]$Tag = 'switch',
    # 采集端点必须与播放端点分开：客户端自己的播放流（哪怕内容是静音）会让被采集的
    # 端点一直 active，端点不会进入 quiescent，marker 也就永远不会出现。
    [string]$CaptureDeviceId = '',
    [string]$PlaybackDeviceId = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $root 'cmake_build\windows-x64-debug\aqua_app\Debug'
}
$serverExe = Join-Path $BuildDir 'aqua_server_cli.exe'
$clientExe = Join-Path $BuildDir 'aqua_client_cli.exe'
foreach ($exe in @($serverExe, $clientExe)) {
    if (-not (Test-Path $exe)) { throw "not found: $exe" }
}
$out = Join-Path $root 'temp\e2e'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$stamp = Get-Date -Format 'MMdd-HHmmss'
$srvLog = Join-Path $out "server-$stamp-$Tag.log"
$cliLog = Join-Path $out "client-$stamp-$Tag.log"

function Show-Phase([string]$text, [int]$seconds) {
    Write-Host ''
    Write-Host ('=== ' + $text + ' (' + $seconds + 's) ===') -ForegroundColor Cyan
    for ($i = $seconds; $i -gt 0; --$i) {
        Write-Host ("`r    剩余 {0,3}s " -f $i) -NoNewline
        Start-Sleep -Seconds 1
    }
    Write-Host ''
}

$server = $null
$client = $null
try {
    Write-Host '启动服务端（采集 loopback，PCM）…'
    $server = Start-Process -FilePath $serverExe -ArgumentList @(
        '--ipv4', '127.0.0.1', '--ipv6', 'none',
        '--tcp-port', '50051', '--udp-port', '50000',
        '--codec', 'pcm', '--log-level', 'debug', '--log-file', $srvLog
        # 固定采集端点（可选）
        $(if ($CaptureDeviceId) { '--capture-device-id', $CaptureDeviceId } else { @() })
    ) -PassThru -WindowStyle Hidden
    Start-Sleep -Seconds 2
    Write-Host '启动客户端（UDP，开启 PacketStore 影子对账）…'
    $client = Start-Process -FilePath $clientExe -ArgumentList @(
        '--rpc-ip', '127.0.0.1', '--rpc-port', '50051',
        '--client-name', 'switch-probe', '--media-transport', 'udp',
        '--packet-store-audit', '--log-level', 'debug', '--log-file', $cliLog
        $(if ($PlaybackDeviceId) { '--playback-device-id', $PlaybackDeviceId } else { @() })
    ) -PassThru -WindowStyle Hidden
    Start-Sleep -Seconds 3

    Show-Phase '请关闭所有正在放声音的程序，保持完全静音' $SilenceSeconds
    Show-Phase '请每约 5 秒点一次音量滑块（拖动或单击都行）' $ClickSeconds
    Show-Phase '停止点击，再次保持静音' $TailSeconds
}
finally {
    if ($null -ne $client -and -not $client.HasExited) { Stop-Process -Id $client.Id -Force -ErrorAction SilentlyContinue }
    if ($null -ne $server -and -not $server.HasExited) { Stop-Process -Id $server.Id -Force -ErrorAction SilentlyContinue }
    Start-Sleep -Seconds 1
}

# ---- 汇总 ----
function Get-LastTotal([string]$file, [string]$pattern, [string]$field) {
    $line = (Select-String -Path $file -Pattern $pattern -ErrorAction SilentlyContinue | Select-Object -Last 1)
    if ($null -eq $line) { return $null }
    if ($line.Line -match ($field + '=(\d+)/')) { return [uint64]$matches[1] }
    return $null
}

# psa{} 是窗口计数（读后清零），必须逐行求和。
function Get-SumWindow([string]$file, [string]$field) {
    # 必须先截出 psa{...} 这一段：整行里还有 jb{} 的 fpush/push_ok，
    # 直接对整行匹配会把 fpush=831732 当成 push=831732，汇总立刻失真。
    $sum = 0L
    foreach ($m in (Select-String -Path $file -Pattern 'psa\{' -ErrorAction SilentlyContinue)) {
        $idx = $m.Line.IndexOf('psa{')
        if ($idx -lt 0) { continue }
        $close = $m.Line.IndexOf('}', $idx)
        if ($close -lt 0) { continue }
        $block = $m.Line.Substring($idx, $close - $idx + 1)
        if ($block -match ($field + '=(\d+)')) { $sum += [uint64]$matches[1] }
    }
    return $sum
}

Write-Host ''
Write-Host '=== 服务端（累计总数）===' -ForegroundColor Green
foreach ($f in @('sil_mk', 'qe', 'disc_ev', 'pos_invalid', 'cf', 'paced')) {
    $v = Get-LastTotal $srvLog 'dsp\{|capture\{' $f
    Write-Host ("  {0,-12} {1}" -f $f, $v)
}
$qst = (Select-String -Path $srvLog -Pattern 'capture\{' | Select-Object -Last 1)
if ($null -ne $qst -and $qst.Line -match 'qst=([\d/]+)') { Write-Host ("  {0,-12} {1}" -f 'qst(当前/最大)', $matches[1]) }
if ($null -ne $qst -and $qst.Line -match 'resume_gap_fr=(\d+)') { Write-Host ("  {0,-12} {1}" -f 'resume_gap_fr', $matches[1]) }
if ($null -ne $qst -and $qst.Line -match 'capgen=(\d+)') { Write-Host ("  {0,-12} {1}" -f 'capgen', $matches[1]) }
if ($null -ne $qst -and $qst.Line -match 'posepoch=(\d+)') { Write-Host ("  {0,-12} {1}" -f 'posepoch', $matches[1]) }

Write-Host ''
Write-Host '=== 客户端审计（窗口求和）===' -ForegroundColor Green
foreach ($f in @('push', 'ok', 'mis', 'hole', 'extmis', 'late', 'oow', 'mk', 'kind')) {
    Write-Host ("  {0,-12} {1}" -f $f, (Get-SumWindow $cliLog $f))
}
$jb = (Select-String -Path $cliLog -Pattern 'jb\{' | Select-Object -Last 1)
if ($null -ne $jb) {
    foreach ($f in @('csil', 'msil', 'play_age', 'arr2spk')) {
        if ($jb.Line -match (' ' + $f + '=([\d.]+)')) { Write-Host ("  {0,-12} {1}" -f $f, $matches[1]) }
    }
    foreach ($f in @('und_ev', 'fill_ep', 'drop_ep', 'skip', 'reanc')) {
        if ($jb.Line -match (' ' + $f + '=(\d+)/')) { Write-Host ("  {0,-12} {1}" -f $f, $matches[1]) }
    }
}
Write-Host ''
Write-Host "日志: $srvLog"
Write-Host "      $cliLog"
