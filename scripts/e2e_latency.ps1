<#
.SYNOPSIS
    Aqua 端到端延迟实测：本机环回，或跨机（WiFi 双机）。

.DESCRIPTION
    三种角色：

      -Role both    本机同时起 server + client（默认，环回）
      -Role server  只起 server，诊断留在这台机器（WiFi 实测用）
      -Role client  只起 client，连到 -ServerIp 指定的机器（WiFi 实测用）

    延迟必须分段看，不要只看一个数（doc/architecture_v2.md §7.11）：

      服务端 swait   : 入队 → dispatcher 取帧/开始处理（编码与 socket send 之前）
      客户端 age     : 到达 → 开播（抖动缓冲的等待）
      客户端 e2e     : age + 端点缓冲（到达 → 出声）
      观测片段和     : swait + e2e（只是一部分时段；还不含采集→入队、编码/发送和网络段，不能称采集→出声）

    采集的是**服务端机器的系统输出**，所以测试音要在服务端那台机器上播放——
    -Role server / -Role both 会自动播；纯 client 模式不播。

.PARAMETER ServerIp
    服务器的地址。默认 127.0.0.1（环回）。WiFi 实测时填服务器的局域网 IP。

.PARAMETER Codec
    pcm | opus。默认 pcm。

.PARAMETER Transport
    udp | tcp。默认 udp（低延迟路径）。

.PARAMETER Seconds
    采样时长（秒）。默认 30；长跑用 600。

.PARAMETER SkipStartupSec
    汇总时跳过开头的秒数（默认 5）。启动阶段设备打开 + pre-roll 会把首秒的
    播放延迟抬到接近 1 秒，那是瞬态，不是稳态。

.EXAMPLE
    .\scripts\e2e_latency.ps1

.EXAMPLE
    # WiFi：服务器机器
    .\scripts\e2e_latency.ps1 -Role server -Seconds 300 -Tag wifi

.EXAMPLE
    # WiFi：客户端机器（换成服务器实际 IP）
    .\scripts\e2e_latency.ps1 -Role client -ServerIp 192.168.1.42 -Seconds 300 -Tag wifi
