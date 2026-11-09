<#
.SYNOPSIS
    Repeated PCM F120/F175 pacing comparison over UDP and TCP.

.DESCRIPTION
    Runs three alternating rounds (12 runs total), preserving one local audio loopback
    stimulus. Server snapshots retain the raw per-window queue, catch-up, debt, and swait
    observations under temp/e2e/ for independent review.
#>
[CmdletBinding()]
param(
    [int]$Seconds = 25,
    [int]$SkipStartupSec = 5,
    [string]$BuildDir = '',
    [string]$Tag = 'pace-ab'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $root 'cmake_build\windows-x64-debug\aqua_app\Debug'
}
$serverExe = Join-Path $BuildDir 'aqua_server_cli.exe'
$clientExe = Join-Path $BuildDir 'aqua_client_cli.exe'
foreach ($path in @($serverExe, $clientExe)) {
    if (-not (Test-Path $path)) { throw "Executable not found: $path" }
}

$outDir = Join-Path $root 'temp\e2e'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$configs = @(
    @{ transport = 'udp'; frames = 120 }, @{ transport = 'udp'; frames = 175 },
    @{ transport = 'tcp'; frames = 120 }, @{ transport = 'tcp'; frames = 175 },
    @{ transport = 'tcp'; frames = 175 }, @{ transport = 'tcp'; frames = 120 },
    @{ transport = 'udp'; frames = 175 }, @{ transport = 'udp'; frames = 120 },
    @{ transport = 'udp'; frames = 120 }, @{ transport = 'udp'; frames = 175 },
    @{ transport = 'tcp'; frames = 175 }, @{ transport = 'tcp'; frames = 120 }
)

function Get-Values($Lines, [string]$Pattern, [int]$Skip) {
    $items = @($Lines)
    if ($items.Count -le $Skip) { return @() }
    if ($Skip -gt 0) { $items = $items[$Skip..($items.Count - 1)] }
    return @(foreach ($item in $items) {
        if ($item.Line -match $Pattern) { [double]$matches[1] }
    })
}

function Mean($Values) {
    if (@($Values).Count -eq 0) { return 0.0 }
    return [Math]::Round((($Values | Measure-Object -Average).Average), 3)
}

function MaxValue($Values) {
    if (@($Values).Count -eq 0) { return 0.0 }
    return [Math]::Round((($Values | Measure-Object -Maximum).Maximum), 3)
}

function SumValue($Values) {
    if (@($Values).Count -eq 0) { return 0.0 }
    return ($Values | Measure-Object -Sum).Sum
}

$tone = Start-Job -ScriptBlock {
    param($duration)
    $p = New-Object System.Media.SoundPlayer 'C:\Windows\Media\Alarm01.wav'
    $p.PlayLooping()
    Start-Sleep -Seconds $duration
    $p.Stop()
} -ArgumentList (($configs.Count * ($Seconds + 4)) + 10)

