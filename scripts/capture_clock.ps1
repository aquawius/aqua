<#
.SYNOPSIS
    采样（或分析）WASAPI 采集时钟，自动配对同一 generation/epoch 的首末数据。

.DESCRIPTION
    采集侧每个诊断快照都带一对端点：

      posdev=first:last        设备位置（引擎已写入的帧）
      posfr=first:last         采集帧游标（我们已读出的帧）
      posqpc_ns=first:last     端点自报 QPC（首样本墙钟）
      possteady_ns=first:last  我们收到的 steady_clock

    配对规则（**这是唯一正确的用法**）：
      只在 capgen 与 posepoch 都相同的连续快照之间比较；
      两端一律取 **last**（同一 snapshot 里 first 是 epoch 起点、last 是"此刻"）；
      帧增量与时间增量必须来自同一对快照，否则会得到系统性偏差。

    本脚本会报告：
      · 每条连续 epoch 段的首末配对结果（帧率、设备位置率、ppm）
      · posfr 与 posdev 增量是否一致（应完全相等）
      · QPC 增量 / steady 增量（应 ≈1.0，偏离说明两个时钟域不一致）
      · 因跨 epoch/无效而丢弃的快照数

.PARAMETER LogPath
    直接分析已有日志，不启动服务端。省略则按 -Seconds 现场采样。

.EXAMPLE
    .\scripts\capture_clock.ps1 -LogPath temp\e2e\server-clock.log

.EXAMPLE
    .\scripts\capture_clock.ps1 -Seconds 65
