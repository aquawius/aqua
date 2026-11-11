#Requires -Version 5.1
<#
.SYNOPSIS
  GUI 无头回归：在没有显示器的环境里把 client / server GUI 跑起来、截图、并断言"没有崩"。

.DESCRIPTION
  为什么需要它：GUI 里的一类缺陷（表格少一行 EndTable、样式栈不配对、clipper 行高为 0）
  在 Debug 版会直接触发 ImGui 断言，弹"终止/重试/忽略"，而单元测试一条都不会红——
  因为没有任何测试在跑 UI 帧循环。2026-11-11 的统计页崩溃就是这一类：
  BatchStore 成为默认路径后才第一次渲染，缺的那行 EndTable 一直没被触发。

  本脚本把下面这条已经验证过的流程固化下来：
      SDL_VIDEODRIVER=dummy + AQUA_GUI_SCREENSHOT=<dir> + raw2png.py
  并把它变成有判据的回归：退出码、日志里的断言串、以及"确实走了 store 路径"。

.PARAMETER Target
  client / server / both。both 会跑两次，各自一份 png。

.PARAMETER Tab
  截图落在哪个界面。client 用 AQUA_GUI_OPEN_TAB（联调：外观/连接/统计/高级），
  server 用 AQUA_GUI_PAGE（同一个"高级"在两边名字一致）。留空 = 不打开设置窗口，
  截主页面。

.PARAMETER Seconds
  单个 GUI 的存活上限（秒）。截图落盘后 GUI 会自己退出，这只是兜底的看门狗。

  这个看门狗和 Assertion 标记是同一件事的两条判据：CRT 断言先把
  "Assertion failed: … Missing EndTable()" 写进 stderr（重定向后可见），
  再弹对话框等人点，进程于是卡住。默认 20 s：正常截图流程 5–7 s 就结束。

.PARAMETER Demo
  仅 client：注入演示数据、不发起连接（AQUA_GUI_DEMO=1）。用来验证纯布局。

.PARAMETER SkipBuild
  跳过构建。只在你刚刚手动构建过、并且确定产物是新的时用。

.NOTES
  - 构建放在测量之前，绝不与任何计时测量并行（见 e2e_latency.ps1 的样本有效性判据）。
  - 截图是 raw RGBA，用 aqua_app/gui/tools/raw2png.py 转 PNG（纯标准库，无额外依赖）。
  - 断言串宁可保守：只要日志出现 Assert/assertion，就当失败，不区分是谁的断言。
#>
[CmdletBinding()]
param(
    [ValidateSet('client', 'server', 'both')]
    [string]$Target = 'client',

    [string]$Tab = '统计',

    [int]$Seconds = 20,

    [switch]$Demo,

    # 追加给 GUI 的命令行参数（按 token 传，别自己加引号）。
    # 用途举例：服务端 GUI 用 '--codec','opus','--audio-packet-frames','175' 复现
    # "Opus + 非法帧长"的表单校验，配 -AutoStart 就会走 build_config_from_form 那条路。
    [string[]]$GuiArgs = @(),

    # 仅 server：AQUA_GUI_AUTOSTART=1（按命令行参数直接点一次"启动服务"）。
    [switch]$AutoStart,

    # 仅 server + -AutoStart：要求这一轮真的起来了（日志有 start requested、且没有 [error]）。
    # 用来区分"截图成功但服务根本没起来"这种假绿——core 拒绝启动时 GUI 照样能截图。
    [switch]$ExpectStarted,

    # 日志里必须出现 / 必须不出现的**字面串**（不是正则，省得为 [ ] ( ) 转义）。
    # 用途举例：表单校验拒绝时断言 GUI 自己的那句话出现、core 的兜底报错不出现。
    [string]$ExpectLog = '',
    [string]$RejectLog = '',

    [switch]$SkipBuild
)

$ErrorActionPreference = 'Stop'

# -GuiArgs 允许两种写法：独立的 token 数组，或一整串 "--codec opus --audio-packet-frames 175"。
# 后者更省事（PowerShell 传数组时容易被外层再拆一次，实测会静默丢参数）。
$GuiArgs = @($GuiArgs | ForEach-Object { $_ -split '\s+' } | Where-Object { $_ -ne '' })