$rows = [System.Collections.Generic.List[object]]::new()
try {
    for ($i = 0; $i -lt $configs.Count; ++$i) {
        $cfg = $configs[$i]
        $run = '{0:D2}-{1}-{2}' -f ($i + 1), $cfg.transport, $cfg.frames
        $serverLog = Join-Path $outDir "server-$stamp-$Tag-$run.log"
        $clientLog = Join-Path $outDir "client-$stamp-$Tag-$run.log"
        $tcpPort = 52000 + $i
        $udpPort = 52100 + $i
        $server = Start-Process -FilePath $serverExe -PassThru -WindowStyle Hidden -ArgumentList @(
            '--ipv4', '127.0.0.1', '--ipv6', 'none', '--tcp-port', "$tcpPort", '--udp-port', "$udpPort",
            '--codec', 'pcm', '--audio-packet-frames', "$($cfg.frames)",
            '--log-level', 'debug', '--log-file', $serverLog)
        $client = $null
        try {
            Start-Sleep -Seconds 2
            if ($server.HasExited) {
                $detail = if (Test-Path $serverLog) { (Get-Content $serverLog -Tail 8) -join "`n" } else { 'no server log' }
                Write-Warning "$run server failed to start; skipping comparison. $detail"
                $rows.Add([pscustomobject]@{ Run = $run; Transport = $cfg.transport; Frames = $cfg.frames; Status = 'server_start_failed'; ServerLog = $serverLog })
                continue
            }
            $client = Start-Process -FilePath $clientExe -PassThru -WindowStyle Hidden -ArgumentList @(
                '--rpc-ip', '127.0.0.1', '--rpc-port', "$tcpPort", '--client-name', "$Tag-$run",
                '--media-transport', $cfg.transport, '--log-level', 'debug', '--log-file', $clientLog)
            Start-Sleep -Seconds $Seconds
        }
        finally {
            if ($null -ne $client -and -not $client.HasExited) {
                Stop-Process -Id $client.Id -Force -ErrorAction SilentlyContinue
            }
            if ($null -ne $server -and -not $server.HasExited) {
                Stop-Process -Id $server.Id -Force -ErrorAction SilentlyContinue
            }
            Start-Sleep -Milliseconds 800
        }

        $lines = @(Select-String -Path $serverLog -Pattern 'Server diag')
        $swait = Get-Values $lines 'swait=([\d.]+)' $SkipStartupSec
        $swaitP99 = Get-Values $lines 'swait_p99=([\d.]+)' $SkipStartupSec
        $swaitMax = Get-Values $lines 'swait_max=([\d.]+)' $SkipStartupSec
        $pre = Get-Values $lines 'enq_pre_mean=([\d.]+)' $SkipStartupSec
        $post = Get-Values $lines 'enq_post_mean=([\d.]+)' $SkipStartupSec
        $deq = Get-Values $lines 'deq_start_mean=([\d.]+)' $SkipStartupSec
        $debt = Get-Values $lines 'debt_mean_us=([\d.]+)' $SkipStartupSec
        $depth = Get-Values $lines 'cu_depth=(\d+)' $SkipStartupSec
        $low = Get-Values $lines 'cu_low=(\d+)' $SkipStartupSec
        $entries = Get-Values $lines 'catchup_entry_n=(\d+)' $SkipStartupSec
        $clamps = Get-Values $lines 'debt_clamp_n=(\d+)' $SkipStartupSec
        $reanchors = Get-Values $lines 'reanchor_n=(\d+)' $SkipStartupSec
        $batch = Get-Values $lines 'batch_max=(\d+)' $SkipStartupSec
        $catchupPackets = @(foreach ($line in ($lines | Select-Object -Skip $SkipStartupSec)) {
            if ($line.Line -match 'catchup=\d+/(\d+)/[\d.]+') { [double]$matches[1] }
        })
        $row = [pscustomobject]@{
            Run = $run; Transport = $cfg.transport; Frames = $cfg.frames; Status = 'ok'
            Samples = $swait.Count
            Watermarks = ((@($depth | Select-Object -Unique) -join ',') + '/' + (@($low | Select-Object -Unique) -join ','))
            SwaitMeanMs = Mean $swait; SwaitP99WindowMeanMs = Mean $swaitP99; SwaitMaxMs = MaxValue $swaitMax
            EnqueueBeforeMeanSlots = Mean $pre; EnqueueAfterMeanSlots = Mean $post; DequeueStartMeanSlots = Mean $deq
            PositiveDebtMeanUs = Mean $debt; CatchupPackets = SumValue $catchupPackets
            CatchupEntries = SumValue $entries; DebtClamps = SumValue $clamps; Reanchors = SumValue $reanchors
            DrainBatchMax = MaxValue $batch; ServerLog = $serverLog; ClientLog = $clientLog
        }
        $rows.Add($row)
        Write-Host ("{0,-19} water={1} swait={2} / p99win={3} / max={4}ms enq={5}->{6} deq={7} catchup={8} enter={9} debtclamp={10} reanchor={11}" -f `
            $run, $row.Watermarks, $row.SwaitMeanMs, $row.SwaitP99WindowMeanMs, $row.SwaitMaxMs,
            $row.EnqueueBeforeMeanSlots, $row.EnqueueAfterMeanSlots, $row.DequeueStartMeanSlots,
            $row.CatchupPackets, $row.CatchupEntries, $row.DebtClamps, $row.Reanchors)
    }
}
finally {
    Stop-Job $tone -ErrorAction SilentlyContinue
    Remove-Job $tone -Force -ErrorAction SilentlyContinue
}

$csv = Join-Path $outDir "pacing-matrix-$stamp-$Tag.csv"
$rows | Export-Csv -Path $csv -NoTypeInformation -Encoding UTF8
Write-Host ''
$rows | Format-Table Run, Watermarks, SwaitMeanMs, SwaitP99WindowMeanMs, SwaitMaxMs,
    EnqueueBeforeMeanSlots, EnqueueAfterMeanSlots, DequeueStartMeanSlots,
    PositiveDebtMeanUs, CatchupPackets, CatchupEntries, DebtClamps, Reanchors -AutoSize
Write-Host "CSV: $csv"
