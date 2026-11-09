<#
.SYNOPSIS
    P0 基线矩阵：codec × transport × packet 长度，按累计计数器差分统计。

.DESCRIPTION
    每个组合跑 Seconds 秒，然后：

      - 吞吐用**累计计数器差分 / 实际经过时间**（不是每秒速率的平均——
        那个包含启动样本，会系统性偏低，之前因此误判过 5% 欠速）；
      - 延迟类指标是仪表（swait / play_age / arr2spk），跳过前 5 个采样后取均值；
      - 丢包/欠载/跳槽用累计差分，报"整段多少次"而不是均值。

    输出一行一个组合，便于横向比较；原始日志留在 temp/e2e/。

.EXAMPLE
    .\scripts\p0_matrix.ps1 -Seconds 25
#>
[CmdletBinding()]
param(
    [int]$Seconds = 25,
    [string]$BuildDir = '',
    [string]$Tag = 'p0'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $root 'cmake_build\windows-x64-debug\aqua_app\Debug'
}
$srvExe = Join-Path $BuildDir 'aqua_server_cli.exe'
$cliExe = Join-Path $BuildDir 'aqua_client_cli.exe'
foreach ($exe in @($srvExe, $cliExe)) {
    if (-not (Test-Path $exe)) { throw "找不到 $exe" }
}
$out = Join-Path $root 'temp\e2e'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$stamp = Get-Date -Format 'MMdd-HHmmss'

# 累计计数器：取首末两条诊断，用 (末-首)/经过秒数。
function Delta-Rate {
    param($Lines, [string]$Pattern, [double]$Elapsed)
    $items = @($Lines)
    if ($items.Count -lt 2 -or $Elapsed -le 0) { return $null }
    $a = $items[0]; $b = $items[-1]
    if (-not ($a.Line -match $Pattern)) { return $null }
    $va = [double]$matches[1]
    if (-not ($b.Line -match $Pattern)) { return $null }
    $vb = [double]$matches[1]
    [pscustomobject]@{ Total = $vb - $va; Rate = ($vb - $va) / $Elapsed; Seconds = $Elapsed }
}

# 诊断行的实际经过时间（首末两条的时间戳差）。
function Window-Seconds {
    param($Lines)
    $items = @($Lines)
    if ($items.Count -lt 2) { return 0.0 }
    $ta = [datetime]::Parse(($items[0].Line -split '\]')[0].TrimStart('['))
    $tb = [datetime]::Parse(($items[-1].Line -split '\]')[0].TrimStart('['))
    return ($tb - $ta).TotalSeconds
}

# 仪表：跳过启动样本后取均值。
function Gauge-Avg {
    param($Lines, [string]$Pattern, [int]$Skip = 5)
    $items = @($Lines)
    if ($items.Count -eq 0) { return $null }
    if ($items.Count -gt $Skip) { $items = $items[$Skip..($items.Count - 1)] }
    $vals = @(foreach ($i in $items) { if ($i.Line -match $Pattern) { [double]$matches[1] } })
    if ($vals.Count -eq 0) { return $null }
    [Math]::Round(($vals | Measure-Object -Average).Average, 2)
}

$combos = @(
    @{ codec = 'pcm';  transport = 'udp'; f = 0 },
    @{ codec = 'pcm';  transport = 'udp'; f = 120 },
    @{ codec = 'pcm';  transport = 'tcp'; f = 0 },
    @{ codec = 'pcm';  transport = 'tcp'; f = 120 },
    @{ codec = 'opus'; transport = 'udp'; f = 480 },
    @{ codec = 'opus'; transport = 'udp'; f = 240 },
    @{ codec = 'opus'; transport = 'tcp'; f = 480 },
    @{ codec = 'opus'; transport = 'tcp'; f = 240 }
)

$rows = @()
$player = Start-Job -ScriptBlock {
    param($Seconds)
    $p = New-Object System.Media.SoundPlayer 'C:\Windows\Media\Alarm01.wav'
    $p.PlayLooping()
    Start-Sleep -Seconds $Seconds
    $p.Stop()
} -ArgumentList (($combos.Count * ($Seconds + 8)) + 20)

