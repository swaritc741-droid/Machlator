#!/usr/bin/env python3
"""Runs exec/construct_exec.metal, compiled from source by the MSL compiler, on this PC's graphics card
(tests/test_shaders/gpu_exec.c, waves of 32 and of 64 lanes) and compares what it writes with the values worked out here:
methods and operator[] of struct templates, [[clang::optnone]] templates, [[threadgroup(n)]] memory with a length of the
encoder's, half matrices in words of threadgroup memory, atomic_float, vectors written through a pointer to words.

Says so and passes without a graphics card.

    python tests/test_msl/run_construct_exec_test.py
"""

import os
import random
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
WORK = ROOT / "work" / "msl_bench" / "construct_exec"
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(HERE))
import run_msl_bench  # noqa: E402
import toolchain  # noqa: E402

M32 = 0xFFFFFFFF
UNSET = 0xABABABAB
AT_IN, AT_OUT, AT_SUM, SIZE = 0x1000, 0x2000, 0x8000, 0x9000
THREADS, GROUPS = 128, 3


def half_words(values):
    return list(struct.unpack(f"<{len(values) // 2}I", struct.pack(f"<{len(values)}e", *values)))


def mul(a, b, c=None):
    return [[(c[r][k] if c else 0) + sum(a[r][x] * b[x][k] for x in range(8)) for k in range(8)] for r in range(8)]


def cases(rnd):
    """name: (words of buffer 0, the results, lengths of the threadgroup memory, the two sums)"""
    out = {}
    w = [3, 2, 0, 0, 11, 22, 33, 44, 0xFEDCBA98, 0x87654321]
    v = [[e, e + 1, e + 2, e + 3] for e in w[4:8]]
    signed = lambda x: x - (1 << 32) if x >> 31 else x
    product, sproduct = w[8] * w[9], signed(w[8]) * signed(w[9])
    out["methods"] = (w, [v[k][0] + v[k][3] * 1000 if k < 3 else 0 for k in range(4)] + [w[4 + k] * 7 if k < 2 else 0 for k in range(4)] +
                      [v[1][1] + 0 + 300000, product, product >> 32, sproduct, sproduct >> 32], [], None)

    w = [rnd.randrange(65536) for _ in range(THREADS)]
    want = []
    for g in range(GROUPS):
        for i in range(THREADS):
            j = i ^ 5
            want += [w[j] + g * 65536, j + j * 2 * 256 + g * 65536, w[THREADS - 1 - j] ^ g, j * 3]
    out["group"] = (w, want, [THREADS * 2 * 4, THREADS], None)

    halves = [float(rnd.choice((-2, -1, 0, 1, 2, 3))) for _ in range(512)]
    a = [halves[4 + r * 8:4 + r * 8 + 8] for r in range(8)]
    at = lambda x, y: halves[201 + y * 10 + x]
    b = [[at(1 + r, 2 + c) for c in range(8)] for r in range(8)]
    c = [halves[200 + r * 8:200 + r * 8 + 8] for r in range(8)]
    p = mul(a, b)
    q = mul(a, c, p)
    memory = halves + [0.0] * 1536
    for r in range(8):
        for k in range(8):
            memory[512 + r * 8 + k] = p[r][k]
            memory[641 + r * 9 + k] = q[r][k]
            memory[800 + k * 8 + r] = c[r][k]
    out["matrices"] = (half_words(halves), half_words(memory), [], None)

    w = [rnd.randrange(1 << 32) for _ in range(THREADS)]
    byte = lambda n, words: words[n >> 2] >> (n & 3) * 8 & 255
    short = lambda n: w[n >> 1] >> (n & 1) * 16 & 65535
    later = bytearray(b"\1" * 512)
    for i in range(THREADS):
        later[i * 2 + 1] = i + 7
        struct.pack_into("<H", later, 256 + 2 + i * 2, w[i] & 65535) if i < 127 else None
    out["parts"] = (w, [byte(1, w) + byte((i & 64) * 4 + 3 + i, w) * 256 + byte(i + 2, w) * 65536 for i in range(THREADS)] +
                    [short(6 + i + 1) + short((i & 7) * 2 + i + 5) * 65536 for i in range(THREADS)] +
                    list(struct.unpack("<128I", later)), [], None)

    w = [rnd.randrange(1000) for _ in range(64)]
    res = [UNSET] * 320
    for i in range(32):
        res[i * 4:i * 4 + 4] = [i, w[i], ~i, 7]
    for i in range(32):
        if i & 1:
            res[128 + i * 2:130 + i * 2] = struct.unpack("<2I", struct.pack("<2f", i, 0.5))
        else:
            res[200 + i * 3:203 + i * 3] = [i, i + 1, w[i]]
    out["words"] = (w, res, [], [sum(w[i & 63] for i in range(s, THREADS * GROUPS, 2)) for s in (0, 1)])
    return out