#>
[CmdletBinding()]
param(
    [ValidateSet('both', 'server', 'client')]
    [string]$Role = 'both',

    [string]$ServerIp = '127.0.0.1',
    [int]$ServerPort = 50051,
    [int]$UdpPort = 50000,

    [ValidateSet('pcm', 'opus')]
    [string]$Codec = 'pcm',

    [ValidateSet('udp', 'tcp')]
    [string]$Transport = 'udp',

    [int]$Seconds = 30,

    [string]$Tag = '',

    [string]$BuildDir = '',

    # 服务端包长（帧）。0 = 用服务端默认。越小 → 结构下限越低、p99 越好，
    # 但包率翻倍（Opus 240=5ms、PCM 120=2.5ms 是实测的低延迟取值）。
    [int]$PacketFrames = 0,

    # 服务端的打包时长（毫秒）。0 = 不传（沿用 --audio-packet-frames / auto-F）。
    # 这是 V4 起的主旋钮：F 由 server 用会话采样率派生，与 MTU 解耦。
    [double]$PacketDurationMs = 0,

    # 只给**服务端**的额外参数（例如 --dispatch-source=ring）。与 -ExtraArgs 分开：
    # 后者是客户端的，混用会让一个端点收到不认识的选项而直接退出。
    [string[]]$ServerExtraArgs = @(),

    [int]$SkipStartupSec = 5,

    # 让 store 成为唯一持时窗口（只追加 --playout-store；**不加** --jb-no-rate-control，
    # 否则等于先把速率环关掉再测，长跑就测不到真实路径）。
    [switch]$PlayoutStore,

    # 追加给客户端的额外参数。会被日志纪律校验（见下方 Assert-LogDiscipline）：
    # trace / --jb-trace 每包一行，--playout-store-check / --packet-store-audit 每包多一次工作，
    # 都会改变被测量的时序。
    [string[]]$ExtraArgs = @(),

    # 服务端采集钉在这个设备上（空 = 跟随系统）。切换验收时**必须**钉住采集：
    # 否则采集与回放一起换设备，重锚次数就归不到"回放换设备"这一个因上。
    [string]$CaptureDeviceId = '',

    # 客户端回放钉在这个设备上（空 = 跟随系统默认，供设备切换验收用）。
    [string]$PlaybackDeviceId = '',

    # 采样期间每 250 ms 采一次总 CPU：把"机器空闲"从断言变成数据。
    [switch]$CpuSample = $true,

    [switch]$NoAudio,

    # 相对采样开始的秒数；到点响两声"叮"并打印提示，操作者听到就切系统默认输出。
    # 用提示音而不是"请你第 20 秒切"：转述必然失真（上一轮就是这么错的）。
    # 逗号分隔的秒数，例如 -SwitchCues 20,45,75,105。用字符串而不是 [int[]]：
    # 经 -File 调用时参数是字符串，"3,7" 无法直接绑定到 [int[]]。
    [string]$SwitchCues = '',

    # 越过产物过期闸门。默认不允许：测试全绿 ≠ 客户端用的是新二进制。
    # （上一轮就是拿着一份 19:02 的 aqua.dll 跑验收，结论作废。）
    # 只在"我刚手动构建过、且知道产物是新的"时用。
    [switch]$SkipBuild
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

# ---- 产物就绪：先构建，再报告 ----
# 之前这里是"任何产物旧于最新源码就拒绝"。它挡住过一次真实事故（19:02 的 aqua.dll 被当成新代码），
# 也误伤过：只改了客户端头文件，服务端 exe 本来就不需要重链，却被判为过期。
# 判"该不该旧"要猜目标依赖，而脚本猜不准；把它变新则没有这个问题——
# 增量构建在无事可做时只花一秒。
function Invoke-TargetBuild {
    param([string]$Root, [string]$Role)
    if ($SkipBuild) {
        Write-Host "  [skip] -SkipBuild：假定产物已是最新（出错时先去掉这个开关）" -ForegroundColor Yellow
        return
    }
    if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
        throw "cmake 不在 PATH 上，无法保证产物是新的；用 -SkipBuild 可跳过（自负风险）"
    }
    $targets = @()
    if ($Role -in @('both', 'server')) { $targets += 'aqua_server_cli' }
    if ($Role -in @('both', 'client')) { $targets += 'aqua_client_cli' }
    if ($targets.Count -eq 0) { return }
    Write-Host ("  构建：{0}" -f ($targets -join ', '))
    Push-Location $Root
    try {
        $argv = @('--build', '--preset', 'windows-x64-debug', '--target') + $targets
        $out = & cmake @argv 2>&1
        if ($LASTEXITCODE -ne 0) {
            $out | Select-String -Pattern 'error|错误' | ForEach-Object { Write-Host ("    " + $_) -ForegroundColor Red }
            throw "构建失败：$($targets -join ', ')"
        }
    } finally { Pop-Location }
}

# 构建后只报告，不判定：这些时间戳写进摘要，配合 `playout backend=` 那行一起看。
function Get-ArtifactStamp {
    param([string]$BuildDir)
    $buildRoot = Split-Path (Split-Path $BuildDir -Parent) -Parent
    (@(
        (Join-Path $BuildDir 'aqua_client_cli.exe'),
        (Join-Path $BuildDir 'aqua_server_cli.exe'),
        (Join-Path $buildRoot 'bin\Debug\aqua.dll')
    ) | Where-Object { Test-Path $_ } | ForEach-Object {
        "{0}@{1}" -f (Split-Path $_ -Leaf), (Get-Item $_).LastWriteTime.ToString('HH:mm:ss')
    }) -join ' / '
}


if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $root 'cmake_build\windows-x64-debug\aqua_app\Debug'
}
$serverExe = Join-Path $BuildDir 'aqua_server_cli.exe'
$clientExe = Join-Path $BuildDir 'aqua_client_cli.exe'

$outDir = Join-Path $root 'temp\e2e'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$stamp = Get-Date -Format 'MMdd-HHmmss'
if ([string]::IsNullOrWhiteSpace($Tag)) { $Tag = "$Codec-$Transport" }
$base = "$stamp-$Tag-$Role"
$serverLog = Join-Path $outDir "server-$base.log"
$clientLog = Join-Path $outDir "client-$base.log"

