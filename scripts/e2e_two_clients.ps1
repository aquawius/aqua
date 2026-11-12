#Requires -Version 7.0
<#
.SYNOPSIS
    按客户端编码的端到端验证：一台服务端同时服务 PCM 与 Opus 客户端。

.DESCRIPTION
    V4 P3 的核心场景：服务端只采集一次、只分帧一次，但为**每条流**各编一份。
    PCM 客户端要低延迟（每 5 ms 一帧 = 200 帧/秒，立体声 f32 是 1920 B/帧，被切成
    两个 datagram），Opus 客户端要省带宽（同样是 200 帧/秒，但每帧只有几十字节）。

    两者必须同时在线、互不串流：串流的症状是 PCM 客户端收到 Opus 包（尺寸校验失败、
    一直播静音），或 Opus 客户端收到 PCM 包（解码失败）。所以断言里既有"在播"，
    也有**每客户端的包率**——包率是流路由是否正确的直接证据：
      PCM  : ≈ 2 × 帧率（分片）
      Opus : ≈ 帧率

    跑完输出 PASS/FAIL；任何一条不满足都会以非零码退出。

.PARAMETER Seconds
    采样时长（秒）。太短会被启动静音和首个连接带偏。

.PARAMETER PacketDurationMs
    服务端的打包时长。必须对 PCM 和 Opus 都合法（2.5/5/10/20/40/60）。
    默认 5——PCM 的默认 2 ms 对 Opus 非法，那样第二条流会被正确拒绝。

.EXAMPLE
    pwsh -File scripts/e2e_two_clients.ps1
    pwsh -File scripts/e2e_two_clients.ps1 -Seconds 30 -PacketDurationMs 10
