<p align="center">
  <img src="android-app/src/main/res/mipmap-xxxhdpi/ic_launcher.png" width="128" alt="Project Village icon">
</p>

<h1 align="center">Machlator</h1>

<p align="center">
  Runs <b>native macOS games built for Apple silicon (arm64)</b> on Android phones with Snapdragon chips,<br>
  with no CPU emulation, no Wine and no virtual machine.
</p>

---

Mac games for Apple silicon and Android phones both run arm64 code, so Machlator loads the game's own Mach-O binaries
and runs them directly on the phone's CPU. Around them it provides only the part of macOS a game actually uses: the
Darwin system layer, the Objective-C runtime, the frameworks games call (Foundation, AppKit, GameController, IOKit,
CoreAudio and others) and **Metal on top of Vulkan**, with its own AIR → SPIR-V shader translator and a persistent
pipeline cache.

It is not a macOS emulator and not a virtual machine. There is no x86 emulation either: only games with an arm64 or
universal Mac build can run. **Intel-only Mac games will not start.** Anything a game asks for that is not implemented
is written to the log by name.

> **You need your own copy of each game, in its macOS version.** Machlator contains no game files and never will.
> Do not open issues asking for them, and do not attach them anywhere.

## Status

Early development. Developed and tested mostly on one phone: **OPPO K13 Turbo Pro** (Snapdragon 8s Gen 4, Adreno 825,
Android 16, 12 GB RAM, not rooted). Expect crashes, graphical errors, long first starts while shaders compile, heat,
and changes between versions.

## Games

| Game | Engine | Status |
| --- | --- | --- |
| Cyberpunk 2077 (+ Phantom Liberty) | REDengine 4 | **Supported** |
| Lies of P | Unreal Engine 4 | **Supported** |
| Control | Northlight | **Supported** |
| Sid Meier's Civilization VI | Firaxis (Aspyr port) | **Supported** |
| Oceanhorn 3 | Unreal Engine 5 | **Supported** |
| Hollow Knight: Silksong | Unity | **Supported** |
| The Long Dark | Unity | **Supported** |
| Disco Elysium | Unity | **Supported** |
| Death Must Die | Unity | **Supported** |
| Path of Exile | Grinding Gear Games' own (Vulkan) | **Supported, CPU + GPU native** |
| Path of Exile 2 | Grinding Gear Games' own (Metal) | **Supported** |
| Fallout: New Vegas (fan-made native Mac port) | Gamebryo | **Supported** |
| Resident Evil Village | RE Engine | **Supported** |
| Death Stranding Director's Cut (Mac App Store) | Decima | **Supported** |
| No Man's Sky | Hello Games' own | **Supported** |
| Valheim | Unity 6 | **Supported** |
| RoboCop: Rogue City | Unreal Engine 5 | **Supported** |
| Cronos: The New Dawn | Unreal Engine 5 | **Supported**: 30-40 FPS at 720p, measured by a contributor on an AYN Odin 3 (Adreno 830, 16 GB) with Turnip; not tried on other devices |
| Dead Island 2 | Unreal Engine 4 | **Supported** |
| Baldur's Gate 3 (Steam, Mac build 4.1.1) | Divinity Engine 4 | **Supported** |
| Frostpunk 2 | Unreal Engine 5 | **Supported** |
| NBA 2K26 Arcade Edition | Visual Concepts' own | **Supported** |
| Stray | Unreal Engine 4 | Experimental |
| Palworld | Unreal Engine 5 | Experimental |
| Most other Unity games | Unity | Start without problems; performance not verified |

"Supported" means the game is playable on the test phone; some features, such as online multiplayer, may not work.
"Experimental" means it starts but has known problems.

**CPU + GPU native:** the CPU code of every game here runs natively. Most Mac games draw with Metal, which Machlator
translates to Vulkan. Path of Exile draws with Vulkan itself (on a Mac through MoltenVK), so its calls and shaders go
straight to the phone's own Vulkan driver, and nothing is translated through Metal. The same path is used for any other
Mac game that carries MoltenVK; no other one has been tried yet.

**Unity games:** most of them already start without problems, but their performance has not been verified. Some may still
stop on something that is not implemented yet. If you try one, please report how it went and attach the log, even if the
game works.

Other arm64 Mac games may or may not start: there is no general compatibility yet. Reports with logs are welcome.

## Features

- **Game library.** Add a game from its folder, or install it from your own Mac disk image (`.dmg`, HFS+ or APFS); the
  launcher reads the bundle, icon, engine and store by itself.
