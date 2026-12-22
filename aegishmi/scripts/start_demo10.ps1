# =============================================================================
# start_demo10.ps1 —— 一键启动 10 台模拟仪表 + 上位机（演示环境）
#
# 用法（在任意目录执行）：
#   pwsh scripts\start_demo10.ps1              # 启动 10 台模拟仪表 + HMI
#   pwsh scripts\start_demo10.ps1 -NoHmi       # 只启动模拟仪表
#   pwsh scripts\start_demo10.ps1 -Wait        # 启动后等待 HMI 退出再结束脚本
#   pwsh scripts\start_demo10.ps1 -Stop        # 停止 HMI 与全部模拟仪表
#
# 前置：已构建 build-mingw\bin\aegis_sim.exe / aegis_hmi.exe / aegis_linkcheck.exe
#       （未构建时执行 cmake --build build-mingw -j 8）
# =============================================================================
param(
    [string]$BuildDir = "",
    [string]$Fleet = "",
    [switch]$NoHmi,
    [switch]$SkipCheck,
    [switch]$Stop,
    [switch]$Wait
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot

# ---- 定位构建目录 ----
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
$checkExe = Join-Path $BuildDir 'aegis_linkcheck.exe'
if ([string]::IsNullOrWhiteSpace($Fleet)) {
    $Fleet = Join-Path $root 'configs\devices\fleet_10sim.json'
}
$simConfig = Join-Path $root 'configs\devices\active.json'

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

# 过滤已退出但进程句柄仍被父进程持有的僵尸进程（Get-Process 仍可能返回 HasExited=True 的条目）。
function Get-ActiveProcess {
    param([string]$Name)
    Get-Process -Name $Name -ErrorAction SilentlyContinue | Where-Object {
        try { -not $_.HasExited } catch { $true }
    }
}

# ---- 停止模式 ----
if ($Stop) {
    Get-ActiveProcess 'aegis_hmi' | Stop-Process -Force -ErrorAction SilentlyContinue
    Get-ActiveProcess 'aegis_sim' | Stop-Process -Force -ErrorAction SilentlyContinue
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

# ---- 校验输入文件 ----
foreach ($file in @($simExe, $Fleet, $simConfig)) {
    if (-not (Test-Path $file)) {
        Write-Error "缺少文件：$file"
        exit 2
    }
}

$fleetData = Get-Content $Fleet -Raw | ConvertFrom-Json
$devices = @($fleetData.devices)
if ($devices.Count -eq 0) {
    Write-Error "清单中没有设备：$Fleet"
    exit 2
}

# ---- 启动模拟器（已有进程且清单端口全部就绪才复用，避免误复用其它拓扑）----
$existing = @(Get-ActiveProcess 'aegis_sim')
if ($existing.Count -gt 0) {
    $notReady = @($devices | ForEach-Object { [int]$_.port } | Where-Object { -not (Test-LocalPort $_) })
    if ($notReady.Count -gt 0) {
        Write-Error "检测到已有 aegis_sim 进程，但清单端口未全部就绪（$($notReady -join ', ')），请先执行：pwsh scripts\start_demo10.ps1 -Stop"
        exit 2
    }
    Write-Host "检测到已有 $($existing.Count) 个 aegis_sim 进程且端口已就绪，直接复用。" -ForegroundColor Yellow
}
else {
    Write-Host "启动 $($devices.Count) 台模拟仪表..." -ForegroundColor Cyan
    foreach ($device in $devices) {
        Start-Process -FilePath $simExe -WorkingDirectory $root -WindowStyle Hidden -ArgumentList @(
            '--port', "$($device.port)",
            '--modbus-port', '0',
            '--opcua-port', '0',
            '--scpi-port', '0',
            '--mqtt-port', '0',
            '--eip-port', '0',
            '--hsms-port', '0',
            '--fleet-count', '0',
            '--config', $simConfig
        ) | Out-Null
    }
}

# ---- 等待全部端口就绪（最多 20 秒）----
$deadline = (Get-Date).AddSeconds(20)
$pending = @($devices | ForEach-Object { [int]$_.port })
while ($pending.Count -gt 0 -and (Get-Date) -lt $deadline) {
    $pending = @($pending | Where-Object { -not (Test-LocalPort $_) })
    if ($pending.Count -gt 0) { Start-Sleep -Milliseconds 200 }
}
if ($pending.Count -gt 0) {
    Write-Warning "以下端口未就绪：$($pending -join ', ')"
}
else {
    Write-Host "端口已就绪：$($devices.Count)/$($devices.Count)" -ForegroundColor Green
}

# ---- 可选：连接预检 ----
if (-not $SkipCheck -and (Test-Path $checkExe)) {
    Write-Host "运行连接预检..." -ForegroundColor Cyan
    & $checkExe --fleet $Fleet --timeout 20000 | Out-Null
    if ($LASTEXITCODE -eq 0) {
        Write-Host "连接预检通过。" -ForegroundColor Green
    }
    else {
        Write-Warning "连接预检失败（退出码 $LASTEXITCODE），请查看上方输出。"
    }
}

# ---- 启动上位机 ----
$hmiProcess = $null
if (-not $NoHmi) {
    if (-not (Test-Path $hmiExe)) {
        Write-Warning "未找到 $hmiExe，跳过 HMI 启动。"
    }
    elseif (@(Get-ActiveProcess 'aegis_hmi').Count -gt 0) {
        Write-Host "检测到 aegis_hmi 已在运行。" -ForegroundColor Yellow
    }
    else {
        $env:AEGIS_FLEET_CONFIG = (Resolve-Path $Fleet).Path
        $hmiProcess = Start-Process -FilePath $hmiExe -WorkingDirectory $root -PassThru
        Start-Sleep -Milliseconds 600
        if ($hmiProcess.HasExited) {
            Write-Warning "上位机启动后立即退出（退出码 $($hmiProcess.ExitCode)），请检查 Qt/MinGW PATH 或依赖 DLL。"
            $hmiProcess = $null
        }
        else {
            Write-Host "已启动上位机（PID $($hmiProcess.Id)）。" -ForegroundColor Green
        }
    }
}

Write-Host ""
Write-Host "演示环境已就绪：" -ForegroundColor Green
Write-Host "  模拟仪表 $($devices.Count) 台，端口 $($devices[0].port)-$($devices[-1].port)" -ForegroundColor DarkGray
Write-Host "  设备清单 $Fleet" -ForegroundColor DarkGray
if (-not $NoHmi) {
    Write-Host "  上位机账号 admin/admin123、operator/operator123、viewer/viewer123" -ForegroundColor DarkGray
}
Write-Host "停止：pwsh scripts\start_demo10.ps1 -Stop" -ForegroundColor DarkGray

# ---- 可选：等待 HMI 退出 ----
if ($Wait -and $null -ne $hmiProcess) {
    Write-Host "等待上位机退出..." -ForegroundColor Cyan
    Wait-Process -Id $hmiProcess.Id -ErrorAction SilentlyContinue
    Write-Host "上位机已退出。模拟仪表仍在运行，停止请执行：pwsh scripts\start_demo10.ps1 -Stop" -ForegroundColor Yellow
}
