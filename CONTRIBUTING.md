# Contributing to Machlator

Machlator is a small project with a large runtime. This page describes how to build it, which
checks to run and what a change should include.

## Before you start

- Read the README first: it lists the supported games and the devices the project has been tested on.
- Bugs are much easier to fix with a **log**: each start writes `machlator_<date>.log` next to the game
  (the game's **Logs** page shares it). The launcher's own log is under **Settings → Logs**.
- Do not attach game files to issues or pull requests. The project contains no game files.

## Build and run

Requirements: Python 3.9+. The JDK, Kotlin compiler and Android SDK / NDK are downloaded into `.deps/`
by `tools/toolchain.py` (also called from the build script).

```
python tools/build_apk.py            # builds work/Machlator.apk
python tools/build_apk.py --deps-only  # only fetch and check the toolchain
```

The result is `work/Machlator.apk`; `--ludashi` and `--pubg` also build the two renamed variants.
The build needs network access on the first run (dependencies are downloaded and checked against
the SHA-256 values in `tools/`).

The Linux Steam compatibility tool is built in Docker:

```
linux/build.sh --package
```

## PC tests

Most logic does not need a phone: the tests in `tests/` compile the Android-free sources and run them
on the PC (JVM tests via `kotlinc`, C++ tests via `clang`/`zig`/`g++`). Each directory has a
`run_*.py` entry point; its docstring names its requirements.

Checks that need nothing but Python (run in CI on every push/PR):

```
python3 tools/launcher_strings.py
python3 tests/test_loader/run_signal_stack_test.py
python3 tests/test_shaders/translator_id_test.py
python3 tests/test_nethost/run_nethost_test.py --work "$PWD/work/net_test"
```

Some tests need `zig`, some need `kotlinc` and the Android SDK, and some run a Mesa software Vulkan
driver inside WSL (Windows only). Read the docstring of a `run_*.py` before running it; they say
what the script needs. If a test prints that it is skipped because a required tool is missing, that
is expected on machines without that tool.

## What a pull request should contain

- A short description of what is wrong and how the change fixes it.
- The commands you ran and their result (and, for game fixes, the game log).
- If the change touches a testable part of the code, a test in the matching `tests/` directory.
- Platform tests: note which phone / GPU driver the change was tried on, and what was observed.

## Coding style

- The code has comments that explain *why* a workaround exists (which game, which version, which bug).
  Keep that style: a change that looks arbitrary without a comment is hard to review.
- Keep the string resources in `android-app/src/main/res/values*/strings.xml` in sync when you
  add a string: `tools/launcher_strings.py` checks the keys and placeholder names.
- Do not commit game files, logs, `.deps/` or `work/`.

## Licence

The project's own code is MIT; the APK as a whole is distributed under GPL-3.0 (see README).
By contributing you agree to have your code released under the same licences.
