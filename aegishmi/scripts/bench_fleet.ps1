# =============================================================================
# bench_fleet.ps1 —— 1000 台设备集群压测与 HMI 主线程 CPU 采样脚本
#
# 用法（在任意目录执行）：
#   pwsh scripts\bench_fleet.ps1 -Engine v2 -Devices 1000 -RunSeconds 60
#   pwsh scripts\bench_fleet.ps1 -Engine v2 -Devices 1000 -RunSeconds 10 -SkipHmi
#   pwsh scripts\bench_fleet.ps1 -Engine legacy -Devices 10 -RunSeconds 5
#
# 流程：
#   1) 启动模拟器（1000 台多协议虚拟设备，多分片发送）；
#   2) 运行 aegis_fleet_bench 记录连接耗时、帧率、CPU、内存；
#   3) 启动 HMI（默认 v2 / 可回退 legacy），采样主 GUI 线程 CPU 占比与内存；
#   4) 输出文本与 JSON 报告（默认写入临时目录）。
# =============================================================================
param(
    [ValidateSet('v2', 'legacy')]
    [string]$Engine = 'v2',
    [int]$Devices = 1000,
    [int]$RunSeconds = 60,
    [int]$BenchRunSeconds = 5,
    [int]$PortBase = 10000,
    [string]$Fleet = '',
    [string]$BuildDir = '',
    [string]$JsonOut = '',
    [switch]$SkipHmi,
    [switch]$SkipBench,
    [switch]$KeepRunning
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    foreach ($candidate in @("$root\build-mingw\bin", "$root\build\bin", "$root\dist")) {
        if (Test-Path (Join-Path $candidate 'aegis_sim.exe')) {
            $BuildDir = $candidate
            break
        }
    }
}
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    Write-Error "未找到 aegis_sim.exe，请先执行：scripts\build.bat Release"
    exit 2
}

$simExe = Join-Path $BuildDir 'aegis_sim.exe'
$hmiExe = Join-Path $BuildDir 'aegis_hmi.exe'
$benchExe = Join-Path $BuildDir 'aegis_fleet_bench.exe'
foreach ($file in @($simExe, $benchExe)) {
    if (-not (Test-Path $file)) {
        Write-Error "缺少文件：$file（先执行 scripts\build.bat Release）"
        exit 2
    }
}

# ---- 运行时 PATH（Qt / MinGW DLL）----
$buildRoot = Split-Path -Parent $BuildDir
$cache = Join-Path $buildRoot 'CMakeCache.txt'
if (Test-Path $cache) {
    $qtLine = Select-String -Path $cache -Pattern '^Qt6_DIR:PATH=(.+)$' -ErrorAction SilentlyContinue
    if ($qtLine) {
        $qtDir = $qtLine.Matches[0].Groups[1].Value
        $qtBin = Join-Path (Split-Path (Split-Path (Split-Path $qtDir -Parent) -Parent) -Parent) 'bin'
        if (Test-Path $qtBin) { $env:PATH = "$qtBin;$env:PATH" }
    }
    $compilerLine = Select-String -Path $cache -Pattern '^CMAKE_CXX_COMPILER:FILEPATH=(.+)$' -ErrorAction SilentlyContinue
    if ($compilerLine) {
        $compilerBin = Split-Path -Parent $compilerLine.Matches[0].Groups[1].Value
        if (Test-Path $compilerBin) { $env:PATH = "$compilerBin;$env:PATH" }
    }
}
foreach ($fallback in @('C:\Qt\6.12.1\mingw_64\bin', 'C:\Qt\Tools\mingw1510_64\bin')) {
    if (Test-Path $fallback) { $env:PATH = "$fallback;$env:PATH" }
}

# ---- 线程/进程 CPU 采样辅助 ----
if (-not ('AegisBenchNative' -as [type])) {
    Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class AegisBenchNative {
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern IntPtr OpenThread(uint access, bool inherit, uint threadId);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool GetThreadTimes(IntPtr h, out long creation, out long exit, out long kernel, out long user);
    [DllImport("kernel32.dll")]
    public static extern bool CloseHandle(IntPtr h);
    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
}
"@
}

function Get-ThreadCpuSeconds([int]$ThreadId) {
    $h = [AegisBenchNative]::OpenThread(0x0040, $false, [uint32]$ThreadId)
    if ($h -eq [IntPtr]::Zero) { return $null }
    try {
        $c = [long]0; $e = [long]0; $k = [long]0; $u = [long]0
        if (-not [AegisBenchNative]::GetThreadTimes($h, [ref]$c, [ref]$e, [ref]$k, [ref]$u)) {
            return $null
        }
        return ($k + $u) * 1e-7
    }
    finally {
        [void][AegisBenchNative]::CloseHandle($h)
    }
}

function Test-LocalPort([int]$Port) {
    $client = [System.Net.Sockets.TcpClient]::new()
    try {
        $task = $client.ConnectAsync('127.0.0.1', $Port)
        return $task.Wait(200) -and $client.Connected
    }
    catch { return $false }
    finally { $client.Dispose() }
}

