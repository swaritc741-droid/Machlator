<p align="center">
  <img src="docs/icon.png" width="128" alt="Machlator Mali icon">
</p>

<h1 align="center">Machlator Mali</h1>

<h3 align="center">📱 Built entirely on a Google Pixel 9a, together with Claude.<br>No laptop. No Windows PC. Just a phone.</h3>

<p align="center">
  Run <b>macOS games built for Apple silicon</b> (tested with <b>Resident Evil Village</b>, <b>Sniper Elite 4</b> and an early <b>Cyberpunk 2077</b>) on Android phones with <b>Mali GPUs</b>,<br>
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

## Game status

Tested on one phone, a Google Pixel 9a (Mali-G715, Tensor G4, 8 GB). Everything else in this README is an estimate.

| Game | System driver | Custom driver ([PanVK](https://gitlab.freedesktop.org/mesa/mesa), tested: faux123 PanVK universal v2.1.0-beta-18) |
|---|---|---|
| Resident Evil Village | Playable, about 20-30 fps in low settings | Playable |
| Sniper Elite 4 | Crashes at start | **Playable** (one 38 minute session without a crash) |
| Cyberpunk 2077 | Early stage: the GPU is lost after 1-3 minutes | Early stage: runs from a few minutes up to 16 minutes before the GPU is lost |

**Cyberpunk 2077 is an early, experimental port.** It is only really playable with a custom driver, and it still crashes.
It uses two experimental runtime switches (Debug > Runtime switches): `MACHLATOR_SG_EMU` and `MACHLATOR_ADDR_FLOOR`.
Both are off by default and can make a scene render wrongly. Not every crash is understood yet.

The custom driver is a file you add yourself; it is not included. Without one, the phone's own Vulkan driver is used.

## What this fork changes

- Workarounds found on a Pixel 9a (Mali-G715): crash skips for two indirect mesh draws that hang Mali, game-specific
  fixes, a thermal and frame-pacing hint (ADPF) that also reports the GPU's time, and a touch layout.
- **Custom driver loading on Android 17** (pointer authentication made the loader fail).
- **Cyberpunk 2077 work:** a fuller GPU fault report (faulting address, the pass and shaders the GPU stopped in, their
  dumps), a memory guard tail, `MACHLATOR_KEEP_BLOCKS`, `MACHLATOR_SG_EMU` (32-lane SIMD-group shuffles and reductions
  through shared memory on 16-lane Mali waves) and `MACHLATOR_ADDR_FLOOR` (pointers below `0x4000000000` and
  out-of-range texture-table indices are read as zero instead of crashing the GPU).
- Everything else is upstream Machlator 0.6.72 (this fork follows upstream releases).

## Supported GPUs

**This is my assessment, not a test result.** Only the Mali-G715 in a Pixel 9a has been tried. "With driver" means a custom
PanVK driver (Mali) or Turnip (Adreno); "without" means the phone's own Vulkan driver. Frame rates are rough guesses for
Resident Evil Village at low settings; the other games are heavier.

| Phone chip (GPU) | Without custom driver | With custom driver |
|---|---|---|
| Unisoc T606 / T612 / T616 / T7xx (Mali-G57 MC1-2, PowerVR) | Not playable, too slow | Not playable, too slow |
| MediaTek Helio G85 / G88 / G96 (Mali-G52 / G57) | Not playable | Not playable |
| MediaTek Helio G99 (Mali-G57 MC2) | Not playable: far too slow, and 6-8 GB of RAM is not enough | Not playable |
| MediaTek Dimensity 700 / 810 / 920 (Mali-G57 / G68) | Runs at best as a slideshow (under 10 fps) | Under 10 fps, may start |
| MediaTek Dimensity 1080 / 7200 / 8020 (Mali-G610 / G77 MC9) | About 10-15 fps at the lowest settings; may crash | About 10-20 fps, more stable |
| MediaTek Dimensity 8200 / 8300 / 8400 (Mali-G610 / G615 MC6 / G720) | About 15-25 fps at low settings | Playable, 20-30 fps |
| Tensor G3 / G4 (Mali-G715 / G715 MC7) | **Tested on G4:** RE8 20-30 fps; Sniper Elite 4 and Cyberpunk crash | **Tested on G4:** RE8, Sniper Elite 4 playable; Cyberpunk early |
| Dimensity 9000 / 9200 / 9300 / 9400 (Mali-G710 / G715 / G720 / G925) | Expected 25-40 fps | Expected 30-45 fps |
| Snapdragon 8 Gen 1 / 2 / 3 / 8 Elite (Adreno 730 / 740 / 750 / 830) | Supported by upstream, untested here | Turnip driver, upstream's main target |
| Snapdragon 6xx / 7xx below Gen 1 (Adreno 6xx) | Not recommended | Not recommended |
| Google Tensor G5 / Pixel 10, other PowerVR | **Not supported** | **Not supported** |

All of them need Android 12 or newer with Vulkan 1.1, a 64-bit arm phone and **8 GB of RAM or more** (12 GB is better).
If your chip is not listed, a log from a run helps: open an issue with your phone model and the latest file from
`Mac os/logs`.

## Using it

1. Install the APK from the [Releases](../../releases) page.
2. Open the app, add your own Mac game files (the game's `.app` folder) from the library screen. For Sniper Elite 4 and Cyberpunk 2077 add a custom driver first.
3. Start the game. The first start compiles shaders and takes a while.

Logs are written to `Mac os/logs` on the phone's storage. If it crashes, send the latest log with your phone model.

## Credits

- **Machlator**: K1rAQu and contributors, the original creator of the runtime this is built on. MIT licence.
- **Mali fork and workarounds**: swaritc741-droid.
- Built with the help of Claude (Anthropic).

The original project's README is kept in [docs_upstream_README.md](docs_upstream_README.md). The licence
([LICENSE](LICENSE)) and third-party notices ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)) apply unchanged.