- **Stores (experimental).** Sign in to **Steam**, **Epic Games** or **GOG** and download the Mac builds of games your
  account owns. The list shows the games whose files hold an arm64 build; a switch in the Steam settings shows every Mac
  game, with the reason beside those that will not run (Intel only, Wine).
- **Games on a USB SSD or a memory card (experimental).** Download store games to an external drive, or add a game that
  is already on it. FAT, exFAT and NTFS drives are recognised, as far as the phone itself can mount them. If the drive
  is unplugged during a download, plug it back in and continue.
- **Steam for games.** Games that talk to Steam use Valve's own Steam client for Android arm64, downloaded on your
  phone from Valve's servers (never shipped in the APK).
- **Saves.** Export and import a game's saves as a `.zip`, and browse them in the system **Files** app (the
  "Machlator" location; read-only while a game is running).
- **Upscaling and frame generation.** The game's own MetalFX upscaler runs as **AMD FSR 3.1** (the default),
  **Snapdragon GSR 2** or **AMD FSR 4 Lite** (on the GPU, or partly on the NPU of recent Snapdragon chips once you have
  downloaded Qualcomm's files on the Components page); output upscaling (FSR 1 or Snapdragon GSR 1) for games without it, and a render-resolution
  setting; **LSFG** frame generation using the shaders from *your own* `Lossless.dll` (Lossless Scaling). FSR 4 is
  experimental (Debug tab).
- **Per-game settings.** Graphics, upscaler, FPS limit, CPU cores, memory budget and controls are kept per game.
- **Controls.** An on-screen layout editor (gamepad, keyboard and mouse, or mixed, per game), gyro aiming, and USB /
  Bluetooth controllers, keyboards and mice (Ctrl + Alt + M opens the in-game settings). In a game that does not read
  controllers, a controller can work as a mouse and keys.
- **Direct Vulkan.** Mac games that draw with Vulkan through MoltenVK use the phone's Vulkan driver directly, with a
  pipeline cache kept between starts.
- **Custom Vulkan drivers.** Install Mesa **Turnip** or Qualcomm driver packages (adrenotools `.zip`) from the launcher.
- **In-game overlay.** HUD (FPS, temperatures, CPU / GPU / RAM load) and live settings.
- **Start from a frontend.** Beacon and other Android frontends can start a game of the library by its id (usually the
  "Bundle id" in the game's **Details**):
  `am start -n com.K1rAQu.Machlator/com.K1rAQu.Machlator.LaunchGameActivity -e game_id <id>`
  (the part before the `/` is the package name of the APK you installed, see **Install and update** below)
- English, Ukrainian, Russian, Spanish and Brazilian Portuguese interface.

## Requirements

**Phone**

- Android 12 or newer (API 31+), 64-bit ARM (arm64-v8a). No root needed.
- A Snapdragon SoC with an **Adreno 7xx or 8xx** GPU and Vulkan 1.3. Adreno 825 (Snapdragon 8s Gen 4) and
  Adreno 840 (Snapdragon 8 Elite Gen 5) are the ones we test on. **Mali** has basic, experimental support: in players'
  logs from a Mali-G720, Resident Evil Village ran at 13-30 FPS, with errors in the picture. **Xclipse** works with a
  RADV driver: a player ran Cyberpunk 2077 on a Galaxy S24 FE. PowerVR has not been tried.
- RAM: 12 and 16 GB are the tested sizes. 8 GB phones may run lighter games; big games can be closed by the system for
  lack of memory. What to turn on for that: [Phones with 8 or 12 GB of RAM](#phones-with-8-or-12-gb-of-ram).
- Free storage for the games, plus room for the shader cache (several GB for large games). The games can be on a USB
  drive or a memory card; the shader cache stays in the phone's own storage.

**GPU driver**

- Qualcomm's own driver works. Mesa Turnip builds can be installed per game from the launcher and are sometimes faster
  or fix rendering problems, sometimes the opposite. If a game misbehaves, try the other driver and say which one you
  used when you report it.

**Games** (yours)

- The **macOS** version of the game, with an arm64 (Apple silicon) or universal binary.
- Either a Mac disk image (`.dmg`), the installed game folder (the folder with the `.app`) copied to the phone, or a
  download from a store where your account owns the game.

## Install and update

1. Download `Machlator-<version>.apk` from the [Releases](../../releases) page and install it. Android will ask to allow
   installs from your browser or file manager.
2. Open Machlator and grant **All files access** when asked: the runtime needs it to read game files and write logs.
3. Add a game: tap **+** in the library and choose a game folder or a `.dmg`, or sign in to a store and download one.
4. Tap the game, then **Start**. Shaders are compiled on the first starts and kept for later ones. What is built before
   the game starts, and what while it runs, is a setting of each game (the **Game** tab).

**Three APKs, one app.** Releases after 0.3.58 also carry the same build under two other package names:

| File | Package name | Name on the phone |
|---|---|---|
| `Machlator-<version>.apk` | `com.K1rAQu.Machlator` | Machlator |
| `Machlator-<version>-ludashi.apk` | `com.ludashi.benchmark` | Machlator LD |
| `Machlator-<version>-pubg.apk` | `com.tencent.ig` | Machlator PG |

Some phones lift their performance limits for apps they know by name, and these two borrow the names of the Ludashi
benchmark and PUBG Mobile for that. Whether it changes anything depends on the phone's firmware: if the normal APK runs
well, take that one. Only the package name is borrowed; the APKs are signed with Machlator's key and contain nothing of
those apps. Each installs as a separate app with its own library, settings and saves, and none can be installed while
the real app of that name is on the phone.

**Updating:** since 0.3.18 the launcher can do it: **Settings → Version and updates** checks this repository's latest
release, downloads the APK of the same package name, verifies it and hands it to Android to install. Or install the new APK over the old one by
hand. Your games, saves and settings stay. Every release is signed with
the same key; if Android refuses to update (a build from somewhere else), back up your saves before uninstalling.

## Phones with 8 or 12 GB of RAM

A game that closes by itself while it loads, or after a while, has usually run out of memory. Tap the game in the library;
every setting below is on that game's screen and applies at its next start.

| Setting | Where | 12 GB | 8 GB |
|---|---|---|---|
| Vulkan driver: Turnip (its memory allocator and the sparse memory below work only there) | Graphics → Vulkan driver | yes | yes |
| Texture quality (the biggest saving) | Graphics → Game profile, or Game graphics | 512; Full in light games | 256 |
| Memory only where it is used (games with a profile: RoboCop: Rogue City, Assassin's Creed Shadows) | Graphics → Game profile | on | on |
| Memory for the game | System → Memory for the game | 8 GB if it still closes | 6 GB; 4 GB if it still closes |
| Render resolution | Game → Picture | 720p | 720p or lower |
| `MACHLATOR_SPARSE_HEAPS`: the game's memory heaps take only what is used. Experimental, Turnip only, for games without a profile that reserve far more than they fill (mostly Unreal Engine) | Debug → turn on Apply debug settings, then Logs and diagnostics → Runtime switches → Memory | if it still closes | on |

No Man's Sky, RoboCop: Rogue City and Assassin's Creed Shadows have a memory profile: on a phone with 12 GB or less it is
on by itself (textures of 512, 256 and 256), for Assassin's Creed Shadows on one with 16 GB as well (without "Memory only where it is used" there). Set the textures and shadows in the game's own menu to low as well, and
close other apps before the start. 8 GB has not been tested on a real phone: the big games may still be closed there.

Texture limits only apply when configured with `MACHLATOR_TEXTURE_MAX`; they affect eligible block-compressed textures,
not total RAM. GPU workarounds can trade stability for missing geometry and remain unverified on device.

On Mali-G715, `MACHLATOR_TEXTURE_MAX` is clamped to 64 texels a side, including when the launcher requests 256.
The recommended GPU working set is capped at 1024 MiB. An explicit texture-limit environment value of zero disables
the texture limit. This memory profile is unverified on device and can visibly soften textures.

Of the runtime switches, tick only that one to save memory, and untick it if the picture has glitches or the game hangs.
Leave `MACHLATOR_DRIVER_HEAP` ticked: it is our memory allocator for Turnip, on by default.
`MACHLATOR_SPARSE_KEEP` and `MACHLATOR_HEAP_GUARD` take more memory.

## Logs and bug reports

Each start writes a log named `machlator_<date>.log` into the `logs` folder next to the game. The game's screen in the
launcher (the **Logs** tab) shows the latest log and can share it.

The launcher keeps a log of its own, `store_<date>.log`: the stores, downloads and installations, the drives it found.
**Settings → Logs** shares it, saves it as a file or copies its end. Attach that one for a problem with a download, a
store or a USB drive.

To report a bug, open an [issue](../../issues/new/choose) and attach:

- the game, its version and where it came from (store, `.dmg`, folder);
- what you did and what happened;
- **the log file** of that start. It already names the Machlator version, the phone, its processor, GPU and driver.

Never attach game files.

## Linux: Steam compatibility tool

The same runtime also builds for arm64 Linux (glibc), where Steam starts it as a compatibility tool: choose
**Machlator (macOS arm64)** under a game's **Properties → Compatibility**, and Steam downloads the game's macOS depot
and runs it through Machlator from the Play button, like a native game. Each release made by the Release workflow carries
it as `machlator-linux-arm64.tar.gz`; extract it into Steam's `compatibilitytools.d` and restart Steam.

- Needs an arm64 Linux with glibc 2.38 or newer, an **Adreno 7xx or 8xx** with Mesa Turnip, X11 or Xwayland
  (`libxcb`), and `libpulse` (PulseAudio or PipeWire's pulse server). Used when present: SDL2 for controllers,
  `libxcb-xinput` for touch (a finger is the mouse, as in the APK). Movies play through the decode-only FFmpeg 8
  build the package carries in `lib/` (LGPL-2.1; see `THIRD_PARTY_NOTICES.md`).
- The game's Steam API reaches the running Steam client through its native arm64 library (`linuxarm64/steamclient.so`).
- Saves: Steam's Linux client cannot sync a Mac game's Auto-Cloud files when it runs through a tool, so the runtime
  keeps the game's Mac home (saves, preferences) in the game's Steam Cloud itself, as one file downloaded before the
  game starts and uploaded when it ends: every device that runs the game this way has the same saves. A damaged cloud
  copy is never taken. If another device uploaded since this one last synced, the cloud's copy is taken, and this
  device's home, if it changed too, is kept as `cloud-conflict-<time>.mlrcloud` in `compatdata/<appid>/machlator`, where
  `cloud-backup.mlrcloud` also holds the home as it was before the last copy taken from the cloud. Games that keep their
  saves in the install folder on a Mac are not covered.
- Saves from the Windows build: on a game first played through Proton on this device, the saves Steam set aside go into
  the Mac home at the first start, where Steam's Mac client would put them. For a home the game has already used, add
  `MACHLATOR_CLOUD_SAVES=import %command%` to its launch options: the home is kept first as
  `windows-import-backup-<time>.mlrcloud` in `compatdata/<appid>/machlator`, and deleting `cloud.windows-import` there
  imports again.
- `MACHLATOR_CLOUD_SAVES=sync %command%` syncs the game's saves two-way with its Steam Cloud, the same saves the Windows
  build uses on a PC. Only the files the game's Steam Cloud rules place on a Mac are synced, at start and exit with
  Steam online; the rest stay on this device, and the whole-home copy above is not used while the mode is on. A save the
  game deletes while it runs is deleted in the cloud, and one deleted in the cloud is deleted here, as with Steam's own
  sync; a save deleted while the game is not running comes back at the next start. A file changed on both sides, or that
  differs when the mode is first turned on, takes the cloud's copy at the game's start (`MACHLATOR_SYNC_RESOLVE=local`
  keeps this device's). The other copy is kept in `windows-cloud-conflicts` in `compatdata/<appid>/machlator`, and
  deleted files in `windows-cloud-deleted` there (from the last 5 syncs that deleted any). After Steam's Exit Game the
  saves go up at the next start, unless the system provides a helper (below). The mode stays on, also without the launch
  option, until `cloud.autocloud` is deleted from the game's `machlator` folder. Whether the Mac and Windows builds read
  each other's saves depends on the game: try it first with a save you can lose. Some games (Lies of P) keep their
  Mac and Windows saves apart in Steam Cloud, so progress from a PC does not carry over.
- `MACHLATOR_CLOUD_HELPER=<program>`, set by the system rather than in launch options, lets a two-way sync finish after
  Exit Game: the game hands it a command line to start outside its processes (for example with
  `systemd-run --user --collect --expand-environment=no -- "$@"`), which waits for the game to end, then syncs and logs
  to `logs/cloud-helper.txt` in the game's `machlator` folder. Its contract is in the comment above `start_helper` in
  `linux/host/host_autocloud.cpp`.
- `MACHLATOR_GAME_MEMORY_MB=<MiB> %command%` in a game's launch options is the APK's "Memory for the game": what the
  game is told it has (Cyberpunk 2077's profile sizes its texture and ray tracing budgets from it).
- Cyberpunk 2077 from Steam (2.51) reaches its menus and character creation on an Adreno 830 with 8 GB; entering the
  world needs more memory than such a device has beside Steam (about 3 GB of GPU memory and 3.5 GB for the process).
- Tested with DREDGE on an Adreno 830 under gamescope: picture, sound, keyboard, controller, touch, its movies, and its
  saves through Steam Cloud (the Windows save loads in the Mac build). The log of the last start is in the game's
  `compatdata/<appid>/machlator/logs`.

## Building

The APK is built with `python tools/build_apk.py` (or `build.bat` / `build.sh`). It needs Python 3.9+; the JDK, the
Kotlin compiler and the Android SDK / NDK are found on the machine or downloaded into `.deps/`. Every build increases
`versionCode` / `versionName`. The result is `work/Machlator.apk`; `--ludashi` and `--pubg` also build the two variants
under other package names.

OpenGL for Android (Mesa's Zink) is built in its own repository,
[Machlator-Zink](https://github.com/K1rAQu/Machlator-Zink). `tools/zink_libs.py` names the release the APK takes, with
its SHA-256; `python tools/zink_libs.py --update` moves to the newest one.

The Linux tool is built in Docker with `linux/build.sh --package` (the image in `linux/docker` cross-compiles and
carries libc++ in the NDK's namespace, which the runtime binds to). The result is `linux/out/machlator-linux-arm64.tar.gz`.
The workflow `.github/workflows/linux-steam-tool.yml` builds it for every pull request and push to main and keeps it
as the workflow artifact `machlator-linux-arm64`. Before the build it runs `linux/tests/cloud_test.sh`, the Steam Cloud sync between two devices, the Windows saves' import and the two-way sync, against a stand-in Steam client.

**Releases** come from one workflow, `.github/workflows/release.yml` (Actions → Release → Run workflow):
1. Build and test locally as usual, then commit the version `build_apk.py` wrote into `AndroidManifest.xml` and
   `build.gradle.kts`, and push.
2. Run the workflow on that commit. It builds the three APKs of that version with `--keep-version`, signed with the key
   in the repository secret `MACHLATOR_KEYSTORE` (base64 of `work/debug.keystore`). It stops if that key is not the
   one of the latest release. It builds the Linux tool from the same commit.
3. It makes release `v<version>` with all four files: a draft by default, or published with "Publish at once". Write what
   is new into `release-notes/<version>.md` before: its first line (`# ...`) becomes the release's title, the rest goes
   above the standard part about the three APKs, Linux and the licence. Without the file there is only the standard part.

## Credits

Machlator grew out of [CyPort-Android](https://github.com/K1rAQu/CyPort-Android), which runs Cyberpunk 2077 the same
way and was guided by [Thijs2004/CyPort](https://github.com/Thijs2004/CyPort) (MIT). Most of the code is written by an
AI coding assistant (Claude by Anthropic) under the author's direction; every build is tested on a real phone.

## Licence

Machlator's own code is released under the [MIT licence](LICENSE). The APK also contains third-party code under other
licences, among them the LSFG frame-generation engine (**GPL-3.0**), built as a separate library that is loaded only
when LSFG is on.

Because that library is inside it, **the APK as a whole is distributed under the terms of the GPL-3.0**. Its source is
this repository at the tag of the release, built with `tools/build_apk.py`; the libraries the build downloads are
named, with their versions and origins, in the notices. Machlator's own code stays available under the MIT licence on
its own.

[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists every component with its licence; the APK carries the same
texts.

## Disclaimer

Machlator is an unofficial fan project. It is not affiliated with, endorsed by, or supported by Apple, Valve, Epic
Games, GOG, Qualcomm, AMD, Google, Ludashi, Tencent, KRAFTON, or the developers and publishers of any game. Game titles, *Steam*, *Epic Games*,
*GOG*, *Metal*, *macOS* and *Apple silicon* are trademarks of their respective owners.

- Machlator contains **no game code or assets**. It is meant for people who own their games and want to play them on
  their own device.
- **Copy protection and ownership checks are not bypassed.** A game checks its licence itself, as it does on a Mac.
- The store sign-ins are experimental. These stores' terms do not provide for third-party clients, so using them is at
  your own risk. Passwords are typed only into the stores' own sign-in; the launcher keeps only the token the store
  issues, until you sign out.
- Use at your own risk: games can make the phone very hot, and custom GPU drivers can be unstable.