# 日志纪律：长跑只需要每秒一条 psv{...}（诊断线程 1 s 一拍）。
# 任何"每包一行"或"每包多一次工作"的开关都会污染测量，传了就直接拒绝运行。
function Assert-LogDiscipline([string[]]$Arguments) {
    # 命中方式是 token 相等：`--log-level trace` 在参数数组里被拆成两个 token，
    # 其中 'trace' 会单独命中；逻辑本身不需要放宽或收紧。
    $forbidden = @('trace', '--jb-trace', '--playout-store-check', '--packet-store-audit')
    foreach ($a in $Arguments) {
        if ([string]::IsNullOrWhiteSpace($a)) { continue }
        foreach ($f in $forbidden) {
            if ($a -eq $f -or $a.StartsWith("$f=") -or $a -eq "--log-level=trace") {
                throw ("拒绝运行：参数 '$a' 会改变被测量的时序。长跑只允许 --log-level info，" +
                    "并且不能带 trace / --jb-trace / --playout-store-check / --packet-store-audit。")
            }
        }
    }
}
function Assert-Exe([string]$path, [string]$name) {
    if (-not (Test-Path $path)) {
        throw "找不到 $name：$path`n先构建，或用 -BuildDir 指定目录。"
    }
}

# 汇总统计：跳过开头 N 行（1Hz 诊断，N 行 ≈ N 秒）。
function Get-Stat {
    param($Lines, [string]$Pattern, [int]$Skip = 0)

    $items = @($Lines)
    if ($null -eq $items -or $items.Count -eq 0) { return $null }
    if ($Skip -gt 0) {
        if ($items.Count -le $Skip) { return $null }
        $items = $items[$Skip..($items.Count - 1)]
    }
    $vals = foreach ($item in $items) {
        if ($item.Line -match $Pattern) { [double]$matches[1] }
    }
    $vals = @($vals)
    if ($vals.Count -eq 0) { return $null }
    $m = $vals | Measure-Object -Average -Minimum -Maximum
    [pscustomobject]@{
        Mean = [Math]::Round($m.Average, 2)
        Min  = [Math]::Round($m.Minimum, 2)
        Max  = [Math]::Round($m.Maximum, 2)
        N    = $vals.Count
    }
}

