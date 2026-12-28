<p align="center">
  <img src="android-app/src/main/res/mipmap-xxxhdpi/ic_launcher.png" width="128" alt="Machlator Mali icon">
</p>

<h1 align="center">Machlator Mali</h1>

<p align="center">
  Run <b>macOS games built for Apple silicon</b> (tested with <b>Resident Evil Village</b>) on Android phones with <b>Mali GPUs</b>,<br>
  directly on the phone: no emulator, no Wine, no virtual machine.
</p>

> **Not affiliated with, endorsed by or connected to Capcom.** Resident Evil is a trademark of Capcom. This is an
> unofficial fan project. **You need your own copy of the game's macOS (Apple silicon) version.** Nothing of the game is
> included in this repository or in the app, and it will never be: do not ask for game files here.

## What this is

Machlator Mali is a fork of [Machlator](https://github.com/K1rAQu/Machlator) by K1rAQu and contributors, a runtime that
runs native macOS games built for Apple silicon on Android. It is tuned for Mali GPUs.

## How it works

Mac games for Apple silicon and Android phones both run arm64 code, so the game's own Mach-O binaries run directly on the
phone's CPU. Around them the runtime provides the part of macOS the game actually uses: the Darwin system layer, the
Objective-C runtime, the frameworks (Foundation, AppKit, GameController, IOKit, CoreAudio and others), and **Metal on top
of Vulkan**, with its own AIR to SPIR-V shader translator and a persistent pipeline cache.

Only games with an arm64 or universal Mac build can run. It is not a macOS emulator.

## What this fork changes

- Workarounds found on a Pixel 9a (Mali-G715) while making the game playable: crash skips for two indirect mesh draws
  that hang Mali, game-specific fixes, a thermal and frame-pacing hint (ADPF) that also reports the GPU's time, and a
  touch layout.
- Everything else is upstream Machlator 0.6.51, including its BC texture handling for Mali (BC to ASTC) and Mali
  shader fixes.

## Supported GPUs

Only one phone has been tested by this fork's author. Everything else is an expectation, not a promise.

| GPU | Status |
|---|---|
| Mali-G715 (Google Pixel 9a, Tensor G4; also Tensor G3) | **Tested**, playable at roughly 20-30 fps in low settings, crashes still possible |
| Mali-G720 / G725 / G925 and Immortalis of the same generation (for example Dimensity 9300, 9400) | Expected to work, untested |
| Adreno 7xx / 8xx (Snapdragon 8 Gen 1 and newer) | The upstream project targets these; Resident Evil Village on them is untested here |
| Mali older than G610, PowerVR (for example Pixel 10), other GPUs | **Not supported**: the game may crash or not start |

Also needed: Android 12 or newer with Vulkan 1.1, a 64-bit arm phone, and **8 GB of RAM or more** (12 GB is better). The
game uses most of it.

## Using it

1. Install the APK from the [Releases](../../releases) page.
2. Open the app, add your own Mac game files (for Resident Evil Village, the `.app` folder) from the library screen.
3. Start the game. The first start compiles shaders and takes a while.

Logs are written to `Mac os/logs` on the phone's storage. If it crashes, send the latest log with your phone model.

## Credits

- **Machlator**: K1rAQu and contributors, the original creator of the runtime this is built on. MIT licence.
- **Mali fork and workarounds**: swaritc741-droid.
- Built with the help of Claude (Anthropic).

The original project's README is kept in [docs_upstream_README.md](docs_upstream_README.md). The licence
([LICENSE](LICENSE)) and third-party notices ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)) apply unchanged.
