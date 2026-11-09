<#
.SYNOPSIS
    Sample WASAPI microphone clock telemetry for one capture run.

.DESCRIPTION
    Starts aqua_server_cli with the selected INPUT endpoint, captures for the requested
    duration, then prints the relevant capture diagnostic rows. The clock fields are
    comparable only while capgen and posepoch stay unchanged and posok=true.
#>
[CmdletBinding()]
param(
    [int]$Seconds = 60,
    [string]$BuildDir = '',
    [string]$CaptureDeviceId = '',
    [string]$Tag = 'mic-clock'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $root 'cmake_build\windows-x64-debug\aqua_app\Debug'
}
$serverExe = Join-Path $BuildDir 'aqua_server_cli.exe'
if (-not (Test-Path $serverExe)) { throw "aqua_server_cli.exe not found: $serverExe" }

$outDir = Join-Path $root 'temp\capture-clock'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$logPath = Join-Path $outDir "$stamp-$Tag.log"
$tcpPort = 50153
$udpPort = 50154
$argsList = @('--ipv4', '127.0.0.1', '--ipv6', 'none',
    '--tcp-port', "$tcpPort", '--udp-port', "$udpPort",
    '--capture', 'input', '--log-level', 'debug', '--log-file', $logPath)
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

Write-Host "Capture-clock log: $logPath"
if (Test-Path $logPath) {
    $rows = @(Select-String -Path $logPath -Pattern 'capture\{')
    Write-Host "Capture snapshots: $($rows.Count)"
    if ($rows.Count -gt 0) {
        Write-Host 'First capture snapshot:'
        Write-Host $rows[0].Line
        Write-Host 'Last capture snapshot:'
        Write-Host $rows[-1].Line
    }
}
