## Machlator Mali 0.6.19-mali.1 (pre-release)

Machlator (macOS games for Apple silicon on Android) tuned for Mali GPUs, built on Machlator 0.6.19. It uses the original
Machlator screens; only the name and icon are new.
**Not affiliated with Capcom. You need your own macOS copy of any game; none is included.**

### What is in this version
- Upstream Machlator 0.6.19 (BC textures to ASTC on Mali, Mali shader fixes, new controls and menus).
- New name "Machlator Mali" and a new icon.
- Fork workarounds found with Resident Evil Village on a Pixel 9a: built-in skip of two mesh draws that hang Mali,
  RE8 frame-time fix, thermal and frame-pacing hint that reports GPU time, touch layout.
- Updates are checked against this repository, not the original app.

### Compatible GPUs (my assessment)
- **Tested:** Mali-G715 (Pixel 9a, Tensor G4). Resident Evil Village is playable at about 20-30 fps on low settings. Crashes can still happen.
- **Expected to work, untested:** Mali-G715 in Tensor G3, Mali-G720 / G725 / G925 (Dimensity 9300 and 9400), Adreno 7xx and 8xx.
- **Not supported:** Mali older than G610, PowerVR (Pixel 10), other GPUs.
- 8 GB of RAM or more, Android 12 or newer, Vulkan 1.1.

### Known problems
- The GPU can be lost after a few minutes in some scenes (device lost). The built-in skip helps but is not a full fix.
- Some meshes, rocks or ground can be missing or flicker; the skip can drop real meshes. Add the line
  `env MACHLATOR_NO_DEFAULT_SKIP=1` to `machlator_dispatch_skip.txt` in the game folder to turn it off.
- Heavy scenes run at 11-25 fps. First start compiles shaders and is slow. The phone gets hot.
- The APK is signed with a debug key: install over this version only with a later build from the same repository.

### Credits
Machlator by K1rAQu and contributors (MIT). Mali fork and workarounds by swaritc741-droid. Built with Claude (Anthropic).
