<!--
SPDX-License-Identifier: GPL-3.0-or-later
-->

<p align="center">
  <img alt="Eden-RL icon: a palm tree in front of a red sun" src="dist/eden-rl.png" width="200">
</p>

<h1 align="center">Eden-RL</h1>

<h4 align="center">
An unofficial Windows x64 fork of <a href="https://git.eden-emu.dev/eden-emu/eden">Eden</a> v0.2.1 with a
larger memory model, fixes for very large textures, per-game graphics options, a built-in frame-time
monitor, and two profile-guided CPU builds in one download.
</h4>

<p align="center">
  <img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/license-GPL--3.0--or--later-blue">
  <img alt="Platform: Windows x64" src="https://img.shields.io/badge/platform-Windows%20x64-lightgrey">
  <img alt="Based on Eden v0.2.1" src="https://img.shields.io/badge/based%20on-Eden%20v0.2.1-red">
</p>

<p align="center">
  <a href="https://github.com/Phouydx/Eden-RL/releases/latest">Download</a> |
  <a href="#requirements">Requirements</a> |
  <a href="#installation">Installation</a> |
  <a href="#whats-different-from-eden">What's different</a> |
  <a href="#redline">RedLine</a> |
  <a href="FORK.md">Full change notes</a> |
  <a href="#building">Building</a> |
  <a href="#license">License</a>
</p>

---

