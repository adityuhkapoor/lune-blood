<#
.SYNOPSIS
    Build lune-blood natively on Windows x86_64.
.PARAMETER LuauTag
    Upstream luau-lang/luau tag to clone when third_party/luau is missing (default: 0.751).
.PARAMETER Jobs
    Parallel build jobs for CMake (default: processor count).
.PARAMETER Install
    Atomically copy built binary to $InstallDir.
.PARAMETER InstallDir
    Target installation directory (default: $env:LOCALAPPDATA\lune-blood).
#>
param(
    [string]$LuauTag = "0.751",
    [int]$Jobs = 0,
    [switch]$Install,
    [string]$InstallDir = ""
)

$ErrorActionPreference = "Stop"

$Root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$BuildDir = Join-Path $Root "build"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

if ($Jobs -le 0) {
    $Jobs = [Environment]::ProcessorCount
    if ($Jobs -le 0) { $Jobs = 8 }
}

# Locate Blood compiler
$BloodBin = if ($env:BLOOD_BIN) { $env:BLOOD_BIN } else { $null }
if (-not $BloodBin) {
    $Cmd = Get-Command "blood.exe" -ErrorAction SilentlyContinue
    if (-not $Cmd) { $Cmd = Get-Command "blood" -ErrorAction SilentlyContinue }
    if ($Cmd) {
        $BloodBin = $Cmd.Source
    } elseif (Test-Path (Join-Path $env:USERPROFILE ".blood\bin\blood.exe")) {
        $BloodBin = Join-Path $env:USERPROFILE ".blood\bin\blood.exe"
    } else {
        throw "Blood compiler not found on PATH (or %USERPROFILE%\.blood\bin\blood.exe). Set BLOOD_BIN."
    }
}

# 1. Fetch upstream Luau (MIT) if not already present
$LuauDir = Join-Path $Root "third_party\luau"
if (-not (Test-Path (Join-Path $LuauDir "CMakeLists.txt"))) {
    Write-Host "==> Cloning luau-lang/luau @ $LuauTag..."
    New-Item -ItemType Directory -Force -Path (Join-Path $Root "third_party") | Out-Null
    & git clone --depth 1 --branch $LuauTag https://github.com/luau-lang/luau.git $LuauDir
    if ($LASTEXITCODE -ne 0) { throw "git clone luau failed with exit code $LASTEXITCODE" }
}

# 2. Build static Luau VM + Compiler + CodeGen + C++ bridge
Write-Host "==> Building luau_bridge (Release, $Jobs jobs)..."
$CmakeArgs = @("-S", $Root, "-B", $BuildDir, "-DCMAKE_BUILD_TYPE=Release")
if (Get-Command "ninja.exe" -ErrorAction SilentlyContinue) {
    $CmakeArgs += @("-G", "Ninja")
} elseif (Get-Command "ninja" -ErrorAction SilentlyContinue) {
    $CmakeArgs += @("-G", "Ninja")
}
& cmake @CmakeArgs
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed with exit code $LASTEXITCODE" }

& cmake --build $BuildDir --config Release --target luau_bridge -j $Jobs
if ($LASTEXITCODE -ne 0) { throw "cmake build luau_bridge failed with exit code $LASTEXITCODE" }

# 3. Fetch Blood dependencies and build release binary
Push-Location $Root
try {
    & $BloodBin pkg fetch | Out-Null
    Write-Host "==> Typechecking lune-blood..."
    & $BloodBin check
    if ($LASTEXITCODE -ne 0) { throw "blood check failed with exit code $LASTEXITCODE" }

    $OutExe = Join-Path $BuildDir "lune-blood.exe"
    if (-not $env:BLOOD_CPU) { $env:BLOOD_CPU = "native" }
    Write-Host "==> Building Windows x86_64 binary (--opt 3, BLOOD_CPU=$env:BLOOD_CPU)..."
    & $BloodBin build --opt 3 -o $OutExe
    if ($LASTEXITCODE -ne 0) { throw "blood build failed with exit code $LASTEXITCODE" }

    Write-Host "==> Built: $OutExe"
    & $OutExe --version

    if ($Install) {
        if (-not $InstallDir) {
            $InstallDir = Join-Path $env:LOCALAPPDATA "lune-blood"
        }
        New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
        $TmpExe = Join-Path $InstallDir ".lune-blood.tmp.$PID.exe"
        $DstExe = Join-Path $InstallDir "lune-blood.exe"
        Copy-Item -Force $OutExe $TmpExe
        Move-Item -Force $TmpExe $DstExe
        Write-Host "==> Installed atomically: $DstExe"
    }
} finally {
    Pop-Location
}