function Show-Stat([string]$Label, $Stat, [string]$Unit = 'ms') {
    if ($null -eq $Stat) {
        Write-Host ("  {0,-18} --" -f $Label)
        return
    }
    Write-Host ("  {0,-18} 均值 {1,7} {4}   范围 {2}..{3} {4}" -f `
            $Label, $Stat.Mean, $Stat.Min, $Stat.Max, $Unit)
}

# 启动任何进程之前先校验日志纪律：传了禁用开关就不许跑。
Invoke-TargetBuild -Root $root -Role $Role
$artifactStamp = Get-ArtifactStamp -BuildDir $BuildDir
Assert-LogDiscipline -Arguments $ExtraArgs

# 测量期间阻止息屏/睡眠：SetThreadExecutionState 只作用于本进程，退出即恢复，
# 不改系统电源计划（比 powercfg 安全）。在 finally 里以 ES_CONTINUOUS 释放。
$esType = @"
using System;
using System.Runtime.InteropServices;
public static class AquaExecState {
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern uint SetThreadExecutionState(uint esFlags);
}
"@
try { Add-Type -TypeDefinition $esType -ErrorAction Stop } catch { }
$ES_CONTINUOUS = [uint32]2147483648  # ES_CONTINUOUS
$ES_SYSTEM_REQUIRED = [uint32]1
$ES_DISPLAY_REQUIRED = [uint32]2
$execHeld = $false
if ($CpuSample -or $true) {
    try {
        [void][AquaExecState]::SetThreadExecutionState($ES_CONTINUOUS -bor $ES_SYSTEM_REQUIRED -bor $ES_DISPLAY_REQUIRED)
        $execHeld = $true
    } catch { $execHeld = $false }
}

$procs = @()
$tone = $null

try {
    if ($Role -in @('both', 'server')) {
        Assert-Exe $serverExe 'aqua_server_cli.exe'
        # 采集的是本机系统输出：测试音必须在服务端这台机器上播。
        if (-not $NoAudio) {
            $wav = 'C:\Windows\Media\Alarm01.wav'
            if (Test-Path $wav) {
                $tone = Start-Job -ScriptBlock {
                    param($Wav, $Seconds)
                    $p = New-Object System.Media.SoundPlayer $Wav
                    $p.PlayLooping()
                    Start-Sleep -Seconds $Seconds
                    $p.Stop()
                } -ArgumentList $wav, ($Seconds + 20)
            } else {
                Write-Warning "找不到测试音 $wav；本次可能采集到静音。"
            }
        }
        $srvArgs = @('--ipv4', '0.0.0.0', '--ipv6', 'none',
            '--tcp-port', "$ServerPort", '--udp-port', "$UdpPort",
            '--codec', $Codec, '--log-level', 'info', '--log-file', $serverLog)
        if ($PacketFrames -gt 0) { $srvArgs += @('--audio-packet-frames', "$PacketFrames") }
if ($PacketDurationMs -gt 0) { $srvArgs += @('--packet-duration-ms', "$PacketDurationMs") }
        if ($ServerExtraArgs.Count -gt 0) { $srvArgs += $ServerExtraArgs }
        if (-not [string]::IsNullOrWhiteSpace($CaptureDeviceId)) {
            $srvArgs += @('--capture-device-id', $CaptureDeviceId)
        }
        Write-Host "服务端：绑定 0.0.0.0:$ServerPort（$Codec）..."
        $procs += Start-Process -FilePath $serverExe -ArgumentList $srvArgs `
            -PassThru -WindowStyle Hidden
        Start-Sleep -Seconds 2
    }

    if ($Role -in @('both', 'client')) {
        Assert-Exe $clientExe 'aqua_client_cli.exe'
        Assert-LogDiscipline -Arguments $ExtraArgs
        $cliArgs = @('--rpc-ip', $ServerIp, '--rpc-port', "$ServerPort",
            '--client-name', "probe-$Tag", '--media-transport', $Transport,
            '--log-level', 'info', '--log-file', $clientLog)
        if (-not [string]::IsNullOrWhiteSpace($PlaybackDeviceId)) {
            $cliArgs += @('--playback-device-id', $PlaybackDeviceId)
        }
        if ($PlayoutStore) {
            # 只切持时窗口；速率环保持默认开启（不加 --jb-no-rate-control）。
            $cliArgs += '--playout-store'
        }
        $cliArgs += $ExtraArgs
        Write-Host "客户端：连接 ${ServerIp}:${ServerPort}（$Transport）..."
        $procs += Start-Process -FilePath $clientExe -ArgumentList $cliArgs `
            -PassThru -WindowStyle Hidden
    }

    Write-Host "采样 $Seconds 秒..."
    $cpuSamples = [System.Collections.Generic.List[double]]::new()
    $cpuSource = 'none'
    $cueList = @(
        ($SwitchCues -split ',') | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne '' } | ForEach-Object { [int]$_ } | Sort-Object
    )
    $cueIdx = 0
    $cueHits = [System.Collections.Generic.List[string]]::new()
    $cueSw = [System.Diagnostics.Stopwatch]::StartNew()

    # 到点响铃。同时打印**相对秒**与**墙钟**：前者用于摘要，后者直接和客户端
    # psv 行的时间戳对齐，省掉一次"会话起点在哪"的换算。
    $fireCue = {
        param($idx)
        $elapsed = [Math]::Round($cueSw.Elapsed.TotalSeconds, 1)
        $wall = Get-Date -Format 'HH:mm:ss.fff'
        Write-Host ""
        Write-Host ("  >>> [t={0}s / {1}] 现在切换系统默认输出设备 <<<" -f $elapsed, $wall) -ForegroundColor Yellow
        Write-Host ""
        try { [Console]::Beep(880, 120); Start-Sleep -Milliseconds 80; [Console]::Beep(880, 120) } catch { }
        $cueHits.Add(("{0}s@{1}" -f $elapsed, $wall))
    }
    if ($CpuSample) {
        $ticks = [int]($Seconds * 4)
        # 首选 perf counter（精确）；本机没有性能计数器时回落到"进程累计 CPU 秒差值"。
        # 后者是**下界**：只统计当前用户可见的进程，拿不到其它用户/高权限进程，
        # 所以"load 低"只能说明可见进程不忙，别当精确值用。
        $probe = $null
        try { $probe = (Get-CimInstance Win32_PerfFormattedData_PerfOS_Processor -Filter "Name='_Total'" -ErrorAction Stop).PercentProcessorTime } catch { $probe = $null }
        if ($null -ne $probe) { $cpuSource = 'perf-counter' } else { $cpuSource = 'process-delta' }
        while ($cueSw.Elapsed.TotalSeconds -lt $Seconds) {
            if ($cpuSource -eq 'perf-counter') {
                Start-Sleep -Milliseconds 250
                $v = $null
                try { $v = (Get-CimInstance Win32_PerfFormattedData_PerfOS_Processor -Filter "Name='_Total'" -ErrorAction Stop).PercentProcessorTime } catch { $v = $null }
                if ($null -eq $v) {
                    try { $v = (Get-Counter '\Processor(_Total)\% Processor Time' -ErrorAction Stop).CounterSamples[0].CookedValue } catch { $v = $null }
                }
                if ($null -ne $v) { $cpuSamples.Add([double]$v) }
            } else {
                $sw = [System.Diagnostics.Stopwatch]::StartNew()
                $c1 = (Get-Process | Measure-Object -Property CPU -Sum).Sum
                Start-Sleep -Milliseconds 250
                $c2 = (Get-Process | Measure-Object -Property CPU -Sum).Sum
                $pct = (($c2 - $c1) / ($sw.Elapsed.TotalSeconds * [Environment]::ProcessorCount)) * 100
                $cpuSamples.Add([double]$pct)
            }
            while ($cueIdx -lt $cueList.Count -and $cueSw.Elapsed.TotalSeconds -ge $cueList[$cueIdx]) {
                & $fireCue $cueIdx
                ++$cueIdx
            }
        }
    } elseif ($cueList.Count -gt 0) {
        # 不采 CPU 但要点提示音：同样 250ms 一步，否则整段 Start-Sleep 里不会响。
        while ($cueSw.Elapsed.TotalSeconds -lt $Seconds) {
            Start-Sleep -Milliseconds 250
            while ($cueIdx -lt $cueList.Count -and $cueSw.Elapsed.TotalSeconds -ge $cueList[$cueIdx]) {
                & $fireCue $cueIdx
                ++$cueIdx
            }
        }
    } else {
        Start-Sleep -Seconds $Seconds
    }
}

finally {
    # 放在循环之前：$procs 为空时也一定要释放，否则 ES_DISPLAY_REQUIRED 会一直挂着。
    if ($execHeld) { [void][AquaExecState]::SetThreadExecutionState($ES_CONTINUOUS) }
    foreach ($p in $procs) {
        if ($p -and -not $p.HasExited) {
            Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
        }
    }
    if ($tone) {
        Stop-Job $tone -ErrorAction SilentlyContinue
        Remove-Job $tone -Force -ErrorAction SilentlyContinue
    }
    Start-Sleep -Milliseconds 500
}

Write-Host ""
    # codec 指纹：F 与 init_tgt 从客户端日志最后一行取；误标会在输出里自相矛盾。
    $fpF = "?"
    $fpTgt = "?"
    if (Test-Path $clientLog) {
        # 从尾部往回最多找 20 行：进程正常退出时会打收尾日志，最后一行没有指纹。
        $tailLines = @(Get-Content $clientLog -Tail 20)
        $lastLine = ""
        for ($k = $tailLines.Count - 1; $k -ge 0; --$k) {
            if ($tailLines[$k] -match "stream\{") { $lastLine = $tailLines[$k]; break }
        }
        if ($lastLine -eq "") { $lastLine = ($tailLines -join " ") }
        if ($lastLine -match "rmt_F=(\d+)") { $fpF = $matches[1] }
        elseif ($lastLine -match " F=(\d+)") { $fpF = $matches[1] }
        if ($lastLine -match "psv\{[^}]*init_tgt=([\d.]+)") { $fpTgt = $matches[1] }
        elseif ($lastLine -match "init_tgt=(\d+)") { $fpTgt = $matches[1] }
    }
    $fpTgtMs = "?"
    if ($lastLine -match "psv\{[^}]*init_tgt=([\d.]+)") { $fpTgtMs = $matches[1] }
    elseif ($lastLine -match "init_tgt=(\d+)\(([\d.]+)ms\)") { $fpTgt = $matches[1]; $fpTgtMs = $matches[2] }
    if ($fpTgt -ne "?" -and $fpTgtMs -ne "?") {
        Write-Host "=== $Codec / $Transport / $Role / F=$fpF / init_tgt=$fpTgt pk ($fpTgtMs ms) ==="
    Write-Host ("  bin                  : {0}" -f $artifactStamp)
    } else {
        Write-Host "=== $Codec / $Transport / $Role / F=$fpF / init_tgt=$fpTgt pk ==="
    Write-Host ("  bin                  : {0}" -f $artifactStamp)
    }

$swait = $null
$swaitP99 = $null
$e2e = $null

if (Test-Path $serverLog) {
    $sw = @(Select-String -Path $serverLog -Pattern 'swait=')
    $bl = @(Select-String -Path $serverLog -Pattern 'backlog_ms=')
    $swait = Get-Stat $sw 'swait=([\d.]+)' $SkipStartupSec
    $swaitP99 = Get-Stat $sw 'swait_p99=([\d.]+)' $SkipStartupSec
    $backlog = Get-Stat $bl 'backlog_ms=([\d.]+)' $SkipStartupSec
    Write-Host '服务端：'
    Show-Stat '入队→dispatcher取帧' $swait
    Show-Stat '  p99' $swaitP99
    Show-Stat '  队列积压' $backlog
}

if (Test-Path $clientLog) {
    # 只取 jb{...} 块：net{...} 里也有一个 age=（距上次收包的毫秒数），
    # 含义完全不同，不切块就会读到错的那一个。
    $jb = @(Select-String -Path $clientLog -Pattern 'jb\{' | ForEach-Object {
            if ($_.Line -match 'jb\{([^}]*)\}') {
                [pscustomobject]@{ Line = $matches[1] }
            }
        })
    $age = Get-Stat $jb ' play_age=([\d.]+)' $SkipStartupSec
    $ageP99 = Get-Stat $jb 'play_age_p99=([\d.]+)' $SkipStartupSec
    $e2e = Get-Stat $jb ' arr2spk=([\d.]+)' $SkipStartupSec
    # store 路径下 jb{} 是退役路径的残留（play=0 / anchored=false / used=0），
    # 真实值在 psv{} 里：lp50 / lp99 / tgt_now（毫秒）。
    # 注意：$jb 只保存了 jb{...} 的内部，psv 被切掉了——必须从整行取。
    $psvAll = @(Select-String -Path $clientLog -Pattern 'psv\{' | ForEach-Object { $_.Line })
    $storeMode = $psvAll.Count -gt 0
    $storeLines = @($psvAll | ForEach-Object {
            if ($_ -match 'psv\{([^}]*)\}') { [pscustomobject]@{ Line = $matches[1] } }
        })
    $lead = $null; $leadP99 = $null; $tgt = $null
    if ($storeMode) {
        $lead = Get-Stat $storeLines 'lp50=([\d.]+)' $SkipStartupSec
        $leadP99 = Get-Stat $storeLines 'lp99=([\d.]+)' $SkipStartupSec
        $tgt = Get-Stat $storeLines 'tgt_now=([\d.]+)' $SkipStartupSec
    } else {
        $lead = Get-Stat $jb 'lead=(\d+)' $SkipStartupSec
        $tgt = Get-Stat $jb 'tgt=(\d+)' $SkipStartupSec
    }
    # und_ev / skip 是**累计**计数器：取最后一个值，取均值没有意义（会随时间线性增长）。
    $undLast = $null
    $missLast = $null
    $skipLast = $null
    if ($jb.Count -gt 0) {
        if ($storeMode) {
            # psv 的 miss 是**缺帧**（丢包/丢片），不是欠载。把两者混为一谈会让
            # "丢了 8 个包"被读成"缓冲跑空了 8 次"，是完全不同的故障方向。
            if ($psvAll[-1] -match 'psv\{[^}]* miss=(\d+)') { $missLast = [int]$matches[1] }
            if ($psvAll[-1] -match 'psv\{[^}]* fwd=(\d+)') { $skipLast = [int]$matches[1] }
            # 真正的欠载：jb 块里的 und_ev（每次跨过空缓冲计一次）。
            if ($jb[-1].Line -match 'und_ev=(\d+)') { $undLast = [int]$matches[1] }
        } else {
            if ($jb[-1].Line -match 'und_ev=(\d+)') { $undLast = [int]$matches[1] }
            if ($jb[-1].Line -match 'skip=(\d+)') { $skipLast = [int]$matches[1] }
        }
    }

    Write-Host '客户端：'
    Show-Stat '到达→开播' $age
    Show-Stat '  p99' $ageP99
    Show-Stat '到达→出声' $e2e
    if ($storeMode) {
        # store 路径的时间量就是毫秒，不回换算成槽（那会丢掉亚包精度）。
        Show-Stat 'lead p50' $lead 'ms'
        Show-Stat 'lead p99' $leadP99 'ms'
        Show-Stat '目标 tgt' $tgt 'ms'
    } else {
        Show-Stat '水位 lead' $lead '槽'
        Show-Stat '目标 tgt' $tgt '槽'
    }
    Write-Host ("  cues                 : {0}" -f $(if ($cueHits.Count -gt 0) { $cueHits -join ' / ' } else { '-' }))
    Write-Host ("  {0,-18} {1} 次（整段累计）" -f '欠载', $(if ($null -eq $undLast) { '--' } else { $undLast }))
    if ($storeMode) {
        Write-Host ("  {0,-18} {1} 帧（整段累计）" -f '缺帧（丢包）', $(if ($null -eq $missLast) { '--' } else { $missLast }))
    }
    Write-Host ("  {0,-18} {1} {2}（整段累计）" -f '跳转', $(if ($null -eq $skipLast) { '--' } else { $skipLast }), $(if ($storeMode) { '次' } else { '槽' }))

    if ($null -ne $swait -and $null -ne $e2e) {
        Write-Host ("  {0,-18} {1} ms（swait + arr2spk 的部分片段和；不代表采集→出声）" -f `
                '观测片段和', [Math]::Round($swait.Mean + $e2e.Mean, 2))
    }
}