#>
[CmdletBinding()]
param(
    [int]$Seconds = 60,
    [string]$BuildDir = '',
    [string]$CaptureDeviceId = '',
    [string]$Tag = 'mic-clock',
    [string]$LogPath = '',
    [double]$NominalRate = 48000.0
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

if ([string]::IsNullOrWhiteSpace($LogPath)) {
    if ([string]::IsNullOrWhiteSpace($BuildDir)) {
        $BuildDir = Join-Path $root 'cmake_build\windows-x64-debug\aqua_app\Debug'
    }
    $serverExe = Join-Path $BuildDir 'aqua_server_cli.exe'
    if (-not (Test-Path $serverExe)) { throw "aqua_server_cli.exe not found: $serverExe" }

    $outDir = Join-Path $root 'temp\capture-clock'
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $LogPath = Join-Path $outDir "$stamp-$Tag.log"
    $argsList = @('--ipv4', '127.0.0.1', '--ipv6', 'none',
        '--tcp-port', '50153', '--udp-port', '50154',
        '--capture', 'input', '--log-level', 'debug', '--log-file', $LogPath)
    if (-not [string]::IsNullOrWhiteSpace($CaptureDeviceId)) {
        $argsList += @('--capture-device-id', $CaptureDeviceId)
    }
    $server = $null
    try {
        $server = Start-Process -FilePath $serverExe -ArgumentList $argsList -PassThru -WindowStyle Hidden
        Start-Sleep -Seconds $Seconds
    }
    finally {
        if ($null -ne $server -and -not $server.HasExited) {
            Stop-Process -Id $server.Id -Force
            $server.WaitForExit()
        }
    }
}

if (-not (Test-Path $LogPath)) { throw "log not found: $LogPath" }

# 从一行 capture{...} 里取标量或 "a:b" 对。
function Get-Field {
    param([string]$Inner, [string]$Name)
    if ($Inner -match ("(?:^|\s)" + [regex]::Escape($Name) + "=([^\s}]+)")) {
        return $matches[1]
    }
    return $null
}
function Get-Pair {
    param([string]$Inner, [string]$Name, [int]$Index)
    $raw = Get-Field $Inner $Name
    if ($null -eq $raw) { return $null }
    $parts = $raw -split ':'
    if ($parts.Count -ne 2) { return $null }
    return [double]$parts[$Index]
}

$samples = @()
foreach ($row in @(Select-String -Path $LogPath -Pattern 'capture\{')) {
    if ($row.Line -notmatch 'capture\{([^}]*)\}') { continue }
    $inner = $matches[1]
    $samples += [pscustomobject]@{
        Gen      = Get-Field $inner 'capgen'
        Epoch    = Get-Field $inner 'posepoch'
        Ok       = (Get-Field $inner 'posok') -eq 'true'
        DevLast  = Get-Pair $inner 'posdev' 1
        FrLast   = Get-Pair $inner 'posfr' 1
        QpcLast  = Get-Pair $inner 'posqpc_ns' 1
        SteadyLast = Get-Pair $inner 'possteady_ns' 1
    }
}

Write-Host "日志: $LogPath"
Write-Host ("capture 快照: " + $samples.Count)
if ($samples.Count -lt 2) { Write-Host '样本不足，无法计算。'; exit 1 }

# 按 (gen, epoch) 连续段切分；posok=false 的样本作为分隔与丢弃点。
$segments = @()
$current = @()
$lastKey = $null
$dropped = 0
foreach ($s in $samples) {
    if (-not $s.Ok -or $null -eq $s.Gen -or $null -eq $s.Epoch) {
        $dropped++
        if ($current.Count -gt 0) { $segments += , $current; $current = @() }
        $lastKey = $null
        continue
    }
    $key = "$($s.Gen)/$($s.Epoch)"
    if ($null -ne $lastKey -and $key -ne $lastKey) {
        if ($current.Count -gt 0) { $segments += , $current }
        $current = @()
    }
    $current += $s
    $lastKey = $key
}
if ($current.Count -gt 0) { $segments += , $current }

Write-Host ("连续 epoch 段: " + $segments.Count + "（无效样本丢弃 " + $dropped + "）")

$printed = 0
foreach ($seg in $segments) {
    if ($seg.Count -lt 2) { continue }
    $a = $seg[0]
    $b = $seg[$seg.Count - 1]

    # 两端一律取 last：同一快照里 first 是 epoch 起点、last 是"此刻"。
    $frames = $b.FrLast - $a.FrLast
    $device = $b.DevLast - $a.DevLast
    $steady = ($b.SteadyLast - $a.SteadyLast) / 1e9
    $qpc = ($b.QpcLast - $a.QpcLast) / 1e9
    if ($steady -le 0) { continue }

    $rateFrames = $frames / $steady
    $rateDevice = $device / $steady
    $ppm = ($rateFrames / $NominalRate - 1.0) * 1e6
    $devPpm = $rateDevice - $rateFrames
    $qpcRatio = if ($steady -gt 0) { $qpc / $steady } else { 0 }

    Write-Host ''
    Write-Host ("段 " + ($printed + 1) + "  gen=" + $a.Gen + " epoch=" + $a.Epoch + "  快照 " + $seg.Count + "  时长 " + [Math]::Round($steady, 3) + "s")
    Write-Host ("  帧增量 " + $frames + "   设备位置增量 " + $device + "   (差 " + ($device - $frames) + ")")
    Write-Host ("  帧率 " + [Math]::Round($rateFrames, 2) + " 帧/s   设备位置率 " + [Math]::Round($rateDevice, 2) + " 帧/s")
    Write-Host ("  相对 " + $NominalRate + " Hz: " + [Math]::Round($ppm, 1) + " ppm")
    Write-Host ("  QPC/steady = " + [Math]::Round($qpcRatio, 6))
    if ([Math]::Abs($devPpm) -gt 1.0) {
        Write-Host ("  ⚠ 帧游标与设备位置速率不一致（差 " + [Math]::Round($devPpm, 2) + " 帧/s）——采集路径可能在丢帧或重复计数")
    }
    if ([Math]::Abs($qpcRatio - 1.0) -gt 0.001) {
        Write-Host ("  ⚠ QPC 与 steady_clock 推进速率不一致（" + [Math]::Round(($qpcRatio - 1.0) * 1e6, 0) + " ppm）——两个时钟域不同源，跨域相减的结论要谨慎")
    }
    $printed++
}

if ($printed -eq 0) { Write-Host '没有可用的连续段。' }