#>
[CmdletBinding()]
param(
    [int]$Seconds = 20,
    [double]$PacketDurationMs = 5,
    # 服务端数据源：queue（默认，一种帧长）或 ring（每条流可不同帧长）。
    [ValidateSet('queue', 'ring')][string]$DispatchSource = 'queue',
    # 第二个客户端请求的打包时长（ms）。0 = 不请求（跟服务端一致）。
    # 非 0 时必须配合 -DispatchSource ring，否则服务端会在握手阶段正确拒绝。
    [double]$SecondClientPacketMs = 0,
    [int]$ServerPort = 50091,
    [int]$UdpPort = 50092,
    [string]$BuildDir = 'cmake_build/windows-x64-debug/aqua_app/Debug',
    [string]$OutDir = 'temp/two-clients'
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Push-Location $repo
try {
    $serverExe = Join-Path $BuildDir 'aqua_server_cli.exe'
    $clientExe = Join-Path $BuildDir 'aqua_client_cli.exe'
    foreach ($exe in @($serverExe, $clientExe)) {
        if (-not (Test-Path $exe)) { throw "找不到 $exe（先构建 windows-x64-debug）" }
    }
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
    $stamp = Get-Date -Format 'HHmmss'
    $serverLog = Join-Path $OutDir "server-$stamp.log"
    $pcmLog = Join-Path $OutDir "pcm-$stamp.log"
    $opusLog = Join-Path $OutDir "opus-$stamp.log"

    Write-Host "服务端：PCM @ ${PacketDurationMs} ms（数据源 $DispatchSource），端口 $ServerPort"
    $srvArgs = @(
        '--ipv4', '0.0.0.0', '--ipv6', 'none',
        '--tcp-port', "$ServerPort", '--udp-port', "$UdpPort",
        '--codec', 'pcm', '--packet-duration-ms', "$PacketDurationMs",
        '--log-level', 'info', '--log-file', $serverLog)
    if ($DispatchSource -eq 'ring') { $srvArgs += '--dispatch-source=ring' }
    $server = Start-Process -FilePath $serverExe -ArgumentList $srvArgs -PassThru -WindowStyle Hidden
    Start-Sleep -Seconds 2

    Write-Host '客户端 A：不表态（跟随服务端 → PCM）'
    $pcm = Start-Process -FilePath $clientExe -ArgumentList @(
        '--rpc-ip', '127.0.0.1', '--rpc-port', "$ServerPort",
        '--client-name', 'pcm-a', '--media-transport', 'udp', '--playout-store',
        '--log-level', 'info', '--log-file', $pcmLog) -PassThru -WindowStyle Hidden
    Start-Sleep -Seconds 1

    if ($SecondClientPacketMs -gt 0) {
        Write-Host "客户端 B：请求 $SecondClientPacketMs ms（同一 codec，不同帧长）"
        $bArgs = @(
            '--rpc-ip', '127.0.0.1', '--rpc-port', "$ServerPort",
            '--client-name', 'dur-b', '--media-transport', 'udp', '--playout-store',
            '--log-level', 'info', '--log-file', $opusLog,
            "--request-packet-ms=$SecondClientPacketMs")
    } else {
        Write-Host '客户端 B：请求 Opus（同一帧几何）'
        $bArgs = @(
            '--rpc-ip', '127.0.0.1', '--rpc-port', "$ServerPort",
            '--client-name', 'opus-b', '--media-transport', 'udp', '--playout-store',
            '--log-level', 'info', '--log-file', $opusLog,
            '--request-codec=opus')
    }
    $opus = Start-Process -FilePath $clientExe -ArgumentList $bArgs -PassThru -WindowStyle Hidden

    Write-Host "采样 $Seconds 秒..."
    Start-Sleep -Seconds $Seconds
    foreach ($p in @($pcm, $opus, $server)) { if (-not $p.HasExited) { $p.Kill() } }
    Start-Sleep -Seconds 1

    function Get-Counter([string]$path, [string]$block, [string]$key) {
        $last = Get-Content $path | Where-Object { $_ -match 'diag:' } | Select-Object -Last 1
        if (-not $last) { return $null }
        $m = [regex]::Match($last, "$block\{[^}]*\}")
        if (-not $m.Success) { return $null }
        # 诊断里的计数是 total/window/count 或 total/window/rate 三段；取**第三段**
        # （当前速率）。取第一段会把累计值当成 pps，得到"7950 pps"这种荒诞结论。
        # 有的计数是三段（total/window/rate，如 rx/miss），有的是单值（累计值，如 play）。
        $v = [regex]::Match($m.Value, "$key=([0-9.]+)/([0-9]+)/([0-9.]+)")
        if ($v.Success) { return [double]$v.Groups[3].Value }
        $v = [regex]::Match($m.Value, "$key=([0-9.]+)")
        if ($v.Success) { return [double]$v.Groups[1].Value }
        return $null
    }

    $pcmPps = Get-Counter $pcmLog 'net' 'rx'
    $opusPps = Get-Counter $opusLog 'net' 'rx'
    $pcmPlay = Get-Counter $pcmLog 'psv' 'play'
    $opusPlay = Get-Counter $opusLog 'psv' 'play'
    $pcmMiss = Get-Counter $pcmLog 'psv' 'miss'
    $opusMiss = Get-Counter $opusLog 'psv' 'miss'
    $srvEnc = Get-Counter $serverLog 'dsp' 'enc'
    $srvBc = Get-Counter $serverLog 'dsp' 'bc'
    $srvDf = Get-Counter $serverLog 'dsp' 'df'
    $srvEf = Get-Counter $serverLog 'dsp' 'ef'

    # 期望包率 = 帧率 × 每帧分片数。PCM 每帧字节数由几何决定（48 kHz 立体声 f32 = 8 B/帧），
    # 超过 1400 B 就分片；Opus 一帧一个包。
    function Get-ExpectedPps([double]$durationMs, [bool]$isPcm) {
        $frameRate = 1000.0 / $durationMs
        if (-not $isPcm) { return $frameRate }
        $frames = [math]::Floor(48000 * $durationMs / 1000.0)
        $bytes = $frames * 8
        $frags = [math]::Ceiling($bytes / 1400.0)
        return $frameRate * $frags
    }
    $pcmDuration = $PacketDurationMs
    $bIsPcm = ($SecondClientPacketMs -gt 0)
    $bDuration = if ($bIsPcm) { $SecondClientPacketMs } else { $PacketDurationMs }
    $pcmExpect = Get-ExpectedPps $pcmDuration $true
    $bExpect = Get-ExpectedPps $bDuration $bIsPcm
    Write-Host ''
    Write-Host ("{0,-22} {1,12} {2,12}" -f '指标', 'PCM', 'Opus')
    Write-Host ("{0,-22} {1,12:N1} {2,12:N1}" -f '收包率 (pps)', $pcmPps, $opusPps)
    Write-Host ("{0,-22} {1,12:N0} {2,12:N0}" -f '播放帧', $pcmPlay, $opusPlay)
    Write-Host ("{0,-22} {1,12:N0} {2,12:N0}" -f '缺帧', $pcmMiss, $opusMiss)
    Write-Host ("服务端 enc={0:N1}/s bc={1:N1}/s ef={2} df={3}" -f $srvEnc, $srvBc, $srvEf, $srvDf)
    Write-Host ''

    $failures = [System.Collections.Generic.List[string]]::new()
    if ($null -eq $pcmPps -or $null -eq $opusPps) { $failures.Add('至少一个客户端没有 net 诊断行') }
    else {
        # PCM 每帧被切成两个 datagram；Opus 一帧一个包。包率是"流路由是否正确"的证据：
        # 若 PCM 客户端收到 Opus 的包率（≈帧率），说明两条流串了。
        if ([math]::Abs($pcmPps - $pcmExpect) -gt 0.15 * $pcmExpect) {
            $failures.Add("客户端 A 收包率 $pcmPps 偏离期望 $([math]::Round($pcmExpect,1))——分片或流路由不对")
        }
        if ([math]::Abs($opusPps - $bExpect) -gt 0.15 * $bExpect) {
            $failures.Add("客户端 B 收包率 $opusPps 偏离期望 $([math]::Round($bExpect,1))——流路由不对")
        }
    }
    foreach ($pair in @(@('A', $pcmPlay, $pcmMiss), @('B', $opusPlay, $opusMiss))) {
        if ($null -eq $pair[1] -or $pair[1] -le 0) { $failures.Add("$($pair[0]) 客户端没有播放") }
        if ($null -ne $pair[2] -and $pair[2] -gt 0) { $failures.Add("$($pair[0]) 客户端缺帧 $($pair[2]) 个") }
    }
    if ($null -ne $srvEf -and $srvEf -gt 0) { $failures.Add("服务端有 $srvEf 次编码失败") }
    if ($null -ne $srvDf -and $srvDf -gt 0) { $failures.Add("服务端有 $srvDf 次发送失败") }

    if ($failures.Count -gt 0) {
        foreach ($f in $failures) { Write-Host "FAIL: $f" -ForegroundColor Red }
        Write-Host "日志：$serverLog / $pcmLog / $opusLog"
        exit 1
    }
    Write-Host 'PASS: 两条流同时在线，各走各的 codec，互不串流。' -ForegroundColor Green
    Write-Host "日志：$serverLog / $pcmLog / $opusLog"
}
finally {
    Pop-Location
}
