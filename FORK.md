<!--
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Eden-RL (RedLine)

An unofficial Windows fork of [Eden](https://git.eden-emu.dev/eden-emu/eden) v0.2.1.
All RedLine features are experimental.

The primary goal of this build is to improve graphical fidelity, reduce shadow flickering, and
improve 1% and 0.1% lows.

Eden-RL was optimized for The Legend of Zelda: Tears of the Kingdom, and its PGO profile was
recorded playing that game. The general features (the memory layouts, the large-texture fixes, text
patches for any module, the two CPU cores and RL-Monitor) can be used with any game.

In Graphics-RL, use Standard for the existing optional settings or RedLine Auto
to enable Reserve, Flow, Pace, Forge, and expedited Response. Driver Low latency/Boost
remain Custom opt-ins. Editing one option switches to Custom. Hover for requirements and
tradeoffs. Open View > RL-Monitor for graphs or local CSV recording. Game-frame
intervals are not measurements of input latency or displayed frames.

## What it changes

### Memory correctness (10 GB and 12 GB layouts)

- Switching between two non-4 GB layouts (e.g. 8 GB to 12 GB) never rebuilt the backing memory,
  because only "4 GB vs extended" was compared. The kernel then handed out physical pages for the
  larger layout while the backing allocation stayed at the old size, so device memory copies above
  it wrote past the end. The exact layout is now compared, so any change rebuilds it.
- The device memory manager's reverse (physical to device) table was sized to fixed 32/33 bits
  (4/8 GB). Physical pages above 8 GB indexed it out of bounds in the 10/12 GB layouts and
  corrupted neighbouring allocations. It is now sized from the real backing memory, and `Map`/`Unmap`
  bounds-check the index.
- `MainMemorySizeMax` and the 39-bit heap region go from 8 GB to 12 GB, so a title can really use
  the larger arrangement.

### Bigger application pool

- With *Memory Layout = 12GB DRAM* the application pool is 10643 MiB instead of 9809 MiB
  (+834 MiB). The system pools keep 1083 MiB, exactly what the 8 GB arrangement gives them.

### Text patches for any module

- Eden now also applies IPSwitch text patches found in the SD card's
  `atmosphere/contents/<title id>/exefs` folder, where mod managers write their merged output. That
  lets a mod patch a module other than the game's own executable, such as `subsdk3`.
- Mod managers may rewrite `.ips` and `.pchtxt` files themselves and keep only patches for the
  game's own executable, but copy other exefs files through unchanged. So mods can ship these
  patches as `<name>.pchtxt.txt`; plain `<name>.pchtxt` placed there by hand works too.
- The `.ips` files a mod manager writes into that folder (its own merge, including default
  patches) are still ignored, as before. Only `.pchtxt` / `.pchtxt.txt` files there are newly applied, and only
  when their `@nsobid` matches a module the game loads.
- Applied before patches from Eden's own mod folders. Unticking "SDMC" in the game's add-on list
  turns these text patches off (as it already did for SDMC romfs; the SDMC exefs file layering is
  unaffected by that toggle, as in upstream). The add-on list shows "IPSwitch" for SDMC when such
  a patch is present.

### Large shadow maps and render targets

- Image size arithmetic in the texture cache is 64-bit now (level sizes, layer strides, guest and
  host sizes). Past 8K shadow resolution a single cascade layer is gigabytes, and the old 32-bit
  arithmetic rolled over past 4 GB and produced corrupt sizes.
- The texture cache checks the GPU's maximum image size (Vulkan `maxImageDimension2D` and the
  framebuffer limits, or the OpenGL equivalents) and never upscales an image past it. Without this,
  a big shadow map (such as 8192 or 9728) at 2x or more could exceed 16384 on many AMD GPUs and
  32768 on NVIDIA at 4x. Such an image stays at native resolution. At 1x nothing changes.
- When the cache has to free VRAM it no longer throws away a GPU-drawn image that overlaps other
  images in an unsupported way without saving it first, as long as it holds the newest data for that
  memory. (An older overlap evicted later can still write its data back over it, as before.)
  GPU-drawn images used in the last 60 frames are kept, except when VRAM is critically low. This
  targets flickering or stale shadows from evicted cascades.
