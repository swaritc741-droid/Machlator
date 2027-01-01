"""Runs exec/templates_exec.metal, compiled from source by the MSL compiler, and compares what it writes with the values
computed here: templates that answer with types, numbers and functions, classes, alignas, sizeof, functions of the source
named like Metal's.

Part of run_source_exec_test.py.
"""

import random
import struct
from pathlib import Path

AT_IN, AT_USED, AT_CORNERS = 0x1030, 0x5050, 0x9010  # spv_exec.c: buffers 0, 1 and 2
M32 = 0xFFFFFFFF
UNSET = 0xABABABAB


def bits(f: float) -> int:
    return struct.unpack("<I", struct.pack("<f", f))[0]


def run(spv: Path, exe: str, icd: str, work: Path, wsl, posix) -> int:
    """0 when everything is as computed. exe: spv_exec.c, built for 104 words of results or more."""
    rnd = random.Random(5)
    a, b, c, d = [rnd.randrange(1, 1 << 16) for _ in range(2)] + [rnd.randrange(1 << 32) for _ in range(2)]
    memory = bytearray(0x80000)
    struct.pack_into("<4I", memory, AT_IN, a, b, c, d)
    want = [a * 2, 80, 82, a, b, 90, 91, c, 70, bits(1.5), bits(91.0), 2 * 100 + 10, 12341, 5672, 110,
            d >> 4 & 255, 5000, 0, bits(102.0), bits(2.0), d & 0xFFFF00FF | (b & 255) << 8,
            32, 16, 32, 64, 10, (9 + 20 + 300) * 2, 9, (1 + 4) * 100 + 60 + 1, bits(0.5 + 0.25 * 8.0), a + b * 4,
            b, d, 777, 3, 42, 1000 + 2000 + 1, 1, (a + 1) * 3 + 7, 3, 9]
    want.append(len(want))
    out = want + [UNSET] * (56 - len(want))
    for corner in (0, 1, 2, 0, 2, 3, 4, 5, 6):  # at.xy, then at byte 16 the tag and the weight
        out += [bits(float(corner)), bits(corner * 2.0), 100 + corner, bits(corner * 0.5)]
    out += [0] * 4

    image = work / "templates_exec.bin"
    image.write_bytes(memory)
    r = wsl(f"{icd} {exe} '{posix(spv)}' base '{posix(image)}'")
    if r.returncode:
        print(f"failed ({r.returncode})\n{r.stderr}")
        return 1
    got = [int(line.split()[1], 16) for line in r.stdout.splitlines()]
    out += [UNSET] * (len(got) - len(out))
    wrong = [i for i in range(len(got)) if got[i] != out[i] & M32]
    for i in wrong[:12]:
        print(f"templates: word {i} = {got[i]:08x}, not {out[i] & M32:08x}")
    print(f"templates and classes: {len(want)} values and 36 words written: " + ("FAILED" if wrong else "PASSED"))
    return 1 if wrong else 0
