## Machlator Mali 0.6.72.4

Our Mali fork of Machlator, now on upstream **Machlator 0.6.72** (it was 0.6.51). All fork changes are kept. New name for the same app: **Machlator Mali** with the chip icon.

### Games (tested on a Pixel 9a, Mali-G715)
- **Resident Evil Village:** as before, about 20-30 fps in low settings.
- **Sniper Elite 4:** **playable with a custom driver** (PanVK, tested: faux123 universal v2.1.0-beta-18). With the phone's own driver it crashes at start.
- **Cyberpunk 2077:** **early stage.** It still crashes (the GPU is lost after a few minutes, the longest run was 16 minutes) and is only really playable with a custom driver. It uses the two experimental switches below.

### New in this fork
- The custom driver now loads on Android 17.
- **Fuller GPU fault reports:** the faulting address, the pass and shaders the GPU stopped in (with their files in the dump folder), and the argument tables of the suspect draw.
- **Switches (Debug > Runtime switches, off by default):**
  - `MACHLATOR_SG_EMU`: 32-lane SIMD-group shuffles and reductions in compute shaders, emulated through shared memory on 16-lane Mali GPUs. Can hang a shader.
  - `MACHLATOR_ADDR_FLOOR`: shader pointers below `0x4000000000` and out-of-range texture-table indices read as zero instead of crashing the GPU. The picture may glitch.
  - `MACHLATOR_KEEP_BLOCKS`: emptied GPU memory blocks stay allocated.

### From upstream Machlator (0.6.53 to 0.6.72)
Fixes for Intel-Mac games (experimental), one tile per game, a better translation of often-run code (switch it off with `MACHLATOR_X86_TIER`), and many small repairs in windows, files, saves and the network. Details in the [upstream notes](release-notes/0.6.72.md).

### Compatible GPUs (my assessment)
- **Tested:** Mali-G715 (Pixel 9a, Tensor G4) only.
- **Expected to work:** Tensor G3, Dimensity 8200 and newer, Dimensity 9000 series, Snapdragon 8 Gen 1 and newer.
- **Too slow:** Helio G-series (including G99), Unisoc, Dimensity 700-920. **Not supported:** PowerVR (Pixel 10).
- The full table, with and without a custom driver, is in the README. 8 GB of RAM or more, Android 12 or newer, Vulkan 1.1.

### Updates in the app
The app's project page link and update check both point to this repository, not the original Machlator.
The in-app update check sees releases of this repository from 0.6.51.1 on. Older fork builds (0.6.19-re8.1, 0.6.19-mali.1) must be updated by hand once; this APK installs over the fork's earlier one.

### Known problems
- Cyberpunk 2077 crashes; the cause is not fully known. Heavy scenes run at 11-25 fps, the first start is slow, the phone gets hot.
- The 0.6.72 merge has not been tested by me on a phone yet.
- The APK is signed with a debug key; install updates only from this repository.

### Credits
Machlator by K1rAQu and contributors (MIT). Mali fork by swaritc741-droid. Built with Claude (Anthropic).