def main() -> int:
    if sys.platform != "win32":
        print("runs on Windows only (gpu_exec.c): not run")
        return 0
    WORK.mkdir(parents=True, exist_ok=True)
    r = subprocess.run([sys.executable, "-I", str(HERE / "run_msl_bench.py"), str(HERE / "exec")], capture_output=True, text=True, errors="replace")
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    tc = toolchain.find()
    sysroot = Path(tc.ndk_tool("llvm-as")).parents[1] / "sysroot" / "usr" / "include"
    for name in ("vulkan", "vk_video"):  # by themselves: the rest of that folder is Android's C library
        if (sysroot / name).is_dir():
            (WORK / name).mkdir(exist_ok=True)
            for h in (sysroot / name).glob("*.h"):
                (WORK / name / h.name).write_bytes(h.read_bytes())
    exe = WORK / "gpu_exec.exe"
    subprocess.run(["zig", "cc", "-target", "x86_64-windows-gnu", "-O1", "-w", "-I", str(WORK), str(ROOT / "tests" / "test_shaders" / "gpu_exec.c"),
                    "-o", str(exe)], check=True)
    bad = ran = 0
    for name, (data, want, lengths, sums) in cases(random.Random(5)).items():
        spv = next(iter((run_msl_bench.WORK / "spv").glob(f"construct_exec.{name}@none.spv")), None)
        if not spv:
            print(f"{name}: no module")
            return 1
        image = bytearray(b"\xAB" * SIZE)
        image[:AT_IN] = bytes(AT_IN)
        struct.pack_into(f"<{len(data)}I", image, AT_IN, *data)
        struct.pack_into("<2I", image, AT_SUM, 0, 0)
        (WORK / "mem.bin").write_bytes(image)
        for wave in (32, 64):
            env = {**os.environ, "WAVE": str(wave), "GROUP_WORDS": ",".join(map(str, lengths))}
            r = subprocess.run([str(exe), str(spv), str(THREADS), str(GROUPS), str(WORK / "mem.bin"), str(WORK / "out.bin"), str(AT_IN),
                                str(AT_OUT), str(AT_SUM)], capture_output=True, text=True, timeout=60, env=env)
            if r.returncode == 3:
                print("no graphics card here: not run")
                return 0
            if r.returncode:
                print(f"{name}, waves of {wave}: failed ({r.returncode}) {r.stderr.strip()}")
                bad += 1
                continue
            ran += 1
            mem = (WORK / "out.bin").read_bytes()
            got = struct.unpack_from(f"<{(AT_SUM - AT_OUT) // 4}I", mem, AT_OUT)
            full = [v & M32 for v in want] + [UNSET] * (len(got) - len(want))
            wrong = [i for i in range(len(got)) if got[i] != full[i]]
            if wrong:
                bad += 1
                print(f"{name}, waves of {wave}: {len(wrong)} wrong: " + ", ".join(f"o[{i}] = {got[i]:08x}, not {full[i]:08x}" for i in wrong[:6]))
            if sums and list(struct.unpack_from("<2f", mem, AT_SUM)) != [float(s) for s in sums]:
                bad += 1
                print(f"{name}, waves of {wave}: sums {struct.unpack_from('<2f', mem, AT_SUM)}, not {sums}")
    print(f"constructs: {ran} runs of 5 kernels: " + ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
