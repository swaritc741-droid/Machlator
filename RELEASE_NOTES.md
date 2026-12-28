## Machlator Mali 0.6.51.1

Our Mali fork of Machlator, now on upstream **Machlator 0.6.51** (it was 0.6.19). All fork changes are kept.
**Not affiliated with Capcom. You need your own macOS copy of any game; none is included.**
The first start of each game takes longer after the update, because shaders are translated again.

### New from upstream Machlator (0.6.43, 0.6.49, 0.6.51)
- **Resident Evil Village:** shader descriptions are made only when the game asks (less memory). Textures such as light maps, normal maps and sky pictures stay in small formats on Mali: about 110 MiB less.
- **Mali:** known mistakes of the phone's own Mali driver are worked around. A driver that cannot show a picture falls back to the phone's own driver by itself.
- **Slow shaders:** an extra thread builds the small shaders while a huge one is still being built, so the scene is not left empty.
- **Memory:** graphics memory is taken only where the game keeps something (Unreal Engine games). Files a game has read are released. Blank blocks are really blank and big ones take no memory until used.
- **Shaders for every game:** fixes for tiny floats (white flashes), packed vertex formats, tessellation, MetalFX spatial scaler too dark, black draws that only mark stencil.
- **Launcher:** Simplified Chinese interface, the chosen language applies on all phones, Steam Cloud for Remote Storage saves, GPU clock in the HUD, video encoding by the processor by default (a setting switches it).
- **Controls:** a quick tap on a menu is a whole click; mouse and stylus work better (stylus side button is right click).
- **Games:** HITMAN World of Assassination and Gear.Club Stradale supported, Sniper Elite 4 playable, Death Stranding faster, Palworld faster, Path of Exile 2 gamepad, touch and mouse fixes, NBA 2K crash fixes.
- Some of this is untested on Mali by upstream or by me.

### Kept from this fork
- Built-in skip of two Resident Evil Village mesh draws that hang Mali (turn it off with a line `env MACHLATOR_NO_DEFAULT_SKIP=1` in `machlator_dispatch_skip.txt` in the game folder), RE8 frame-time fix, thermal and frame-pacing hint that reports GPU time, console touch layout.
- Name "Machlator Mali" and the chip icon.

### Updates in the app
- From this version the app's update check can see new releases of this repository. Earlier fork builds (0.6.19-re8.1, 0.6.19-mali.1) cannot, so **install this APK by hand once**; it installs over them.

### Compatible GPUs (my assessment)
- **Tested:** Mali-G715 (Pixel 9a, Tensor G4), Resident Evil Village about 20-30 fps on low settings. **0.6.51 itself is not yet tested by me on a phone.**
- **Expected, untested:** Tensor G3, Mali-G720 / G725 / G925 (Dimensity 9300, 9400), Adreno 7xx and 8xx.
- **Not supported:** Mali older than G610 (for example G77), PowerVR (Pixel 10).
- 8 GB of RAM or more, Android 12 or newer, Vulkan 1.1.

### Known problems
- GPU device lost after some minutes in some scenes; missing or flickering meshes. The skip helps but is not a full fix.
- Heavy scenes 11-25 fps, first start slow, the phone gets hot.
- The APK is signed with a debug key; install updates only from this repository.

### Credits
Machlator by K1rAQu and contributors (MIT); upstream thanks to @maxjivi05, @deszo333, @Terobyte, @EasonZys26, @timyang2005. Mali fork by swaritc741-droid. Built with Claude (Anthropic).
