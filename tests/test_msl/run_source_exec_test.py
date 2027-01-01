#!/usr/bin/env python3
"""Runs exec/source_exec.metal, compiled from source by the MSL compiler, and compares what it writes with the values
computed here: addresses in argument buffers, byte pointers, 64-bit and small integers, struct templates, parameter packs,
operands that must not be evaluated, the choice among overloads and templates, bytes of threadgroup words, packed vectors
in structs. Then exec/arrays_exec.metal (arrays_exec.py): arrays of arrays; exec/templates_exec.metal (templates_exec.py):
templates that answer with types, classes, alignas; and exec/multisample.metal (multisample_exec.py): a target with four
samples a pixel.

The module comes from msl_bench (run_msl_bench.py builds it). It is executed on Mesa's software driver inside WSL (gcc,
libvulkan-dev, mesa-vulkan-drivers); says so and passes when there is no WSL.

    python tests/test_msl/run_source_exec_test.py
"""

import random
import shutil
import struct
import subprocess
import sys
import zlib
from functools import reduce
from pathlib import Path

import arrays_exec
import multisample_exec
import templates_exec

ROOT = Path(__file__).resolve().parents[2]
SRC = Path(__file__).resolve().parent / "exec"
WORK = ROOT / "work" / "msl_bench"
BASE = 0x1000000000
M32 = 0xFFFFFFFF
AT_SET, AT_ZERO = 0x1030, 0x5050  # spv_exec.c: where buffers 0 and 1 are
AT_WORDS, AT_BYTES, AT_STREAMS = 0x30010, 0x40000, 0x50020
AT_OUT = 0x20000  # ... and buffer 3, the results


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=80)


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def bits(f: float) -> int:
    return struct.unpack("<I", struct.pack("<f", f))[0]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    r = subprocess.run([sys.executable, "-I", str(SRC.parent / "run_msl_bench.py"), str(SRC)], capture_output=True, text=True, errors="replace")
    spv, arrays, templates = (next(iter((WORK / "spv").glob(f"{n}@none.spv")), None)
                              for n in ("source_exec.k", "arrays_exec.arrays", "templates_exec.templates"))
    if r.returncode or not spv or not arrays or not templates:
        print(r.stdout + r.stderr)
        return 1

    w = [0x12345678, 0x9ABCDEF0, 0x81FE037F, 0x8007FACE]
    rnd = random.Random(7)
    b = bytes(rnd.randrange(256) for _ in range(5)) + b"\xF0" + bytes(rnd.randrange(256) for _ in range(250))
    memory = bytearray(0x80000)
    struct.pack_into("<5Q", memory, AT_SET, BASE + AT_WORDS, BASE + AT_BYTES, 0, BASE + AT_STREAMS, BASE + AT_OUT)
    struct.pack_into("<4I", memory, AT_WORDS, *w)
    memory[AT_BYTES:AT_BYTES + len(b)] = b
    struct.pack_into("<QIIQII", memory, AT_STREAMS, 0, 0, 0, BASE + AT_BYTES + 100, 7, 1)
    image = WORK / "source_exec.bin"
    image.write_bytes(memory)

    u32 = lambda at: struct.unpack_from("<I", b, at)[0]
    big = w[0] << 32 | w[1]
    neg = w[2] - (1 << 32) - (1 << 32)
    s8 = lambda v: v - 256 if v > 127 else v
    want = [w[2], b[3] | b[4] << 8, u32(1), u32(12), struct.unpack_from("<H", b, 6)[0], b[121], 77, 2,
            big >> 20, (big * 3 & (1 << 64) - 1) + M32 >> 32, big % 1000003, 1, neg >> 33, -(-neg // 7), (neg & M32) >> 1, w[0],
            (w[2] & 255) + (w[3] & 255), bits(3.5), 204, 301, s8(b[5]), (w[0] + 255) & 255,
            9, 0, 1103, 2 + 30, 0, 107, bits(1.0 + 20.0 - 300.0), sum(s8(w[2] >> s & 255) for s in (24, 16, 8, 0)),
            w[3] >> 10 & 1023, (w[3] & 0xFFFF) - 0x10000, 3, b[3] * 256 + b[4], u32(8), 1234, 4321,
            reduce(lambda h, x: h * 31 + x, b[:5], 0), u32(20), u32(24), b[108],
            1 * 1000000 + 13 * 10000 + 22 * 100 + 30, 4001, w[3],
            w[0], w[1] & 0xFFFF | 0xBCDE << 16, w[2] & 0xFFFF00FF | 0x5A << 8, w[3] & 0xFFFFFF00 | 0xFF, 0x5A * 65536 + 0xBCDE,
            w[0] * w[1], w[0] * w[1] >> 32, (w[2] - (1 << 32)) * w[0] >> 32, 8, 5082, 3,
            1, 2, 21, 3, 7, 4, 11, b[101] + 1000, sum(1 << k for k in range(3) if b[k] >= b[1]) + 16, 2,
            2221, 12241, 0xFD, 0x12340100, 0x00010001, 0x77, 0x77 + 256 + 1024 + 2048, 23, w[1],
            # a = 1; b = (2, 4, 4), then b.zx = (2, 4); c = b.yz / 2; d, e in halves and bytes
            bits(1.0), bits(4.0), bits(4.0), bits(2.0), bits(2.0), bits(1.0), 0x40003C00, 0x02014000, 0x00000409,
            24 + 400 + 120000, 20 + 2, 9 * 16 + 2]
    exe = f"/tmp/machlator_spv_exec_source_{zlib.crc32(str(ROOT).encode()):08x}"  # one per tree: they run side by side
    r = wsl(f"cc -O1 -DRESULT_WORDS={arrays_exec.WORDS} -o {exe} '{posix(ROOT)}/tests/test_shaders/spv_exec.c' -lvulkan")
    if r.returncode:
        print(r.stderr)
        return 1
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    r = wsl(f"{icd} {exe} '{posix(spv)}' base '{posix(image)}'")
    if r.returncode:
        print(f"failed ({r.returncode})\n{r.stderr}")
        return 1
    got = [int(line.split()[1], 16) for line in r.stdout.splitlines()]
    bad = 0
    for i, v in enumerate(want):
        if got[i] != v & M32:
            bad += 1
            print(f"o[{i}] = {got[i]:08x}, not {v & M32:08x}")
    if any(v != 0xABABABAB for v in got[len(want):]):
        bad += 1
        print("written past the results")
    print(f"{len(want)} values: " + ("FAILED" if bad else "PASSED"))
    bad += arrays_exec.run(arrays, exe, icd, WORK, wsl, posix)
    bad += templates_exec.run(templates, exe, icd, WORK, wsl, posix)
    return 1 if multisample_exec.run(WORK / "spv", wsl, posix) or bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