- Depth/colour reinterpreting copies (used on GPUs without `VK_EXT_shader_stencil_export`, such as
  NVIDIA) sized their temporary buffer for one layer and put every region at offset 0, so layered
  copies wrote past the end of the buffer. They are now sized for all layers with one offset each.
- Depth blits always use nearest filtering, as Vulkan requires.
- GPU-decoded texture uploads read only the image's own bytes instead of the whole (power-of-two)
  staging buffer, which read up to twice the image size past its mapping.
- *Configure > Debug > Log GPU Image Diagnostics* (off by default) logs, rate-limited, under
  `HW_GPU`: images refused upscaling, GPU-drawn images the cache evicts or spares, and texture,
  buffer and GPU reads that touch unmapped memory, with address ranges that match the
  `Unmapped Device ReadBlock` errors (which now also print their end address).

### Ultra low latency mode (experimental)

- *Graphics-RL > Ultra low latency*, off by default. Best set per game (right-click the game >
  Properties). It applies the next time the game starts and needs multicore CPU emulation.
- A finished frame is shown as soon as the game hands it over, instead of on the next tick of a
  free-running 60 Hz clock. The game still gets its buffer back on that tick, so its speed does not
  change.
- A game that renders ahead has to wait while one of its finished frames is still queued. That
  removes up to one more frame of lag, but a slow frame is easier to notice.
- VSync uses Mailbox where the driver has it, else Immediate, which can tear. OpenGL turns VSync
  off. Frame pacing is skipped. Frames can look less even than with the mode off.
- Controllers read through SDL are polled about every millisecond on their own high-priority
  thread, so a busy window no longer delays input. The rate a controller reports at, over Bluetooth
  or cable, is still set by the controller and Windows.
- A game or mod that turns its own VSync off keeps its normal clock instead of running at double
  speed. It can still show up to two frames per tick (120 FPS), as with the mode off.
- *View > RL-Monitor* shows how long a finished frame is held before it goes to the graphics
  driver, and how often the controller reports. It does not see delay inside the game, the driver
  or the display.

### Two cores, one file

- The launcher `Eden-RL.exe` contains two deflate-compressed cores: a Zen 4/5 core
  (`-march=znver4`, uses AVX-512) and a compatible x86-64-v3 core. Both use the same PGO profile.
- On first launch the small built-in launcher reads the actual CPU features through CPUID
  (including OS xsave state), inflates only the fastest core the machine can run into a cache
  folder next to the exe (a few seconds, once), and starts it. Later launches reuse the extracted
  core. The core runs with the install folder as its working directory, so companion DLLs placed
  next to `Eden-RL.exe` (such as a `vulkan-1.dll` mod proxy) keep working exactly like they would
  with a loose binary.