Write-Host ''
if (-not $CpuSample) {
    Write-Host '样本有效性（CPU）：未采样（-CpuSample:$false）'
} elseif ($cpuSamples.Count -eq 0) {
    Write-Host '样本有效性（CPU）：采样失败（本次无有效样本）'
} else {
    $m = $cpuSamples | Measure-Object -Average -Maximum
    $hot = ($cpuSamples | Where-Object { $_ -gt 30 } | Measure-Object).Count
    Write-Host ("样本有效性（CPU，来源 {0}，下界）：mean {1:N1}%  max {2:N0}%  超 30% 的点 {3}/{4}" -f $cpuSource, $m.Average, $m.Maximum, $hot, $cpuSamples.Count)
}
# diag 相邻行最大间隔：1 Hz 下正常 ≈1.0 s；>1.5 s 说明整个进程被挂起过（样本无效）。
$diagMax = 0.0
if (Test-Path $clientLog) {
    $stamps = @()
    foreach ($line in (Get-Content $clientLog)) {
        if ($line -notmatch 'Client diag:') { continue }
        $m = [regex]::Match($line, '^\[([\d\-]+ [\d:.]+)\]')
        if ($m.Success) {
            $stamps += [datetime]::ParseExact($m.Groups[1].Value, 'yyyy-MM-dd HH:mm:ss.fff', $null)
        }
    }
    for ($i = 1; $i -lt $stamps.Count; ++$i) {
        $gap = ($stamps[$i] - $stamps[$i - 1]).TotalSeconds
        if ($gap -gt $diagMax) { $diagMax = $gap }
    }
}
if ($stamps.Count -gt 1) {
    $verdict = if ($diagMax -gt 1.5) { '样本无效（进程被挂起过）' } else { '样本有效' }
    Write-Host ("样本有效性（diag）：最大间隔 {0:N2} s（{1}）" -f $diagMax, $verdict)
}
if ($execHeld) {
    Write-Host '执行状态：已保持（息屏/睡眠已阻止，退出时释放）'
} elseif ($CpuSample) {
    Write-Host '执行状态：未能保持（SetThreadExecutionState 不可用）'
}
Write-Host ''
Write-Host '日志：'
if (Test-Path $serverLog) { Write-Host "  $serverLog" }
if (Test-Path $clientLog) { Write-Host "  $clientLog" }
