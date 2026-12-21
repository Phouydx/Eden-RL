# SPDX-License-Identifier: GPL-3.0-or-later
#
# Assembles the Eden RL release zip. The payload is ONE file: the single-file launcher
# built by tools\fork\build-launcher.ps1, which already embeds both cores (zen4 + v3)
# compressed inside it.
#
#   .\tools\fork\package-release.ps1 -Version 1.0.0 -ProfData path\to\eden-rl.profdata
#
# Layout inside the zip:
#   eden-rl-windows-v1.0.0/Eden-RL.exe          <- the whole emulator; users run this
#   eden-rl-windows-v1.0.0/LICENSE.txt
#   eden-rl-windows-v1.0.0/README.txt        <- quick start
# plus, next to the zip: eden-rl.profdata, source-patches/, SHA256SUMS.txt

[CmdletBinding()]
param(
    [Parameter(Mandatory=$true)][string]$Version,
    [Parameter(Mandatory=$true)][string]$ProfData,
    [string]$OutDir = "$PWD\release-out"
)
$ErrorActionPreference = 'Stop'
$src = (Get-Location).Path
if (-not (Test-Path "$src\src\yuzu")) { throw 'Run this from the repository root.' }

$launch = "$src\bin-launcher\eden.exe"
foreach ($f in @($launch, $ProfData, "$src\LICENSE.txt")) {
    if (-not (Test-Path $f)) { throw "missing: $f" }
}

$name = "eden-rl-windows-v$Version"
$stage = "$OutDir\$name"
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force $stage | Out-Null

Copy-Item $launch "$stage\Eden-RL.exe"
Copy-Item "$src\LICENSE.txt" "$stage\LICENSE.txt"

@'
Eden RL (RedLine) - quick start

The primary goal of this build is to improve graphical fidelity, reduce shadow flickering, and
improve 1% and 0.1% lows. The RedLine features are experimental: back up your saves and settings
before testing.

1. Install the Visual C++ 2015-2022 x64 redistributable if you do not have it:
   https://aka.ms/vs/17/release/vc_redist.x64.exe
2. Run Eden-RL.exe. That one file is the whole emulator: on first launch it unpacks
   the right core for your CPU into a small cache folder next to it (a few seconds,
   once) and starts it. Every launch after that is instant.
3. Emulation > Configure > System > Memory Layout: 12GB DRAM for the expanded memory.
   Start the game after changing it.

Requires a CPU with AVX2 (roughly any PC from 2013 onward). Zen 4/5 machines
automatically get the faster core. Settings > System > CPU Optimization can force
either core for benchmarking; it applies on the next launch.

Full documentation: see FORK.md in the source repository.
Report problems with this fork on its issue tracker, not to the Eden team.
'@ | Out-File -Encoding utf8 "$stage\README.txt"

# Payload-adjacent files (source compliance + reproducibility), outside the zip folder.
Copy-Item $ProfData "$OutDir\eden-rl.profdata"

# Zip it.
$zip = "$OutDir\$name.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Compress-Archive -Path $stage -DestinationPath $zip -CompressionLevel Optimal

# Checksums for everything a user downloads.
$sums = @()
foreach ($f in @($zip, "$OutDir\eden-rl.profdata")) {
    $h = (Get-FileHash $f -Algorithm SHA256).Hash.ToLower()
    $sums += "$h  $(Split-Path $f -Leaf)"
}
$sums | Out-File -Encoding ascii "$OutDir\SHA256SUMS.txt"

""
"Staged : $stage"
"Zip    : $zip ({0:N1} MB)" -f ((Get-Item $zip).Length / 1MB)
"Sums   : $OutDir\SHA256SUMS.txt"
"ProfData: $OutDir\eden-rl.profdata"