try {
    foreach ($c in $combos) {
        $label = if ($c.f -gt 0) { "$($c.codec)-$($c.transport)-f$($c.f)" } else { "$($c.codec)-$($c.transport)-default" }
        $srvLog = Join-Path $out "server-$stamp-$label.log"
        $cliLog = Join-Path $out "client-$stamp-$label.log"
        $srvArgs = @('--ipv4', '127.0.0.1', '--ipv6', 'none',
            '--tcp-port', '50051', '--udp-port', '50000',
            '--codec', $c.codec, '--log-level', 'debug', '--log-file', $srvLog)
        if ($c.f -gt 0) { $srvArgs += @('--audio-packet-frames', "$($c.f)") }
        $srv = Start-Process -FilePath $srvExe -ArgumentList $srvArgs -PassThru -WindowStyle Hidden
        Start-Sleep -Seconds 2
        $cli = Start-Process -FilePath $cliExe -ArgumentList @('--rpc-ip', '127.0.0.1',
            '--rpc-port', '50051', '--client-name', "p0-$label",
            '--media-transport', $c.transport, '--log-level', 'debug', '--log-file', $cliLog) `
            -PassThru -WindowStyle Hidden
        Start-Sleep -Seconds $Seconds
        Stop-Process -Id $cli.Id -Force -ErrorAction SilentlyContinue
        Stop-Process -Id $srv.Id -Force -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 1

        $sLines = @(Select-String -Path $srvLog -Pattern 'Server diag' -ErrorAction SilentlyContinue)
        $cLines = @(Select-String -Path $cliLog -Pattern 'Client diag' -ErrorAction SilentlyContinue)
        $jbLines = @(Select-String -Path $cliLog -Pattern 'jb\{' -ErrorAction SilentlyContinue |
                ForEach-Object { if ($_.Line -match 'jb\{([^}]*)\}') { [pscustomobject]@{ Line = $matches[1] } } })

        $sElapsed = Window-Seconds $sLines
        $cElapsed = Window-Seconds $cLines
        $cap = Delta-Rate $sLines 'cf=(\d+)/' $sElapsed
        $paced = Delta-Rate $sLines 'paced=(\d+)/' $sElapsed
        $pull = Delta-Rate $cLines 'pf=(\d+)/' $cElapsed
        $push = Delta-Rate $cLines 'push_ok=(\d+)/' $cElapsed
        $undD = Delta-Rate $jbLines 'und_ev=(\d+)' $cElapsed
        $skipD = Delta-Rate $jbLines 'skip=(\d+)' $cElapsed
        $fillD = Delta-Rate $jbLines 'fill_ep=(\d+)' $cElapsed

        $rows += [pscustomobject]@{
            Combo      = $label
            CaptFps    = if ($cap) { [Math]::Round($cap.Rate, 0) } else { $null }
            PullFps    = if ($pull) { [Math]::Round($pull.Rate, 0) } else { $null }
            PktRate    = if ($paced) { [Math]::Round($paced.Rate, 1) } else { $null }
            SwaitMs    = Gauge-Avg $sLines 'swait=([\d.]+)'
            BacklogMs  = Gauge-Avg $sLines 'backlog_ms=([\d.]+)'
            PlayAgeMs  = Gauge-Avg $jbLines ' play_age=([\d.]+)'
            Arr2SpkMs  = Gauge-Avg $jbLines ' arr2spk=([\d.]+)'
            LeadLast   = Gauge-Avg $jbLines 'lead=(\d+)' 50
            UndTotal   = if ($undD) { [Math]::Round($undD.Total, 0) } else { $null }
            SkipTotal  = if ($skipD) { [Math]::Round($skipD.Total, 0) } else { $null }
            FillTotal  = if ($fillD) { [Math]::Round($fillD.Total, 0) } else { $null }
        }
        Write-Host ("{0,-26} 采集={1} 拉出={2} 包={3}/s  swait={4} backlog={5}  age={6} arr2spk={7}  und={8} skip={9}" -f `
                $label, $rows[-1].CaptFps, $rows[-1].PullFps, $rows[-1].PktRate, $rows[-1].SwaitMs,
            $rows[-1].BacklogMs, $rows[-1].PlayAgeMs, $rows[-1].Arr2SpkMs, $rows[-1].UndTotal, $rows[-1].SkipTotal)
    }
}
finally {
    Stop-Job $player -ErrorAction SilentlyContinue
    Remove-Job $player -Force -ErrorAction SilentlyContinue
}

Write-Host ''
Write-Host '=== 汇总 ==='
$rows | Format-Table -AutoSize
$rows | Export-Csv -Path (Join-Path $out "p0-matrix-$stamp.csv") -NoTypeInformation -Encoding UTF8
Write-Host ("commit: " + (git -C $root rev-parse --short HEAD))
Write-Host ("CSV: " + (Join-Path $out "p0-matrix-$stamp.csv"))