# ---- 路径 ----------------------------------------------------------------
$scriptRoot = $PSScriptRoot
$repo = Split-Path -Parent $scriptRoot
$buildDir = Join-Path $repo 'cmake_build/windows-x64-debug'
$exeClient = Join-Path $buildDir 'aqua_app/Debug/aqua_client_gui.exe'
$exeServer = Join-Path $buildDir 'aqua_app/Debug/aqua_server_gui.exe'
$exeServerCli = Join-Path $buildDir 'aqua_app/Debug/aqua_server_cli.exe'
$raw2png = Join-Path $repo 'aqua_app/gui/tools/raw2png.py'

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$outRoot = Join-Path $repo "temp/gui_smoke/$stamp"

# 断言串：命中任意一条即判失败。
# 实测（2026-11-11）：MSVC 的 CRT 断言在被重定向时**会写 stderr**，原文是
#     Assertion failed: (0) && "Missing EndTable()", file ...imgui.cpp, line 11227
# 写完再弹"终止/重试/忽略"对话框等人点，所以进程不退出——两条判据（marker 与看门狗）
# 会同时命中，互为保险。日志里只保留 marker 命中的标记，原文在 <log>.err 里。
$failMarkers = @(
    'Missing EndTable',
    'Missing PopStyleColor',
    'Assertion',
    'assertion',
    'Assert'
)

function Write-Step([string]$Message)
{
    Write-Host "  $Message"
}

function Get-NewestSourceTime
{
    # 只用来在摘要里报告"产物 vs 源码"，不作判据：判据是"跑过构建"。
    $allowed = @('.cpp', '.h', '.hpp', '.cc')
    $newest = Get-ChildItem -Path (Join-Path $repo 'aqua_core/src'), (Join-Path $repo 'aqua_core/include'),
        (Join-Path $repo 'aqua_app') -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $allowed -contains $_.Extension } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
    return $newest
}

function Invoke-Build
{
    param([string[]]$Targets)

    $arguments = @('--build', '--preset', 'windows-x64-debug', '--target') + $Targets
    Write-Host "=== 构建：$($Targets -join ' ') ==="
    # MSBuild 对同时存在的 https_proxy / HTTPS_PROXY 会报 MSB6001，先摘掉。
    $saved = @{}
    foreach ($name in 'https_proxy', 'HTTPS_PROXY', 'http_proxy', 'HTTP_PROXY') {
        $saved[$name] = [Environment]::GetEnvironmentVariable($name)
        if ($null -ne $saved[$name]) {
            [Environment]::SetEnvironmentVariable($name, $null)
        }
    }
    try {
        & cmake @arguments
        if ($LASTEXITCODE -ne 0) {
            throw "构建失败（cmake exit=$LASTEXITCODE）"
        }
    }
    finally {
        foreach ($name in $saved.Keys) {
            if ($null -ne $saved[$name]) {
                [Environment]::SetEnvironmentVariable($name, $saved[$name])
            }
        }
    }
}

function Wait-TcpPort
{
    param([int]$Port, [int]$TimeoutSec = 15)

    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    $canQuery = $null -ne (Get-Command Get-NetTCPConnection -ErrorAction SilentlyContinue)
    while ((Get-Date) -lt $deadline) {
        if ($canQuery) {
            # 查"在监听"而不是真去连一次：连一下就断会在服务端留下一条空洞会话。
            $found = Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue
            if ($found) { return $true }
        }
        else {
            try {
                $client = New-Object System.Net.Sockets.TcpClient
                $client.Connect('127.0.0.1', $Port)
                if ($client.Connected) { $client.Close(); return $true }
            }
            catch { }
        }
        Start-Sleep -Milliseconds 200
    }
    return $false
}

