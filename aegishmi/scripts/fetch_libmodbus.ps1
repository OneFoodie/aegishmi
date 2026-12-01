# =============================================================================
# fetch_libmodbus.ps1 —— 拉取 libmodbus 源码（固定 v3.1.12，校验 commit）
#
# 用法（在 aegishmi 目录下，任选其一）：
#   powershell -ExecutionPolicy Bypass -File scripts\fetch_libmodbus.ps1
#   powershell -ExecutionPolicy Bypass -File scripts\fetch_libmodbus.ps1 -Source D:\downloads\libmodbus
#
# 说明：
#   - 上游仓库没有 CMakeLists.txt，构建由顶层 CMake 直接编译 src 下的源码，
#     因此这里只负责把固定版本的源码放进 third_party/libmodbus。
#   - 固定 tag + commit 校验，保证依赖版本可复现（LGPL-2.1-or-later）。
#   - CMake 只探测 third_party/libmodbus/src/modbus.c 是否存在；
#     不存在时自动关闭 Modbus 适配层，其余功能不受影响。
# =============================================================================
param(
    [string]$Version = "v3.1.12",
    [string]$Commit = "9af6c16074df566551bca0a7c37443e48f216289",
    [string]$Source = ""
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot          # aegishmi 目录
$thirdParty = Join-Path $root "third_party"
$target = Join-Path $thirdParty "libmodbus"

if (Test-Path (Join-Path $target "src\modbus.c")) {
    Write-Host "[skip] third_party/libmodbus 已存在" -ForegroundColor Yellow
    exit 0
}

if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    throw "未找到 git，请先安装 Git，或用 -Source 指定已下载的 libmodbus 源码目录"
}

New-Item -ItemType Directory -Force -Path $thirdParty | Out-Null

$checkout = $Source
$tempDir = $null
if ([string]::IsNullOrWhiteSpace($checkout)) {
    $tempDir = Join-Path $env:TEMP ("libmodbus-clone-" + [Guid]::NewGuid().ToString("N"))
    Write-Host "[info] 克隆 libmodbus $Version"
    git clone --depth 1 --branch $Version https://github.com/stephane/libmodbus.git $tempDir
    if ($LASTEXITCODE -ne 0) {
        throw "git clone 失败（tag $Version）"
    }
    $checkout = $tempDir
}

# 固定版本校验：HEAD 必须与脚本约定的 commit 一致，避免上游 tag 被改写。
$head = (git -C $checkout rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0) {
    throw "无法读取 $checkout 的 commit（-Source 需指向 git 仓库）"
}
if ($head -ne $Commit) {
    throw "libmodbus commit 不匹配：期望 $Commit，实际 $head"
}
Write-Host "[ok] 版本校验通过：$Version ($head)"

Write-Host "[info] 复制源码到 $target"
Copy-Item -Path $checkout -Destination $target -Recurse -Force
# 上游 .git 目录与构建产物不属于依赖源码，复制后立即清理。
$gitDir = Join-Path $target ".git"
if (Test-Path $gitDir) {
    Remove-Item -Recurse -Force $gitDir
}
if ($null -ne $tempDir -and (Test-Path $tempDir)) {
    Remove-Item -Recurse -Force $tempDir
}

Write-Host "[ok] libmodbus 已就绪：$target" -ForegroundColor Green
Write-Host "     重新执行 scripts\build.bat 即可启用 Modbus 适配层。" -ForegroundColor Green
