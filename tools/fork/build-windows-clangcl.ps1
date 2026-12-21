# SPDX-License-Identifier: GPL-3.0-or-later
#
# Windows build of the Eden-RL fork: clang-cl + lld-link, ThinLTO, -O3, tuned for one CPU,
# optionally profile-guided (PGO).
#
#   Normal PGO build (what the release binary is):
#     .\tools\fork\build-windows-clangcl.ps1 -ProfData C:\path\eden-rl.profdata
#   Instrumented build, for recording your own profile:
#     .\tools\fork\build-windows-clangcl.ps1 -Instrument -ProfileDir C:\path\profiles
#   Plain optimised build, no PGO:
#     .\tools\fork\build-windows-clangcl.ps1
#
# Needs: Visual Studio 2022 (Desktop C++ workload, for the Windows SDK and ml64), LLVM/clang 20,
# CMake 3.22+, Ninja, and glslangValidator (Vulkan SDK) on PATH or passed as
#   -CMakeArgs '-DGLSLANGVALIDATOR=C:/path/glslangValidator.exe'. Run from the repository root.
# Dependencies are downloaded into <repo>\.cache\cpm on the first configure (about 1.7 GB).

[CmdletBinding()]
param(
    [string]$ProfData,                          # .profdata to optimise with
    [switch]$Instrument,                       # build the profile-recording binary instead
    [string]$ProfileDir = "$PWD\pgo-profiles", # where an instrumented build writes .profraw files
    [string]$Arch = 'znver4',                  # -march/-mtune; use 'x86-64-v3' for a generic AVX2 build (see note below)
    [string]$LLVM = "$env:ProgramFiles\LLVM",  # LLVM install root (contains bin\clang-cl.exe)
    [string]$BuildDir = "$PWD\build-clangcl",
    [int]$Jobs = 12,                           # -O3 + ThinLTO uses a lot of RAM per job
    [string[]]$CMakeArgs = @()                 # extra -D options, e.g. '-DCPM_SOURCE_CACHE=C:/cpm'
)
$ErrorActionPreference = 'Stop'
$src = (Get-Location).Path
if (-not (Test-Path "$src\src\yuzu")) { throw 'Run this from the repository root.' }
$clang = "$LLVM\bin\clang-cl.exe"
if (-not (Test-Path $clang)) { throw "clang-cl not found at $clang (pass -LLVM)." }
if ($ProfData -and $Instrument) { throw 'Use either -ProfData or -Instrument, not both.' }

# Load the Visual Studio x64 environment (Windows SDK, ml64) into this session.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}

# NOTE: clang-cl (MSVC-compatible driver) does not accept the psABI level names x86-64-v2/v3/v4
# as -march values ("unknown target CPU"). For a generic AVX2 (x86-64-v3) build, pass
# -Arch x86-64-v3 and it is expanded here to the baseline plus the exact v3 feature flags.
# Every AVX2-capable commercial CPU (Haswell+, Zen 1+) implements this full set.
if ($Arch -eq 'x86-64-v3') {
    $f = @('-march=x86-64', '-mtune=x86-64',
           '-msse4.2', '-mpopcnt', '-mavx', '-mavx2', '-mbmi', '-mbmi2', '-mf16c', '-mfma',
           '-mlzcnt', '-mmovbe',
           '/clang:-O3', '/clang:-funroll-loops', '/GS-')
} else {
    $f = @("-march=$Arch", "-mtune=$Arch", '/clang:-O3', '/clang:-funroll-loops', '/GS-')
}
$link = @('/machine:x64')
if ($ProfData) {
    $p = (Resolve-Path $ProfData).Path -replace '\\', '/'
    $f += "/clang:-fprofile-use=$p", '-Wno-backend-plugin', '-Wno-profile-instr-unprofiled',
          '-Wno-profile-instr-out-of-date', '-gline-tables-only'
    $link += '/DEBUG:FULL', '/PDBALTPATH:%_PDB%'
} elseif ($Instrument) {
    New-Item -ItemType Directory -Force $ProfileDir | Out-Null
    $f += "/clang:-fprofile-generate=$($ProfileDir -replace '\\', '/')", '-DEDEN_PGO_INSTRUMENTED'
    $rt = Get-ChildItem "$LLVM\lib\clang\*\lib\windows\clang_rt.profile-x86_64.lib" | Select-Object -First 1
    if (-not $rt) { throw 'clang_rt.profile-x86_64.lib not found under the LLVM install.' }
    $link += "/LIBPATH:$($rt.DirectoryName -replace '\\', '/')", 'clang_rt.profile-x86_64.lib'
}
# Pseudonymity + reproducibility: remap embedded source paths (__FILE__ in log/assert
# macros) to a canonical prefix so shipped binaries do not carry the builder's machine
# layout. Verified against llvm: PGO profile keys are derived from the ORIGINAL spelling
# and are NOT affected by this mapping, so -fprofile-use matching is unharmed.
$srcFwd = $src -replace '\\', '/'
$buildFwd = (Resolve-Path $BuildDir -ErrorAction SilentlyContinue).Path
if (-not $buildFwd) { $buildFwd = "$src\$BuildDir" }
$buildFwd = $buildFwd -replace '\\', '/'
$f += "/clang:-ffile-prefix-map=$srcFwd=C:/eden-rl"
$f += "/clang:-ffile-prefix-map=$src=C:\eden-rl"
$f += "/clang:-ffile-prefix-map=$buildFwd=C:/eden-rl/build"
$flags = $f -join ' '

cmake -S $src -B $BuildDir -G Ninja `
    -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_C_COMPILER="$($clang -replace '\\','/')" -DCMAKE_CXX_COMPILER="$($clang -replace '\\','/')" `
    -DCMAKE_LINKER="$("$LLVM\bin\lld-link.exe" -replace '\\','/')" `
    -DCMAKE_RC_COMPILER="$("$LLVM\bin\llvm-rc.exe" -replace '\\','/')" `
    -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags" `
    -DCMAKE_EXE_LINKER_FLAGS="$($link -join ' ')" `
    -DENABLE_LTO=ON -DBUILD_TESTING=OFF -DYUZU_TESTS=OFF `
    -DENABLE_UPDATE_CHECKER=OFF -DUSE_DISCORD_PRESENCE=OFF `
    -DYUZU_USE_BUNDLED_QT=ON -DYUZU_USE_BUNDLED_FFMPEG=ON -DYUZU_USE_BUNDLED_OPENSSL=ON -DYUZU_USE_BUNDLED_SIRIT=ON `
    -DYUZU_CMD=ON -DCPMUTIL_FORCE_BUNDLED=ON @CMakeArgs
if ($LASTEXITCODE) { throw "cmake configure failed ($LASTEXITCODE)" }
ninja -j $Jobs -C $BuildDir
if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
"Built: $BuildDir\bin\eden.exe"
if ($Instrument) {
    "Play normally, then quit Eden. Merge the recorded profile with:"
    "  & `"$LLVM\bin\llvm-profdata.exe`" merge -o eden-rl.profdata `"$ProfileDir\*.profraw`""
}
