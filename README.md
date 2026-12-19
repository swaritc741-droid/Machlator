<p align="center">
  <img src="android-app/src/main/res/mipmap-xxxhdpi/ic_launcher.png" width="128" alt="Machlator icon">
</p>

<h1 align="center">Machlator for Mali (Pixel 9a fork)</h1>

<p align="center">
  An experimental fork of <a href="https://github.com/K1rAQu/Machlator">K1rAQu/Machlator</a>, tuned for the<br>
  <b>Google Pixel 9a</b>: Tensor G4 CPU and <b>ARM Mali-G715</b> GPU on the stock Android Vulkan driver.
</p>

---

Machlator runs native macOS games built for Apple silicon (arm64) on Android, with no CPU emulation: it loads the
game's own Mach-O binaries and provides Metal on top of Vulkan with its own AIR to SPIR-V shader translator. This fork
keeps that design and works on the problems that show up on a Mali GPU, which the original project does not target
(it is developed on Snapdragon / Adreno phones).

> **You need your own copy of each game, in its macOS version.** This project contains no game files.

## Status

Experimental, and tested on one phone: **Pixel 9a** (Tensor G4, Mali-G715 MP7, 8 GB RAM, stock Vulkan 1.4 driver).
Test game so far: **Control**. It runs, but crashes after a minute or two with a GPU fault that is not fixed yet.
Expect crashes, low frame rates and long first starts while shaders compile.

## Where the work is

The changes live on the branch **[`g4-shadow-test`](../../tree/g4-shadow-test)**, not on `main` (`main` follows
upstream). The CI workflow `G4 build` builds an APK ("Machlator LD") from it.

## What this fork changes

- **Pointer guard for Mali:** wild or nil GPU addresses from game data are redirected to a zero buffer instead of
  faulting. The valid range was tightened so a `0xffffffff00` sentinel plus an offset no longer reaches unmapped memory,
  and texture-buffer reads are checked the same way.
- **Smaller textures on Mali:** the GPU has no BC texture support, so BC1 is converted to ETC2 and BC4/BC5 to EAC
  instead of larger formats. Control's texture memory dropped by about 30 percent.
- **Variable rate shading:** 2x2 fragment shading on large 3D passes when the driver supports it.
- **Better crash reports:** when the GPU is lost, the log lists the suspect pass, scans the game's buffers for stale
  pointers and shows what each texture slot holds.

## Known problems

- Control crashes in the same 960x540 render pass with a texture-unit read of unmapped memory. The cause is not found.
- Frame rate is low (about 20 fps in the game) and memory use stays high.
- Only Control has been tested here.

## Credit and license

Machlator is the work of **K1rAQu** and the CyPort-Android contributors. This fork builds on it under the MIT License
(see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)). For the full documentation, supported
games and features, see the [upstream project](https://github.com/K1rAQu/Machlator).
