# =============================================================================
# start_fleet1000.ps1 —— 一键启动 1000 台多协议虚拟设备模拟器 + HMI
#
# 用法（在任意目录执行）：
#   pwsh scripts\start_fleet1000.ps1              # 启动模拟器与 HMI
#   pwsh scripts\start_fleet1000.ps1 -NoHmi        # 只启动模拟器
#   pwsh scripts\start_fleet1000.ps1 -Stop         # 停止模拟器与 HMI
#
# 端口/协议分配（见 src/core/fleet_layout.h）：
#   10000-10699 自定义 700 台；10700-10799 Modbus TCP 100 台；
#   10800-10899 SCPI 100 台；10900-10959 MQTT 60 台；10960-10999 EtherNet/IP 40 台。
#
# 启动后在 HMI 点击“发现设备”，会自动扫描 127.0.0.1:10000-10999，
# 勾选“添加并连接勾选设备”后 1000 台设备会全部建立并保持连接。
# =============================================================================
param(
    [string]$BuildDir = "",
    [int]$FleetCount = 1000,
    [switch]$NoHmi,
    [switch]$Stop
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
    Write-Error "未找到 aegis_sim.exe，请先执行：cmake --build build-mingw"
    exit 2
}

$simExe = Join-Path $BuildDir 'aegis_sim.exe'
$hmiExe = Join-Path $BuildDir 'aegis_hmi.exe'
foreach ($file in @($simExe)) {
    if (-not (Test-Path $file)) {
        Write-Error "缺少文件：$file（先执行 cmake --build build-mingw）"
        exit 2
    }
}

# ---- 运行时 PATH：从 CMakeCache 推导 Qt / MinGW bin，避免找不到 DLL ----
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
foreach ($fallback in @('C:\Qt\Tools\mingw1510_64\bin', 'C:\Qt\Tools\mingw1310_64\bin', 'D:\Qt\Tools\mingw1310_64\bin')) {
    if (Test-Path $fallback) { $env:PATH = "$fallback;$env:PATH" }
}

# ---- 停止模式 ----
if ($Stop) {
    Get-Process aegis_hmi -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Get-Process aegis_sim -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Write-Host "已停止 aegis_hmi / aegis_sim。" -ForegroundColor Yellow
    exit 0
}

function Test-LocalPort([int]$Port) {
    $client = [System.Net.Sockets.TcpClient]::new()
    try {
        $task = $client.ConnectAsync('127.0.0.1', $Port)
        return $task.Wait(300) -and $client.Connected
    }
    catch {
        return $false
    }
    finally {
        $client.Dispose()
    }
}

# ---- 启动模拟器（已有进程且 5 个协议段的抽查端口全部就绪才复用）----
$probePorts = @(10000, 10700, 10800, 10900, 10999)
$sim = Get-Process aegis_sim -ErrorAction SilentlyContinue | Select-Object -First 1
if ($null -ne $sim) {
    $notReady = @($probePorts | Where-Object { -not (Test-LocalPort $_) })
    if ($notReady.Count -gt 0) {
        Write-Error "检测到已有 aegis_sim 进程，但集群端口未全部就绪（$($notReady -join ', ')），请先执行：pwsh scripts\start_fleet1000.ps1 -Stop"
        exit 2
    }
    Write-Host "检测到已有 aegis_sim 进程（PID $($sim.Id)）且集群端口已就绪，直接复用。" -ForegroundColor Yellow
}
else {
    Write-Host "启动模拟器：$FleetCount 台多协议虚拟设备（127.0.0.1:10000-10999）..." -ForegroundColor Cyan
    $simLog = Join-Path $env:TEMP 'aegis_sim_fleet1000.log'
    $simErr = Join-Path $env:TEMP 'aegis_sim_fleet1000.err'
    $sim = Start-Process -FilePath $simExe `
        -ArgumentList '--fleet-count', "$FleetCount" `
        -WorkingDirectory $BuildDir -WindowStyle Hidden `
        -RedirectStandardOutput $simLog -RedirectStandardError $simErr -PassThru
}

# ---- 等待 5 个协议代表端口全部就绪 ----
$deadline = (Get-Date).AddSeconds(30)
$allReady = $false
while ((Get-Date) -lt $deadline) {
    $ready = @($probePorts | Where-Object { Test-LocalPort $_ }).Count
    if ($ready -eq $probePorts.Count) { $allReady = $true; break }
    Start-Sleep -Milliseconds 500
}
if (-not $allReady) {
    Write-Warning "模拟器端口未全部就绪，请查看日志：$env:TEMP\aegis_sim_fleet1000.err"
}

# ---- 启动 HMI ----
if (-not $NoHmi) {
    if (-not (Test-Path $hmiExe)) {
        Write-Warning "未找到 $hmiExe，跳过 HMI 启动。"
    }
    elseif ($null -ne (Get-Process aegis_hmi -ErrorAction SilentlyContinue)) {
        Write-Host "检测到 aegis_hmi 已在运行。" -ForegroundColor Yellow
    }
    else {
        Start-Process -FilePath $hmiExe -WorkingDirectory $BuildDir
        Write-Host "已启动 HMI。" -ForegroundColor Green
    }
}

Write-Host ""
Write-Host "1000 台虚拟设备已就绪：" -ForegroundColor Green
Write-Host "  自定义 700 台  127.0.0.1:10000-10699" -ForegroundColor DarkGray
Write-Host "  Modbus 100 台  127.0.0.1:10700-10799" -ForegroundColor DarkGray
Write-Host "  SCPI   100 台  127.0.0.1:10800-10899" -ForegroundColor DarkGray
Write-Host "  MQTT    60 台  127.0.0.1:10900-10959" -ForegroundColor DarkGray
Write-Host "  EIP     40 台  127.0.0.1:10960-10999" -ForegroundColor DarkGray
Write-Host ""
Write-Host "在 HMI 点击“发现设备” → 勾选全部 → “添加并连接勾选设备”，即可保持 1000 条连接。" -ForegroundColor Cyan
Write-Host "停止：pwsh scripts\start_fleet1000.ps1 -Stop" -ForegroundColor DarkGray
