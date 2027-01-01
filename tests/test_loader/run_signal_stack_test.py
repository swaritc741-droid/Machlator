#!/usr/bin/env python3
"""Every signal handler of the runtime runs on the alternate signal stack (SA_ONSTACK). Reads the sources, runs nothing.

    python tests/test_loader/run_signal_stack_test.py

A signal can interrupt a game's thread at any instruction. Code built for macOS keeps values in the 128 bytes below sp;
on arm64 Linux puts the signal's frame exactly there unless the handler has a stack of its own. The stall sampler lacked
the flag up to 0.5.81 and changed two registers of Zelda's sound thread, which then crashed.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# A handler of the game's own: it gets the stack the game asked for (darwin_signals.cpp hands the flag on).
GAME_HANDLERS = {"runtime/darwin/darwin_signals.cpp"}
# A part of the translator's standalone program: kept with its sources, in no build of ours (build_apk.py, build_aarchx).
NOT_BUILT = {"runtime/third_party/aarchx/src/vm.c"}
ASSIGN = re.compile(r"\bsa_flags\s*=(?!=)\s*([^;]*);")


def main() -> int:
    seen, bad = 0, []
    for top in ("runtime", "android-app/src/main/cpp"):
        for p in sorted((ROOT / top).rglob("*")):
            if p.suffix not in (".cpp", ".inl", ".hpp", ".c", ".h"):
                continue
            rel = p.relative_to(ROOT).as_posix()
            if rel in GAME_HANDLERS or rel in NOT_BUILT:
                continue
            text = p.read_text(encoding="utf-8", errors="replace")
            for m in ASSIGN.finditer(text):
                if "SA_SIGINFO" not in m.group(1) and "SA_RESTART" not in m.group(1):
                    continue
                seen += 1
                if "SA_ONSTACK" not in m.group(1):
                    bad.append(f"{rel}:{text.count(chr(10), 0, m.start()) + 1}: sa_flags = {m.group(1).strip()}")
    for b in bad:
        print("no SA_ONSTACK:", b)
    ok = not bad and seen >= 5
    print(f"Signal stack test: {'PASS' if ok else 'FAIL'} ({seen} handlers)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
