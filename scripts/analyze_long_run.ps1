<#
.SYNOPSIS
    长跑日志的漂移分析：水位是否在 10 分钟里持续上涨/下降。

.DESCRIPTION
    只看均值看不出漂移：一段 20ms 的延迟在 30 秒里稳定、在 10 分钟里缓慢爬升，
    均值几乎一样。这里做三件事：

      1. 对 lead / age / e2e 的每秒采样做最小二乘拟合，给出斜率（单位/分钟）；
      2. 比较开头 60 秒与结尾 60 秒的均值（"首尾差"比斜率更直观）；
      3. 顺带把累计的 und_ev / skip / conceal 打出来。

.PARAMETER ClientLog
    e2e_latency.ps1 产出的 client-*.log。

.PARAMETER ServerLog
    可选的 server-*.log，用来同样分析 swait。

.EXAMPLE
    .\scripts\analyze_long_run.ps1 -ClientLog temp\e2e\client-...-long-pcm.log
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ClientLog,

    [string]$ServerLog = '',

    [int]$EdgeSeconds = 60
)

$ErrorActionPreference = 'Stop'

function Get-Series {
    param([string]$Path, [string]$Pattern, [switch]$OnlyJbBlock)

    $lines = if ($OnlyJbBlock) {
        Select-String -Path $Path -Pattern 'jb\{' | ForEach-Object {
            if ($_.Line -match 'jb\{([^}]*)\}') { [pscustomobject]@{ Line = $matches[1] } }
        }
    } else {
        Select-String -Path $Path -Pattern $Pattern
    }

    $out = New-Object System.Collections.Generic.List[double]
    foreach ($item in $lines) {
        if ($item.Line -match $Pattern) { $out.Add([double]$matches[1]) }
    }
    # 丢掉最后 2 个采样：进程被结束时会有退化样本（例如 mean>max）。
    if ($out.Count -gt 4) { $out.RemoveRange($out.Count - 2, 2) }
    return $out
}

# 最小二乘斜率（单位：值/分钟），按 1Hz 采样索引估时间。
function Get-SlopePerMinute {
    param([System.Collections.Generic.List[double]]$Values)

    $n = $Values.Count
    if ($n -lt 10) { return $null }
    $sumX = 0.0; $sumY = 0.0; $sumXY = 0.0; $sumXX = 0.0
    for ($i = 0; $i -lt $n; $i++) {
        $x = [double]$i
        $y = $Values[$i]
        $sumX += $x; $sumY += $y; $sumXY += $x * $y; $sumXX += $x * $x
    }
    $denom = ($n * $sumXX) - ($sumX * $sumX)
    if ([Math]::Abs($denom) -lt 1e-9) { return $null }
    $slopePerSample = (($n * $sumXY) - ($sumX * $sumY)) / $denom
    return $slopePerSample * 60.0
}

function Get-EdgeMeans {
    param([System.Collections.Generic.List[double]]$Values, [int]$Edge)

    $n = $Values.Count
    if ($n -lt (2 * $Edge)) {
        $half = [Math]::Max(1, [int]($n / 2))
        $first = ($Values[0..($half - 1)] | Measure-Object -Average).Average
        $last = ($Values[($n - $half)..($n - 1)] | Measure-Object -Average).Average
        return @{ First = $first; Last = $last }
    }
    $first = ($Values[0..($Edge - 1)] | Measure-Object -Average).Average
    $last = ($Values[($n - $Edge)..($n - 1)] | Measure-Object -Average).Average
    return @{ First = $first; Last = $last }
}

function Report {
    param([string]$Label, [System.Collections.Generic.List[double]]$Values, [string]$Unit)

    if ($Values.Count -eq 0) {
        Write-Host ("  {0,-12} 无数据" -f $Label)
        return
    }
    $mean = ($Values | Measure-Object -Average).Average
    $slope = Get-SlopePerMinute $Values
    $edges = Get-EdgeMeans $Values $EdgeSeconds
    $delta = $edges.Last - $edges.First
    $deltaText = if ($delta -ge 0) { "+{0:N2}" -f $delta } else { "{0:N2}" -f $delta }
    $slopeText = if ($null -eq $slope) { '--' } else { "{0:N3}/min" -f $slope }
    Write-Host ("  {0,-12} 均值 {1,8:N2} {2}   首段 {3,8:N2} → 尾段 {4,8:N2}（差 {5}）   斜率 {6}" -f `
            $Label, $mean, $Unit, $edges.First, $edges.Last, $deltaText, $slopeText)
}
Write-Host ""
Write-Host "=== 漂移分析：$ClientLog ==="

$lead = Get-Series -Path $ClientLog -Pattern 'lead=(\d+)' -OnlyJbBlock
$age = Get-Series -Path $ClientLog -Pattern ' play_age=([\d.]+)' -OnlyJbBlock
$e2e = Get-Series -Path $ClientLog -Pattern ' arr2spk=([\d.]+)' -OnlyJbBlock
$tgt = Get-Series -Path $ClientLog -Pattern 'tgt=(\d+)' -OnlyJbBlock

Write-Host ("  采样 {0} 个（约 {1} 分钟）" -f $lead.Count, [Math]::Round($lead.Count / 60.0, 1))
Report 'lead' $lead '槽'
Report 'target' $tgt '槽'
Report 'age' $age 'ms'
Report 'e2e' $e2e 'ms'

# 累计计数：取最后一个值（这些是单调累加的）。
$jbLines = Select-String -Path $ClientLog -Pattern 'jb\{' | ForEach-Object {
    if ($_.Line -match 'jb\{([^}]*)\}') { [pscustomobject]@{ Line = $matches[1] } }
}
$lastJb = $jbLines[-1].Line
foreach ($name in 'und_ev', 'skip', 'drop_ep', 'fill_ep') {
    if ($lastJb -match ("(?:^|\s)" + $name + "=(\d+)")) {
        Write-Host ("  {0,-12} 累计 {1}" -f $name, $matches[1])
    }
}

if ($ServerLog -ne '' -and (Test-Path $ServerLog)) {
    Write-Host ""
    Write-Host "=== 服务端：$ServerLog ==="
    $sw = Get-Series -Path $ServerLog -Pattern 'swait=([\d.]+)'
    $bl = Get-Series -Path $ServerLog -Pattern 'backlog_ms=([\d.]+)'
    Report 'swait' $sw 'ms'
    Report 'backlog' $bl 'ms'
}

Write-Host ""
Write-Host "判读：lead 的斜率应接近 0（|斜率| < 0.5 槽/分钟 属于正常摆动）；"
Write-Host "      若 lead 单调上升且首尾差 > 2 槽，说明进出速率存在系统性偏差。"
