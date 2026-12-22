param(
    [switch]$RunHmi,
    [switch]$Stop
)

# 一台设备两条独立链路：
#   main：自定义协议 TCP 127.0.0.1:29527（v2 引擎）
#   aux ：自定义协议串口 COM10 @ 115200（legacy + SerialTransport）
# 模拟器：
#   aegis_sim --port 29527              → TCP 对端
#   aegis_sim --serial-port COM11       → 串口对端（com0com COM10 <-> COM11）

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Bin = Join-Path $Root 'build-mingw\bin'
$SimExe = Join-Path $Bin 'aegis_sim.exe'
$LinkCheck = Join-Path $Bin 'aegis_linkcheck.exe'
$HmiExe = Join-Path $Bin 'aegis_hmi.exe'
$TcpConfig = Join-Path $Root 'configs\devices\active.json'
$SerialConfig = Join-Path $Root 'configs\devices\active_serial.json'
$Fleet = Join-Path $Root 'configs\devices\fleet_tcp_serial.json'
$TcpPort = 29527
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

function Stop-DualSimulators {
    Get-CimInstance Win32_Process -Filter "Name='aegis_sim.exe'" -ErrorAction SilentlyContinue |
        Where-Object { $_.CommandLine -match '--serial-port' -or $_.CommandLine -match "--port\s+$TcpPort\b" } |
        ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}

if ($Stop) {
    Stop-DualSimulators
    Write-Host '已停止 TCP / 串口模拟器。'
    exit 0
}

$setupc = 'C:\Program Files (x86)\com0com\setupc.exe'
if (-not (Test-Path -LiteralPath $setupc)) {
    Write-Error '未找到 com0com，请先安装并创建虚拟串口对。'
}
$com0comDir = Split-Path -Parent $setupc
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
        Write-Error "com0com 创建 $DevicePort <-> $SimPort 失败。"
    }
}
if (-not (Test-Path -LiteralPath $SimExe) -or -not (Test-Path -LiteralPath $LinkCheck)) {
    Write-Error '未找到 build-mingw\bin 下的可执行文件，请先执行 scripts\build.bat Release。'
}

Stop-DualSimulators
$tcpOut = Join-Path $env:TEMP 'aegis_dual_tcp_out.log'
$tcpErr = Join-Path $env:TEMP 'aegis_dual_tcp_err.log'
$serOut = Join-Path $env:TEMP 'aegis_dual_serial_out.log'
$serErr = Join-Path $env:TEMP 'aegis_dual_serial_err.log'
$lcOut = Join-Path $env:TEMP 'aegis_dual_linkcheck_out.log'
$lcErr = Join-Path $env:TEMP 'aegis_dual_linkcheck_err.log'
Remove-Item -LiteralPath $tcpOut,$tcpErr,$serOut,$serErr,$lcOut,$lcErr -ErrorAction SilentlyContinue

function Start-TcpSimulator {
    $tcp = Start-Process -FilePath $SimExe `
        -ArgumentList @('--port', "$TcpPort", '--modbus-port', '0', '--opcua-port', '0',
                        '--scpi-port', '0', '--mqtt-port', '0', '--eip-port', '0',
                        '--hsms-port', '0', '--fleet-count', '0', '--config', $TcpConfig) `
        -WindowStyle Hidden -PassThru `
        -RedirectStandardOutput $tcpOut -RedirectStandardError $tcpErr
    Start-Sleep -Milliseconds 500
    if ($tcp.HasExited) {
        Write-Host 'TCP 模拟器启动失败：'
        if (Test-Path $tcpOut) { Get-Content $tcpOut }
        if (Test-Path $tcpErr) { Get-Content $tcpErr }
        exit 1
    }
    Write-Host "TCP 模拟器已启动：127.0.0.1:$TcpPort（PID $($tcp.Id)）"
    return $tcp
}

function Start-SerialSimulator {
    $ser = Start-Process -FilePath $SimExe `
        -ArgumentList @('--serial-port', $SimPort, '--baud', '115200', '--config', $SerialConfig) `
        -WindowStyle Hidden -PassThru `
        -RedirectStandardOutput $serOut -RedirectStandardError $serErr
    Start-Sleep -Milliseconds 400
    if ($ser.HasExited) {
        Write-Host '串口模拟器启动失败：'
        if (Test-Path $serOut) { Get-Content $serOut }
        if (Test-Path $serErr) { Get-Content $serErr }
        exit 1
    }
    Write-Host "串口模拟器已启动：$SimPort @ 115200（PID $($ser.Id)）"
    return $ser
}

if ($RunHmi) {
    $tcp = Start-TcpSimulator
    $oldFleet = $env:AEGIS_FLEET_CONFIG
    $env:AEGIS_FLEET_CONFIG = $Fleet
    $hmi = Start-Process -FilePath $HmiExe -PassThru
    if ($null -eq $oldFleet) { Remove-Item Env:AEGIS_FLEET_CONFIG -ErrorAction SilentlyContinue }
    else { $env:AEGIS_FLEET_CONFIG = $oldFleet }
    # 等 HMI 打开 COM10 后再打开 COM11 发串口数据。
    Start-Sleep -Milliseconds 2500
    $ser = Start-SerialSimulator
    Write-Host "上位机已启动（PID $($hmi.Id)），设备清单：$Fleet"
    Write-Host '停止：pwsh scripts\start_dual_link_demo.ps1 -Stop'
    exit 0
}

$tcp = Start-TcpSimulator
$lc = Start-Process -FilePath $LinkCheck `
    -ArgumentList @('--fleet', $Fleet, '--timeout', '8000') `
    -WindowStyle Hidden -PassThru `
    -RedirectStandardOutput $lcOut -RedirectStandardError $lcErr
Start-Sleep -Milliseconds 900
$ser = Start-SerialSimulator
try {
    if (-not $lc.WaitForExit(20000)) {
        Stop-Process -Id $lc.Id -Force -ErrorAction SilentlyContinue
        $code = 1
    } else {
        $lc.Refresh()
        $code = $lc.ExitCode
    }
} finally {
    foreach ($proc in @($tcp, $ser)) {
        if ($proc -and -not $proc.HasExited) {
            Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
        }
    }
}
if (Test-Path $lcOut) { Get-Content $lcOut }
if ($code -eq 0) {
    Write-Host 'TCP + 串口双链路闭环测试：PASS'
} else {
    Write-Host "TCP + 串口双链路闭环测试：FAIL（退出码 $code）"
    if (Test-Path $lcErr) { Get-Content $lcErr -Tail 20 }
    if (Test-Path $tcpErr) { Get-Content $tcpErr -Tail 20 }
    if (Test-Path $serErr) { Get-Content $serErr -Tail 20 }
}
exit $code