function New-FleetConfig([int]$Count, [int]$BasePort, [string]$Path) {
    # 压测用通道配置：无阈值（避免模拟波形周期性越限产生报警风暴干扰 CPU 口径）。
    $config = @'
{"schemaVersion":1,"channelCount":6,"sampleRateHz":10000,"channels":[
 {"name":"CH0","unit":"mV"},{"name":"CH1","unit":"mA"},{"name":"CH2","unit":"C"},
 {"name":"CH3","unit":"mV"},{"name":"CH4","unit":""},{"name":"CH5","unit":""}]}
'@
    Set-Content -Path (Join-Path (Split-Path -Parent $Path) 'bench_active.json') -Value $config -Encoding UTF8
    $sb = [System.Text.StringBuilder]::new()
    [void]$sb.Append('{"schemaVersion":1,"devices":[')
    $customCount = 700; $modbusCount = 100; $scpiCount = 100; $mqttCount = 60
    for ($i = 0; $i -lt $Count; $i++) {
        $protocol = 'custom'
        if ($i -ge 960) { $protocol = 'ethernetIp' }
        elseif ($i -ge 900) { $protocol = 'mqtt' }
        elseif ($i -ge 800) { $protocol = 'scpi' }
        elseif ($i -ge 700) { $protocol = 'modbusTcp' }
        $port = $BasePort + $i
        if ($i -gt 0) { [void]$sb.Append(',') }
        $extra = ''
        if ($protocol -eq 'scpi') {
            $extra = ',"scpiQuery":"MEAS:VOLT:DC?","scpiPollMs":100,"scpiScale":1000'
        }
        elseif ($protocol -eq 'mqtt') {
            $extra = ',"options":{"sampleHz":10}'
        }
        elseif ($protocol -eq 'ethernetIp') {
            $extra = ',"options":{"pollMs":100}'
        }
        [void]$sb.Append("{`"id`":`"bench$($i+1)`",`"name`":`"Bench-$($i+1)`",`"protocol`":`"$protocol`",`"host`":`"127.0.0.1`",`"port`":$port,`"unitId`":1,`"config`":`"bench_active.json`"$extra,`"autoConnect`":true}")
    }
    [void]$sb.Append(']}')
    Set-Content -Path $Path -Value $sb.ToString() -Encoding UTF8
}

$startedSim = $null
$startedHmi = $null
$regPath = 'HKCU:\Software\AegisLab\AegisHMI\ui'
$hadRegPath = Test-Path $regPath
$oldQuickStart = $null
if ($hadRegPath) {
    $oldQuickStart = (Get-ItemProperty -Path $regPath -Name quickStartDismissed -ErrorAction SilentlyContinue).quickStartDismissed
}

$tempDir = Join-Path $env:TEMP ("aegis_bench_" + [DateTime]::Now.ToString('yyyyMMdd_HHmmss'))
New-Item -ItemType Directory -Path $tempDir -Force | Out-Null
if ([string]::IsNullOrWhiteSpace($Fleet)) {
    $Fleet = Join-Path $tempDir 'fleet_bench_devices.json'
    New-FleetConfig -Count $Devices -BasePort $PortBase -Path $Fleet
}
if ([string]::IsNullOrWhiteSpace($JsonOut)) {
    $JsonOut = Join-Path $tempDir 'bench_result.json'
}

$benchResult = $null
$hmiResult = $null
$simResult = $null

try {
    # 清理同名旧进程，保证无人值守可重复。
    Get-Process aegis_sim, aegis_hmi -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

    Write-Host "启动模拟器：$Devices 台（127.0.0.1:$PortBase 起）..." -ForegroundColor Cyan
    $startedSim = Start-Process -FilePath $simExe `
        -ArgumentList '--fleet-count', "$Devices", '--fleet-base-port', "$PortBase" `
        -WorkingDirectory $BuildDir -WindowStyle Hidden -PassThru

    $probePorts = @($PortBase, $PortBase + 700, $PortBase + 800, $PortBase + 900, $PortBase + 999)
    $probePorts = $probePorts | Where-Object { $_ -lt ($PortBase + $Devices) }
    $deadline = (Get-Date).AddSeconds(30)
    while ((Get-Date) -lt $deadline) {
        $ready = @($probePorts | Where-Object { Test-LocalPort $_ }).Count
        if ($ready -eq $probePorts.Count) { break }
        Start-Sleep -Milliseconds 300
    }

    if (-not $SkipBench) {
        $benchJson = Join-Path $tempDir 'fleet_bench_result.json'
        Write-Host "运行 aegis_fleet_bench（engine=$Engine, run=${BenchRunSeconds}s）..." -ForegroundColor Cyan
        $benchArgs = @('--engine', $Engine, '--fleet', $Fleet,
                       '--connect-timeout', '8000', '--run-seconds', "$BenchRunSeconds",
                       '--json-out', $benchJson)
        & $benchExe @benchArgs
        $benchExit = $LASTEXITCODE
        if (Test-Path $benchJson) {
            $benchResult = Get-Content $benchJson -Raw -Encoding UTF8 | ConvertFrom-Json
        }
        Write-Host "bench 退出码：$benchExit" -ForegroundColor DarkGray
        Start-Sleep -Milliseconds 800
    }

    if (-not $SkipHmi -and (Test-Path $hmiExe)) {
        Write-Host "启动 HMI（engine=$Engine），采样主 GUI 线程 CPU ${RunSeconds}s..." -ForegroundColor Cyan
        if (-not $hadRegPath) { New-Item -Path $regPath -Force | Out-Null }
        Set-ItemProperty -Path $regPath -Name quickStartDismissed -Value 'true' -Type String
        $env:AEGIS_ENGINE = if ($Engine -eq 'legacy') { 'legacy' } else { 'v2' }
        $env:AEGIS_FLEET_CONFIG = $Fleet
        $startedHmi = Start-Process -FilePath $hmiExe `
            -ArgumentList '--auto-login', 'admin', 'admin123', '--start-monitor' `
            -WorkingDirectory $BuildDir -PassThru

        $deadline = (Get-Date).AddSeconds(15)
        while ((Get-Date) -lt $deadline) {
            $startedHmi.Refresh()
            if ($startedHmi.MainWindowHandle -ne [IntPtr]::Zero) { break }
            Start-Sleep -Milliseconds 200
        }
        Start-Sleep -Milliseconds 1500 # 等待连接与首帧稳定
        $startedHmi.Refresh()
        $hwnd = $startedHmi.MainWindowHandle
        $guiThreadId = 0
        $pidOut = [uint32]0
        if ($hwnd -ne [IntPtr]::Zero) {
            $guiThreadId = [AegisBenchNative]::GetWindowThreadProcessId($hwnd, [ref]$pidOut)
        }
        if ($guiThreadId -eq 0) {
            $guiThreadId = $startedHmi.Threads[0].Id
        }

        $cpuStart = Get-ThreadCpuSeconds -ThreadId $guiThreadId
        if ($null -eq $cpuStart) {
            $cpuStart = $startedHmi.TotalProcessorTime.TotalSeconds
        }
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        $unresponsive = 0
        while ($sw.Elapsed.TotalSeconds -lt $RunSeconds) {
            Start-Sleep -Milliseconds 500
            $startedHmi.Refresh()
            if (-not $startedHmi.Responding) { $unresponsive++ }
        }
        $elapsed = [Math]::Max(0.001, $sw.Elapsed.TotalSeconds)
        $cpuEnd = Get-ThreadCpuSeconds -ThreadId $guiThreadId
        if ($null -eq $cpuEnd) {
            $cpuEnd = $startedHmi.TotalProcessorTime.TotalSeconds
        }
        $startedHmi.Refresh()
        $memMb = [Math]::Round($startedHmi.WorkingSet64 / 1MB, 1)
        $cpuPercent = [Math]::Round(($cpuEnd - $cpuStart) / $elapsed * 100.0, 2)
        $hmiResult = [pscustomobject]@{
            engine = $Engine
            devices = $Devices
            runSeconds = [Math]::Round($elapsed, 2)
            guiThreadId = $guiThreadId
            mainThreadCpuPercent = $cpuPercent
            memoryMB = $memMb
            unresponsiveSamples = $unresponsive
        }
        Write-Host ("HMI 主线程 CPU：{0}%  内存：{1} MB  无响应采样：{2}" -f $cpuPercent, $memMb, $unresponsive) -ForegroundColor Green
    }

    if ($null -ne $startedSim -and -not $startedSim.HasExited) {
        $startedSim.Refresh()
        $simMemMb = [Math]::Round($startedSim.WorkingSet64 / 1MB, 1)
        $simResult = [pscustomobject]@{
            devices = $Devices
            memoryMB = $simMemMb
        }
        Write-Host ("FleetServer 进程内存：{0} MB" -f $simMemMb) -ForegroundColor Green
    }
}
finally {
    if ($null -ne $startedHmi -and -not $KeepRunning) {
        Stop-Process -Id $startedHmi.Id -Force -ErrorAction SilentlyContinue
    }
    if ($null -ne $startedSim -and -not $KeepRunning) {
        Stop-Process -Id $startedSim.Id -Force -ErrorAction SilentlyContinue
    }
    # 恢复快速上手提示原状态。
    try {
        if ($null -eq $oldQuickStart) {
            Remove-ItemProperty -Path $regPath -Name quickStartDismissed -ErrorAction SilentlyContinue
        } else {
            Set-ItemProperty -Path $regPath -Name quickStartDismissed -Value $oldQuickStart -ErrorAction SilentlyContinue
        }
    } catch { }
}

$report = [ordered]@{
    timestamp = [DateTime]::Now.ToString('o')
    engine = $Engine
    devices = $Devices
    fleet = $Fleet
    bench = $benchResult
    hmi = $hmiResult
    simulator = $simResult
}
$report | ConvertTo-Json -Depth 6 | Set-Content -Path $JsonOut -Encoding UTF8
Write-Host "报告已写入：$JsonOut" -ForegroundColor Cyan