function Invoke-GuiCase
{
    param(
        [string]$Name,
        [string]$Exe,
        [hashtable]$Environment,
        [string]$OutDir,
        [string]$LogPath
    )

    if (-not (Test-Path $Exe)) {
        throw "找不到 $Exe —— 先构建（去掉 -SkipBuild）"
    }

    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

    $saved = @{}
    foreach ($key in $Environment.Keys) {
        $saved[$key] = [Environment]::GetEnvironmentVariable($key)
        [Environment]::SetEnvironmentVariable($key, $Environment[$key])
    }

    $proc = $null
    $timedOut = $false
    try {
        $startArgs = @{
            FilePath               = $Exe
            PassThru               = $true
            NoNewWindow            = $true
            RedirectStandardOutput = $LogPath
            RedirectStandardError  = "$LogPath.err"
        }
        if ($GuiArgs.Count -gt 0) { $startArgs['ArgumentList'] = $GuiArgs }
        $proc = Start-Process @startArgs
        # 截图落盘后 GUI 会自己退出；这里只是兜底，不让坏掉的一次挂住整条回归。
        # 超时（而不是非零退出）才是 ImGui/CRT 断言的指纹：弹窗在等人点按钮。
        if (-not $proc.WaitForExit($Seconds * 1000)) {
            $timedOut = $true
            $proc.Kill()
            $proc.WaitForExit()
        }
    }
    finally {
        foreach ($key in $saved.Keys) {
            [Environment]::SetEnvironmentVariable($key, $saved[$key])
        }
    }

    $exitCode = $(if ($timedOut) { -1 } else { $proc.ExitCode })
    $log = ''
    if (Test-Path $LogPath) { $log = Get-Content -Raw -Path $LogPath }
    if (Test-Path "$LogPath.err") {
        $err = Get-Content -Raw -Path "$LogPath.err"
        if ($err) { $log += "`n" + $err }
    }

    $hits = @()
    foreach ($marker in $failMarkers) {
        if ($log -like "*$marker*") { $hits += $marker }
    }

    $png = Join-Path $OutDir 'aqua_gui.png'
    if (Test-Path (Join-Path $OutDir 'aqua_gui.raw')) {
        & python $raw2png $OutDir | Out-Null
    }

    return [pscustomobject]@{
        Name     = $Name
        ExitCode = $exitCode
        TimedOut = $timedOut
        Markers  = $hits
        Png      = $(if (Test-Path $png) { $png } else { $null })
        Log      = $LogPath
        Output   = $log
    }
}

# ---- 主流程 --------------------------------------------------------------

if (-not (Test-Path $buildDir)) {
    throw "构建目录不存在：$buildDir（这个脚本不做 configure）"
}

$results = @()
$serverProc = $null

