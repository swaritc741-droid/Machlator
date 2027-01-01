#!/usr/bin/env python3
"""The store of translated code (runtime/third_party/aarchx/src/mlr_store.c, tcache.c): what one run of an Intel program
translates, the next one takes from storage. Checked with programs/store.c in the bench of run_runtime_test.py:

 - the second run translates nothing again, also when the program lies at another address;
 - a program whose file changed gets the new code, never the stored one;
 - a run that is killed leaves what it made (written two seconds later);
 - a damaged store is noticed, and an index that holds nothing useful is no harm;
 - MACHLATOR_X86_STORE=0 keeps nothing.

    python tests/test_x86/run_store_test.py [--out DIR]
"""
import argparse
import os
import pathlib
import re
import subprocess
import sys

from run_runtime_test import QEMU, ROOT, build_bench, build_programs, wsl

STORE = "/tmp/mlr_store_test"
MARK = (0x5A17C0DE).to_bytes(4, "little")
LINE = re.compile(r"translated code: (\d+) pieces taken from storage, (\d+) translated now and kept .*?, (\d+) not usable any more, (\d+) that")
bad = 0


def check(ok, what, more=""):
    global bad
    print(("ok    " if ok else "FAIL  ") + what + ("" if ok else f"   [{more}]"))
    bad += not ok


def shell(line: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", line], capture_output=True, text=True, encoding="utf-8", errors="replace")


class Run:
    def __init__(self, exe, program, env="", args="", limit="timeout 60"):
        r = shell(f"BENCH_STORE={STORE} OCERZ_TCACHE_MIN_FREE_MB=100 {env} {limit} {QEMU} {wsl(exe)} {wsl(program)} {args}")
        self.code, self.text = r.returncode, r.stdout + r.stderr
        m = LINE.search(self.text)
        self.loaded, self.made, self.stale, self.not_kept = (int(x) for x in m.groups()) if m else (-1, -1, -1, -1)
        n = re.search(r"number (\w+) sum \w+ at (\d+)", self.text)
        self.number, self.at = (n.group(1), int(n.group(2))) if n else ("", -1)
        self.good = self.code == 0 and "all passed" in self.text

    def __str__(self):
        return (f"exit {self.code}, number {self.number}, at {self.at}, {self.loaded} loaded, {self.made} made, {self.stale} stale, "
                f"{self.not_kept} not kept") + ("" if self.good else "\n" + self.text[-1500:])


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=pathlib.Path, default=pathlib.Path(os.environ.get("X86_TEST_OUT", str(ROOT / "work" / "test_x86"))))
    args = ap.parse_args()
    exe = build_bench(args.out)
    program = dict(build_programs(args.out, ["store"]))["store (new)"]

    shell(f"rm -rf {STORE}")
    off = Run(exe, program, "MACHLATOR_X86_STORE=0")
    check(off.good and off.loaded == -1 and not shell(f"ls -d {STORE}").stdout, "switched off: nothing is kept", off)

    first = Run(exe, program)
    check(first.good and first.loaded == 0 and first.made > 250, "the first run translates and keeps", first)
    second = Run(exe, program)
    check(second.good and second.loaded > 250 and second.made == 0 and second.stale == 0, "the second takes it from storage", second)
    moved = Run(exe, program, "BENCH_SLIDE=1")
    check(moved.good and moved.at != second.at and moved.loaded == second.loaded and moved.made == 0,
          "so does a run with the program at another address", f"{moved} / {second}")

    # The same file with another number in its code: the header, which names the image, is the same.
    changed = args.out / "programs" / "store_changed"
    data = program.read_bytes()
    check(data.count(MARK) == 1, "the number is in the file once", data.count(MARK))
    changed.write_bytes(data.replace(MARK, (0x5A17C0DF).to_bytes(4, "little")))
    other = Run(exe, changed)
    check(other.good and other.number == "5a17c0df" and other.stale >= 1 and other.loaded > 250, "a changed program runs its own code", other)
    back = Run(exe, program)
    check(back.good and back.number == "5a17c0de", "and the first one runs its own again", back)

    # Every data file with a byte in thirty changed, the records' heads and hashes among them.
    shell(f"cd {STORE}/tc-* && python3 - <<'EOF'\nimport glob\nfor f in glob.glob('d-*.td'):\n    b = bytearray(open(f, 'rb').read())\n"
          "    for i in range(40, len(b), 30): b[i] ^= 0x55\n    open(f, 'wb').write(b)\nEOF")
    damaged = Run(exe, program)
    check(damaged.good and damaged.number == "5a17c0de" and damaged.loaded < 20, "a damaged store is not used", damaged)
    shell(f"cd {STORE}/tc-* && rm d-*.td")
    empty = Run(exe, program)
    check(empty.good and empty.loaded == 0, "an index without its files is no harm", empty)
    shell(f"cd {STORE}/tc-* && head -c 5000 /dev/urandom > index")
    broken = Run(exe, program)
    check(broken.good, "nor is a broken index", broken)

    shell(f"rm -rf {STORE}")
    killed = Run(exe, program, "", "wait", "timeout -s KILL 6")
    check(killed.code != 0 and killed.number == "5a17c0de", "a run is killed", killed)
    after = Run(exe, program)
    check(after.good and after.loaded > 250, "what it made was kept", after)

    # Another build of the translator, or other instructions of the processor: another folder; the old one goes in an hour.
    names = shell(f"ls {STORE}").stdout.split()
    ordered = Run(exe, program, "MACHLATOR_X86_ORDER=2")
    more = shell(f"ls {STORE}").stdout.split()
    check(ordered.good and ordered.loaded == 0 and len(more) == len(names) + 1, "code made for another memory order is kept apart", f"{ordered} {more}")
    shell(f"touch -d '2 hours ago' {STORE}/{names[0]}")
    again = Run(exe, program, "MACHLATOR_X86_ORDER=2")
    shell("sleep 1")
    left = shell(f"ls {STORE}").stdout.split()
    check(again.good and again.loaded > 250 and names[0] not in left, "a store nobody uses any more is deleted", f"{again} {left}")

    # The storage has less free space than is to be left: nothing is written, and the game runs.
    shell(f"rm -rf {STORE}")
    full = Run(exe, program, "OCERZ_TCACHE_MIN_FREE_MB=100000000")
    check(full.good and not shell(f"ls {STORE}/*/d-*").stdout, "nothing is written to a full storage", full)
    shell(f"rm -rf {STORE}")
    print("FAILED" if bad else "all passed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
