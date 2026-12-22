param(
    [switch]$RunHmi,
    [switch]$Stop
)

# 使用 com0com 虚拟串口对做自定义协议闭环测试：
#   COM10：上位机（legacy customSerial）
#   COM11：串口模拟器（aegis_sim --serial-port）
# 依赖：com0com 已安装并创建 COM10 <-> COM11 端口对。

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Bin = Join-Path $Root 'build-mingw\bin'
$SimExe = Join-Path $Bin 'aegis_sim.exe'
$LinkCheck = Join-Path $Bin 'aegis_linkcheck.exe'
$HmiExe = Join-Path $Bin 'aegis_hmi.exe'
$SimConfig = Join-Path $Root 'configs\devices\active_serial.json'
$Fleet = Join-Path $Root 'configs\devices\fleet_serial_sim.json'
$SimPort = 'COM11'
$DevicePort = 'COM10'

# 从 CMakeCache 推导 Qt / MinGW bin，保证子进程能找到 DLL。
$buildRoot = Split-Path -Parent $Bin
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
foreach ($fallback in @('C:\Qt\Tools\mingw1510_64\bin', 'C:\Qt\Tools\mingw1310_64\bin')) {
    if (Test-Path $fallback) { $env:PATH = "$fallback;$env:PATH" }
}

function Stop-SerialSimulator {
    Get-CimInstance Win32_Process -Filter "Name='aegis_sim.exe'" -ErrorAction SilentlyContinue |
        Where-Object { $_.CommandLine -match '--serial-port' } |
        ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}

if ($Stop) {
    Stop-SerialSimulator
    Write-Host '已停止串口模拟器。'
    exit 0
}

$setupc = 'C:\Program Files (x86)\com0com\setupc.exe'
if (-not (Test-Path -LiteralPath $setupc)) {
    Write-Error '未找到 com0com，请先安装并创建虚拟串口对。'
}
$com0comDir = Split-Path -Parent $setupc

# com0com 的 setupc.exe 会在当前目录查找 com0com.inf，
# 必须在安装目录下执行，否则会报“系统找不到指定的文件”。
function Invoke-Com0com {
    param([string[]]$Arguments)
    Push-Location -LiteralPath $com0comDir
    try {
        & '.\setupc.exe' @Arguments 2>&1 | Out-String
    } finally {
        Pop-Location
    }
}

$pairs = Invoke-Com0com -Arguments @('list')
if ($pairs -notmatch $DevicePort -or $pairs -notmatch $SimPort) {
    Write-Host "com0com 未找到 $DevicePort <-> $SimPort，尝试自动创建..."
    Invoke-Com0com -Arguments @('install', "PortName=$DevicePort", "PortName=$SimPort") | Out-Null
    Start-Sleep -Milliseconds 500
    $pairs = Invoke-Com0com -Arguments @('list')
    if ($pairs -notmatch $DevicePort -or $pairs -notmatch $SimPort) {
        Write-Error "com0com 创建 $DevicePort <-> $SimPort 失败。请在 com0com 安装目录执行 setupc install PortName=$DevicePort PortName=$SimPort。"
    }
}
if (-not (Test-Path -LiteralPath $SimExe) -or -not (Test-Path -LiteralPath $LinkCheck)) {
    Write-Error '未找到 build-mingw\bin 下的可执行文件，请先执行 scripts\build.bat Release。'
}

# 注意启动顺序：
# com0com 2.2.2.0 + QSerialPort 需要先打开上位机端（COM10），
# 再打开模拟器端（COM11）开始发送，否则 Qt 串口可能收不到后续数据。
Stop-SerialSimulator
$outLog = Join-Path $env:TEMP 'aegis_serial_sim_out.log'
$errLog = Join-Path $env:TEMP 'aegis_serial_sim_err.log'
$lcOut = Join-Path $env:TEMP 'aegis_serial_linkcheck_out.log'
$lcErr = Join-Path $env:TEMP 'aegis_serial_linkcheck_err.log'
Remove-Item -LiteralPath $outLog,$errLog,$lcOut,$lcErr -ErrorAction SilentlyContinue

function Start-SerialSimulator {
    $sim = Start-Process -FilePath $SimExe `
        -ArgumentList @('--serial-port', $SimPort, '--baud', '115200', '--config', $SimConfig) `
        -WindowStyle Hidden -PassThru `
        -RedirectStandardOutput $outLog -RedirectStandardError $errLog
    Start-Sleep -Milliseconds 400
    if ($sim.HasExited) {
        Write-Host '串口模拟器启动失败：'
        if (Test-Path $errLog) { Get-Content $errLog }
        exit 1
    }
    Write-Host "串口模拟器已启动：$SimPort @ 115200（PID $($sim.Id)）"
    return $sim
}

if ($RunHmi) {
    # 先启动 HMI，让它打开 COM10 后再启动模拟器打开 COM11 发数据。
    $oldFleet = $env:AEGIS_FLEET_CONFIG
    $env:AEGIS_FLEET_CONFIG = $Fleet
    $hmi = Start-Process -FilePath $HmiExe -PassThru
    if ($null -eq $oldFleet) { Remove-Item Env:AEGIS_FLEET_CONFIG -ErrorAction SilentlyContinue }
    else { $env:AEGIS_FLEET_CONFIG = $oldFleet }
    Start-Sleep -Milliseconds 2500
    $null = Start-SerialSimulator
    Write-Host "上位机已启动（PID $($hmi.Id)），设备清单：$Fleet"
    Write-Host '停止：pwsh scripts\start_serial_demo.ps1 -Stop'
    exit 0
}

# 无界面闭环：先启动 linkcheck 打开 COM10，再启动模拟器打开 COM11。
$lc = Start-Process -FilePath $LinkCheck `
    -ArgumentList @('--fleet', $Fleet, '--timeout', '8000') `
    -WindowStyle Hidden -PassThru `
    -RedirectStandardOutput $lcOut -RedirectStandardError $lcErr
Start-Sleep -Milliseconds 900
$sim = Start-SerialSimulator
try {
    if (-not $lc.WaitForExit(20000)) {
        Stop-Process -Id $lc.Id -Force -ErrorAction SilentlyContinue
        $code = 1
    } else {
        $lc.Refresh()
        $code = $lc.ExitCode
    }
} finally {
    if (-not $sim.HasExited) { Stop-Process -Id $sim.Id -Force -ErrorAction SilentlyContinue }
}
if (Test-Path $lcOut) { Get-Content $lcOut }
if ($code -eq 0) {
    Write-Host '串口自定义协议闭环测试：PASS'
} else {
    Write-Host "串口自定义协议闭环测试：FAIL（退出码 $code）"
    if (Test-Path $lcErr) { Get-Content $lcErr -Tail 20 }
    if (Test-Path $errLog) { Get-Content $errLog -Tail 20 }
}
exit $code
