"""Runs exec/arrays_exec.metal, compiled from source by the MSL compiler, and compares every value with the one computed here.

Part of run_source_exec_test.py. The buffers are laid out here by Metal's rules for arrays of arrays: a row is as long as its
elements, each at a multiple of its own size (a float3 takes 16 bytes, a packed_float3 12, a struct of a uint and a uint2 16).
"""

import random
import struct
from pathlib import Path

BASE_AT = {0: 0x1030, 1: 0x5050, 2: 0x9010, 3: 0x20000, 4: 0xD0F0}  # spv_exec.c: where the buffers are
M32 = 0xFFFFFFFF
UNSET = 0xABABABAB
WORDS = 104  # of Results

DIR, TIGHT, SMALL, MATRICES, CELLS, TAIL, TABLE = 16, 112, 184, 208, 464, 560, 576


def bits(f: float) -> int:
    return struct.unpack("<I", struct.pack("<f", f))[0]


def folded(rows) -> int:
    n = 0
    for v in (v for row in rows for v in row):
        n = n * 3 + v
    return n


def run(spv: Path, exe: str, icd: str, work: Path, wsl, posix) -> int:
    """0 when everything is as computed. exe: spv_exec.c, built for at least WORDS words of results."""
    rnd = random.Random(11)
    memory = bytearray(rnd.randrange(256) for _ in range(0x80000))
    table = BASE_AT[0]
    dirs, tight = {}, {}
    for i in range(2):
        for k in range(3):
            dirs[i, k] = [float(rnd.randrange(1, 1000)) for _ in range(3)]
            struct.pack_into("<3f", memory, table + DIR + i * 48 + k * 16, *dirs[i, k])
    for i in range(3):
        for k in range(2):
            tight[i, k] = [float(rnd.randrange(1, 1000)) for _ in range(3)]
            struct.pack_into("<3f", memory, table + TIGHT + i * 24 + k * 12, *tight[i, k])
    u32 = lambda at: struct.unpack_from("<I", memory, at)[0]
    u16 = lambda at: struct.unpack_from("<H", memory, at)[0]
    matrix = lambda i, k, column, row: u32(table + MATRICES + i * 128 + k * 64 + column * 16 + row * 4)
    cell = lambda i, k: table + CELLS + i * 48 + k * 16
    pairs = [[[rnd.randrange(1000) for _ in range(3)] for _ in range(2)] for _ in range(2)]
    grid, nested = pairs
    for buffer, rows in ((1, grid), (4, nested)):
        for i in range(2):
            struct.pack_into("<3I", memory, BASE_AT[buffer] + i * 12, *rows[i])
    words = [[rnd.randrange(1000) for _ in range(3)] for _ in range(4)]
    for i in range(4):
        struct.pack_into("<3I", memory, BASE_AT[2] + i * 12, *words[i])

    numbers = [[1, 2, 3, 4], [5, 6, 0, 0], [9, 10, 11, 12]]
    turned = [[1, 2, 3, 4], [5, 0, 0, 0], [9, 10, 11, 102]]
    row_sum = lambda r: r[0] + r[1] * 10 + r[2] * 100
    want = [12, 6 + 0, 10, folded(numbers), 25 * 100 + 0 + 23, 24 * 100 + 15, 9 * 100 + 4, 36 * 100 + 32,
            u32(table), bits(dirs[1, 2][2]), bits(tight[2, 1][1]), u16(table + SMALL + 6) + u16(table + SMALL + 4) * 65536,
            matrix(1, 0, 2, 3), matrix(0, 1, 3, 0), u32(cell(1, 2) + 12), u32(table + TAIL),
            grid[1][2], row_sum(grid[1]), row_sum(grid[0]), grid[1][1], words[3][2] + words[1][0], nested[1][0] * 1000 + nested[0][2],
            folded(turned), 0 + 102 + 7000 + 90000, 45 * 10 + 1, grid[0][1] + grid[1][2] * 3, 23 * 100 + 34, bits(3.0 * 10 + 2.0),
            5 * 1000 + 50 * 10 + 3 + 7, 34 * 10000 + 5 * 100 + 36, 15 * 100 + 4 * 10 + 2, 1 + 2, 103 * 1000 + 200, 204 * 10 + 7,
            32 * 1000, 504, 501, 2700]
    out = [UNSET] * WORDS
    out[:len(want)] = [v & M32 for v in want]
    for i in range(4):
        out[64 + i * 3:67 + i * 3] = [i * 10 + k for k in range(3)]
    out[82:85] = [bits(1.0), bits(2.0), bits(3.0)]  # tight[1][0]: 24 bytes after 304
    out[103] = 77  # cells[1][1].v.y
    for part, at in ((96, 0), (98, 8), (99, 12)):  # cells[1][0]; a copy leaves the bytes between its members alone
        out[part] = u32(cell(1, 2) + at)

    image = work / "arrays_exec.bin"
    image.write_bytes(memory)
    r = wsl(f"{icd} {exe} '{posix(spv)}' base '{posix(image)}'")
    if r.returncode:
        print(f"failed ({r.returncode})\n{r.stderr}")
        return 1
    got = [int(line.split()[1], 16) for line in r.stdout.splitlines()]
    out += [UNSET] * (len(got) - len(out))
    wrong = [i for i in range(len(got)) if got[i] != out[i]]
    for i in wrong[:12]:
        print(f"arrays: word {i} = {got[i]:08x}, not {out[i]:08x}")
    print(f"arrays of arrays: {len(want)} values and {WORDS - 64} words written: " + ("FAILED" if wrong else "PASSED"))
    return 1 if wrong else 0