try {
    if (-not $SkipBuild) {
        $targets = switch ($Target) {
            'client' { @('aqua_client_gui', 'aqua_server_cli') }
            'server' { @('aqua_server_gui') }
            default { @('aqua_client_gui', 'aqua_server_gui', 'aqua_server_cli') }
        }
        Invoke-Build -Targets $targets
    }

    New-Item -ItemType Directory -Force -Path $outRoot | Out-Null
    $newestSource = Get-NewestSourceTime
    if ($newestSource) {
        Write-Host ("=" * 62)
        Write-Host ("最新源码 : {0:HH:mm:ss}  {1}" -f $newestSource.LastWriteTime,
            $newestSource.FullName.Replace($repo + '\', ''))
        Write-Host ("out      : {0}" -f $outRoot)
        if ($GuiArgs.Count -gt 0) {
            Write-Host ("gui args : {0}" -f ($GuiArgs -join ' '))
        }
        Write-Host ("=" * 62)
    }

    if ($Target -in @('client', 'both')) {
        $needServer = -not $Demo
        if ($needServer) {
            Write-Host '=== 起一个 CLI 服务端（GUI 要连接才有真实数据） ==='
            $serverLog = Join-Path $outRoot 'server_cli.log'
            $serverProc = Start-Process -FilePath $exeServerCli -PassThru -NoNewWindow `
                -RedirectStandardOutput $serverLog -RedirectStandardError "$serverLog.err"
            if (-not (Wait-TcpPort -Port 50051 -TimeoutSec 15)) {
                throw '服务端 15 s 内没有开始监听 50051'
            }
            Write-Step '服务端已就绪'
        }

        $clientEnv = @{
            SDL_VIDEODRIVER                 = 'dummy'
            AQUA_GUI_SCREENSHOT             = (Join-Path $outRoot 'client')
            AQUA_GUI_SCREENSHOT_DELAY_MS    = '3000'
        }
        if (-not [string]::IsNullOrWhiteSpace($Tab)) { $clientEnv['AQUA_GUI_OPEN_TAB'] = $Tab }
        if ($Demo) { $clientEnv['AQUA_GUI_DEMO'] = '1' } else { $clientEnv['AQUA_GUI_AUTOCONNECT'] = '1' }

        $results += Invoke-GuiCase -Name 'client' -Exe $exeClient -Environment $clientEnv `
            -OutDir (Join-Path $outRoot 'client') -LogPath (Join-Path $outRoot 'client.log')

        # 只有真连了才要求这条；-Demo 不发起连接，日志里不会有后端归属。
        if (-not $Demo) {
            $backend = ($results[-1].Output -split "`n" |
                Select-String -SimpleMatch 'playout backend=' |
                Select-Object -First 1)
            $results[-1] | Add-Member -NotePropertyName Backend -NotePropertyValue $backend -Force
        }
    }

    if ($Target -in @('server', 'both')) {
        $serverGuiEnv = @{
            SDL_VIDEODRIVER              = 'dummy'
            AQUA_GUI_SCREENSHOT          = (Join-Path $outRoot 'server')
            AQUA_GUI_SCREENSHOT_DELAY_MS = '2000'
        }
        # 服务端 GUI 用的键是 AQUA_GUI_PAGE（不是 OPEN_TAB）：同一个"高级"在两边的名字一致。
        if (-not [string]::IsNullOrWhiteSpace($Tab)) { $serverGuiEnv['AQUA_GUI_PAGE'] = $Tab }
        if ($AutoStart) { $serverGuiEnv['AQUA_GUI_AUTOSTART'] = '1' }

        $results += Invoke-GuiCase -Name 'server' -Exe $exeServer -Environment $serverGuiEnv `
            -OutDir (Join-Path $outRoot 'server') -LogPath (Join-Path $outRoot 'server.log')
    }
}
finally {
    if ($null -ne $serverProc -and -not $serverProc.HasExited) {
        $serverProc.Kill()
        $serverProc.WaitForExit(3000) | Out-Null
    }
}

# ---- 摘要与判据 ----------------------------------------------------------

$failed = $false
Write-Host ''
Write-Host '=== gui_smoke 摘要 ==='
foreach ($r in $results) {
    # 先把所有判据算完，再打印结论——否则后算的那几条只影响 $failed、不影响这一行显示。
    $ok = ($r.ExitCode -eq 0) -and ($r.Markers.Count -eq 0) -and ($null -ne $r.Png)

    $backendMissing = ($r.PSObject.Properties.Name -contains 'Backend') -and (-not $r.Backend)
    if ($backendMissing) { $ok = $false }

    $startMissing = $false
    if ($ExpectStarted -and $r.Name -eq 'server') {
        if (($r.Output -notmatch 'start requested') -or ($r.Output -match '\[error\]')) {
            $startMissing = $true
            $ok = $false
        }
    }

    $logMissing = (-not [string]::IsNullOrEmpty($ExpectLog)) -and ($r.Output -notlike "*$ExpectLog*")
    if ($logMissing) { $ok = $false }

    $logUnexpected = (-not [string]::IsNullOrEmpty($RejectLog)) -and ($r.Output -like "*$RejectLog*")
    if ($logUnexpected) { $ok = $false }

    if (-not $ok) { $failed = $true }

    Write-Host ("  [{0}] {1,-6} exit={2}  png={3}" -f $(if ($ok) { 'PASS' } else { 'FAIL' }),
        $r.Name, $r.ExitCode, $r.Png)
    if ($r.TimedOut) {
        Write-Host (@(
            "         GUI 在 $Seconds s 内没有退出：最可能是 CRT 断言弹窗"
            "         （Debug 版 ImGui 断言 = 终止/重试/忽略），也可能是截图钩子没落盘"
        ) -join "`n")
    }
    if ($r.Markers.Count -gt 0) {
        Write-Host ("         命中断言串：{0}" -f ($r.Markers -join ', '))
    }
    if ($backendMissing) {
        Write-Host '         日志里没有 playout backend= —— 分不清跑的是哪条播放路径'
    }
    if ($startMissing) {
        Write-Host '         服务没有真正起来：日志缺 start requested 或含 [error]（截图绿不等于启动成功）'
    }
    if ($logMissing) {
        Write-Host ("         日志里缺少：{0}" -f $ExpectLog)
    }
    if ($logUnexpected) {
        Write-Host ("         日志里不该出现：{0}" -f $RejectLog)
    }
    Write-Host ("         log: {0}" -f $r.Log)
}

Write-Host ''
if ($failed) {
    Write-Host '结论：失败。先看 png 与 log，再决定是布局问题还是断言。'
    exit 1
}

Write-Host '结论：通过（退出码 0、无断言串、png 已落盘）。'
if ($results.Count -gt 0 -and $results[0].Png) {
    Write-Host ("png: {0}" -f $results[0].Png)
}
exit 0