- The launcher forwards the command line and exit code, and understands portable (`user\`)
  installs as well as `%APPDATA%` ones.
- *Emulation > Configure > System > CPU Optimization* (Auto / AMD Zen 4/5 / Compatible)
  forces a path on the next launch — it exists so the difference between the two builds can be
  measured directly.

### PGO support

- `src/common/pgo.h`: in an instrumented build (`EDEN_PGO_INSTRUMENTED`) the LLVM profile counters
  are flushed when emulation stops and every 2 minutes, then reset, so a session that ends in a
  freeze or a force-kill still produces a usable profile. In every other build these are empty
  no-ops.

### UI tweaks

- The *Memory Layout* option reads 12GB DRAM instead of *12GB DRAM (Unsafe)*, since this fork
  makes that layout safe. The translated .ts files still carry the old source text, so other
  languages show the English label for this one entry.
- The window title shows just Eden (plus the game, version and GPU while running), without the
  build version, branch and compiler. The build version is still in the log and in *Help > About*.
- The fork's own theme, Redline (a red-accented dark theme, with the red palm icon), is the
  default on Windows. The upstream themes are all still there under *Configure > General > UI*.

## Using it

1. Install the [Microsoft Visual C++ 2015-2022 Redistributable (x64)](https://aka.ms/vs/17/release/vc_redist.x64.exe)
   if you don't already have it.
2. Unzip the release into a clean writable folder and run `Eden-RL.exe`. On first
   launch it unpacks the right core for your CPU next to itself (a few seconds, once) and starts
   it. It uses the normal Eden user folder, so your keys, firmware, saves and mods are picked up
   as they are.
3. Only change *System > Memory Layout* when a game or mod needs it. Restart the game after changing it.

Requires the x86-64-v3 instruction set or better. Leave CPU Optimization on Auto unless testing.

Mods that manage their own heap can now be given the extra room. If a mod caps itself at an 8 GB
budget, that cap still applies until the mod raises it.

## Building

Windows, clang-cl + ThinLTO + PGO, which is how the release binaries are made:

```powershell
# Visual Studio 2022 (C++ workload), LLVM 20, CMake, Ninja,
# glslangValidator (Vulkan SDK) on PATH or passed via -CMakeArgs
.\tools\fork\build-windows-clangcl.ps1 -ProfData path\to\eden-rl.profdata                    # zen4 core
.\tools\fork\build-windows-clangcl.ps1 -ProfData path\to\eden-rl.profdata -Arch x86-64-v3 -BuildDir build-clangcl-v3   # AVX2 core
.\tools\fork\build-launcher.ps1 -Zen4Bin build-clangcl\bin\eden.exe -V3Bin build-clangcl-v3\bin\eden.exe -LLVM C:\path\to\LLVM   # single-file eden.exe
```

- Without `-ProfData` you get a plain optimised build.
- `-Arch x86-64-v3` is expanded to baseline x86-64 plus the exact v3 feature flags, because
  clang-cl does not accept the psABI level names as `-march` values.
- The launcher is built with no architecture flags on purpose: it must run on every x64 CPU,
  because picking the right core is its job. It compresses both cores with zlib and embeds
  them as resources; the output `eden.exe` is the complete release payload.
- The build scripts remap embedded source paths (`__FILE__` in log/assert macros) to a
  canonical `C:/eden-rl` prefix, so release binaries do not carry the builder's machine
  layout. PGO matching is unaffected: LLVM derives profile keys from the original path
  spelling regardless of this mapping (verified against clang 20).

To record your own profile:

```powershell
.\tools\fork\build-windows-clangcl.ps1 -Instrument -ProfileDir C:\pgo -BuildDir build-pgo-gen
# play normally for a while, quit Eden, then:
llvm-profdata merge -o eden-rl.profdata C:\pgo\*.profraw
```

Other platforms build exactly like upstream Eden: see [docs/](docs/).

## Release binary and source

The v1 source archive is the exact source tree used for the release binaries. Use it and
the separate `eden-rl.profdata` asset together. The raw launcher build produces `eden.exe`;
the release package names it `Eden-RL.exe`.

The release binaries are configured with root-level `GIT-TAG`, `GIT-REFSPEC` and `GIT-RELEASE`
files containing `v1.0.0`, plus `GIT-COMMIT` containing the public source-snapshot commit. These
are generated release-build inputs, not tracked files. Without them the same source still builds,
but receives the normal development revision metadata.

The profile was recorded from a checkout in another folder. LLVM keys some functions by full
source path — always the original compile-time spelling, unaffected by any prefix remapping —
so the shipped profile's keys use the canonical `C:/eden-rl` prefix. If you build in your own
folder, rewrite the profile to your path first (`llvm-profdata merge -text`, replace the
prefix, merge back to binary) or those functions simply lose their profile data. Cloning to
`C:\eden-rl` exactly also works, of course.

## Licence and credit

Same as Eden: GPL-3.0-or-later (see [LICENSE.txt](LICENSE.txt) and [LICENSES/](LICENSES/)). All
credit for the emulator itself goes to the Eden, Sudachi and yuzu developers. This fork only adds
the changes listed above. Please report problems with this fork here, not to the Eden team.