> Eden-RL is an unofficial fork. The Eden team doesn't make, endorse or support it, so please
> report problems with this fork [here](https://github.com/Phouydx/Eden-RL/issues) and not to them.
> The RedLine features are experimental, so back up your saves and settings before testing. Eden-RL
> uses Eden's normal user folder and reads and writes the same data.

The primary goal of this build is to improve graphical fidelity, reduce shadow flickering, and
improve 1% and 0.1% lows.

Eden-RL was optimized for The Legend of Zelda: Tears of the Kingdom, and its PGO profile was
recorded playing that game. The general features (the memory layouts, the large-texture fixes, text
patches for any module, the two CPU cores and RL-Monitor) can be used with any game.

Everything not listed below is upstream Eden v0.2.1. For general emulator documentation, unmodified
downloads and community links, see [upstream Eden](https://git.eden-emu.dev/eden-emu/eden).
Eden-RL doesn't include games, keys or firmware.

## Downloads

The latest build is on the [Releases page](https://github.com/Phouydx/Eden-RL/releases/latest).

| File | What it is |
| --- | --- |
| `eden-rl-windows-v1.0.0.zip` | The emulator. Unzip it and run `Eden-RL.exe`. |
| `eden-rl-v1.0.0-source.zip` | The exact source tree the release binaries were built from. |
| `eden-rl.profdata` | The PGO training profile used for the build, for reproducing it. |
| `SHA256SUMS.txt` | Checksums for all of the above. |

## Requirements

- Windows, 64-bit, on a CPU with x86-64-v3 (AVX2, BMI2, FMA) or better
- A Vulkan-capable GPU with an up-to-date driver
- The [Microsoft Visual C++ 2015-2022 Redistributable (x64)](https://aka.ms/vs/17/release/vc_redist.x64.exe)

## Installation

1. Unzip the release into a clean, writable folder.
2. Run `Eden-RL.exe`. On first launch it unpacks the right CPU core for your machine next to itself
   (a few seconds, once) and starts it. Later launches start straight away.
3. Your existing keys, firmware, saves and mods are picked up as they are.
4. Change *Emulation > Configure > System > Memory Layout* only when a game or mod needs it, and
   restart the game afterwards.

Leave *CPU Optimization* on Auto unless you are benchmarking.

### "Windows protected your PC"

Windows SmartScreen may show this the first time you run `Eden-RL.exe`. The build isn't code-signed,
so Windows lists the publisher as unknown and warns about any new file it hasn't seen often. To
check that your download matches the one published here, run this in PowerShell from the folder with
the zip:

```powershell
Get-FileHash .\eden-rl-windows-v1.0.0.zip -Algorithm SHA256
```

Compare the result with `SHA256SUMS.txt` on the
[release page](https://github.com/Phouydx/Eden-RL/releases/latest) (upper or lower case doesn't
matter). If they match, choose *More info > Run anyway*. If they don't, delete the file and download
it again. Only download Eden-RL from this repository.

## What's different from Eden

Everything here is a change to upstream Eden v0.2.1. [FORK.md](FORK.md) covers each one in detail.

### Memory

- 10 GB and 12 GB memory layouts work correctly. Switching between two non-4 GB layouts now rebuilds
  the backing memory. Before, it kept the old allocation and wrote past the end of it.
- The device memory table is fixed for large layouts. The physical-to-device table was sized for
  8 GB, so pages above that indexed it out of bounds. It is now sized from the real backing memory,
  and `Map` and `Unmap` bounds-check the index.
- `MainMemorySizeMax` and the 39-bit heap region go from 8 GB to 12 GB.
- With *Memory Layout = 12GB DRAM* the application pool is 10643 MiB instead of 9809 MiB (+834 MiB).
  The system pools are unchanged.

### Large textures and render targets

- Image size arithmetic in the texture cache is 64-bit. The old 32-bit maths rolled over past 4 GB
  and produced corrupt sizes at very high shadow resolutions.
- The cache never upscales an image past the GPU's maximum image size. Such an image stays at
  native resolution.
- The cache no longer discards the newest GPU-drawn data without saving it, and it keeps recently
  drawn GPU images unless VRAM is critically low. This targets flickering and stale shadows.
- Layered depth/colour copies are fixed on GPUs without `VK_EXT_shader_stencil_export`, such as
  NVIDIA. They sized one layer's buffer for every layer and wrote past its end.
- Depth blits always use nearest filtering, as Vulkan requires.
- GPU-decoded texture uploads read only the image's own bytes, not the whole padded staging buffer.
- *Configure > Debug > Log GPU Image Diagnostics* is off by default. When on, it logs refused
  upscales, cache evictions and reads of unmapped memory.

### Mods

IPSwitch text patches can now target any module, not just the game's own executable. They are read
from the SD card's `atmosphere/contents/<title id>/exefs` folder, where mod managers write their
merged output. Only `.pchtxt` and `.pchtxt.txt` files whose `@nsobid` matches a loaded module are
applied. Untick "SDMC" in the game's add-on list to turn them off.

### Performance and CPU support

- `Eden-RL.exe` carries a Zen 4/5 core (`-march=znver4`, AVX-512) and a compatible x86-64-v3 core.
  A small launcher reads your CPU features, unpacks only the fastest core you can run, and starts it.
- *System > CPU Optimization* (Auto, AMD Zen 4/5, Compatible) overrides the choice.
- Both cores are built with clang-cl, ThinLTO and PGO. The profile ships with the release so the
  build can be reproduced.
- The launcher forwards the command line and exit code and supports portable (`user\`) and
  `%APPDATA%` installs. It runs the core from the install folder, so companion DLLs next to
  `Eden-RL.exe` keep working.

### Interface

- RedLine adds Graphics-RL and RL-Monitor (see below).
- The Redline theme, a red-accented dark theme, is the default on Windows. The upstream themes are
  still under *Configure > General > UI*.
- The *Memory Layout* option reads "12GB DRAM" instead of "12GB DRAM (Unsafe)".
- The window title shows just "Eden" plus the game, version and GPU while running. The full build
  version is in the log and under *Help > About*.

## RedLine

RedLine is this fork's graphics and monitoring suite. Its features are experimental and may change
or misbehave, so treat them as a test build.

- Graphics-RL: pick RedLine Auto to switch on all five controls at once, or Standard for upstream
  behaviour. Editing any one option switches to Custom. Hover an option to see its requirements and
  trade-offs.
- RL-Monitor: open *View > RL-Monitor* to graph FPS, frame times and VRAM, or to record local CSV files.

Game-frame intervals are not measurements of input latency or displayed frames.

## Building

Eden-RL is built on Windows with clang-cl, ThinLTO and PGO:

```powershell
# Visual Studio 2022 (C++ workload), LLVM 20, CMake, Ninja, glslangValidator on PATH
.\tools\fork\build-windows-clangcl.ps1 -ProfData path\to\eden-rl.profdata
```

[FORK.md](FORK.md#building) covers the Compatible core, the launcher, recording your own profile,
and why the profile has to be rewritten if you build outside `C:\eden-rl`. Other platforms build
the same way as upstream Eden: see [docs/](docs/).

## Issues and contributing

Report bugs on the [issue tracker](https://github.com/Phouydx/Eden-RL/issues). Include your Eden-RL
version (*Help > About*), your CPU and GPU, your driver version, and the log from
`%APPDATA%\eden\log`. Code contributions: see [CONTRIBUTING.md](CONTRIBUTING.md).

## License

GPL-3.0-or-later, the same as upstream. See [LICENSE.txt](LICENSE.txt) and [LICENSES/](LICENSES/).
All credit for the emulator itself goes to the Eden, Sudachi and yuzu developers. This fork only
adds the changes listed above.
