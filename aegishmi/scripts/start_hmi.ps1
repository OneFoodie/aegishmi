param(
    [switch]$Wait
)

# 单纯启动 AegisHMI 进程（不启动任何模拟器、不修改环境变量配置）。
# 用法：pwsh scripts\start_hmi.ps1
# 本机 SCSI 透传需要管理员权限运行 HMI。

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Bin = Join-Path $Root 'build-mingw\bin'
$HmiExe = Join-Path $Bin 'aegis_hmi.exe'
if (-not (Test-Path -LiteralPath $HmiExe)) {
    Write-Error "未找到 $HmiExe，请先执行 scripts\build.bat Release。"
}

# 从 CMakeCache 推导 Qt / MinGW bin，保证子进程能找到 DLL。
$buildRoot = Split-Path -Parent $Bin
$cache = Join-Path $buildRoot 'CMakeCache.txt'
if (Test-Path -LiteralPath $cache) {
    $qtLine = Select-String -Path $cache -Pattern '^Qt6_DIR:PATH=(.+)$' -ErrorAction SilentlyContinue
    if ($qtLine) {
        $qtDir = $qtLine.Matches[0].Groups[1].Value
        $qtBin = Join-Path (Split-Path (Split-Path (Split-Path $qtDir -Parent) -Parent) -Parent) 'bin'
        if (Test-Path -LiteralPath $qtBin) { $env:PATH = "$qtBin;$env:PATH" }
    }
    $compilerLine = Select-String -Path $cache -Pattern '^CMAKE_CXX_COMPILER:FILEPATH=(.+)$' -ErrorAction SilentlyContinue
    if ($compilerLine) {
        $compilerBin = Split-Path -Parent $compilerLine.Matches[0].Groups[1].Value
        if (Test-Path -LiteralPath $compilerBin) { $env:PATH = "$compilerBin;$env:PATH" }
    }
}
foreach ($fallback in @('C:\Qt\Tools\mingw1510_64\bin', 'C:\Qt\Tools\mingw1310_64\bin')) {
    if (Test-Path -LiteralPath $fallback) { $env:PATH = "$fallback;$env:PATH" }
}

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host '提示：当前非管理员权限，本机 SCSI 透传功能可能无法打开物理磁盘。'
}

if ($Wait) {
    $proc = Start-Process -FilePath $HmiExe -WorkingDirectory $Root -PassThru -Wait
    Write-Host "AegisHMI 已退出（退出码 $($proc.ExitCode)）。"
} else {
    $proc = Start-Process -FilePath $HmiExe -WorkingDirectory $Root -PassThru
    Write-Host "AegisHMI 已启动（PID $($proc.Id)），程序：$HmiExe"
}
