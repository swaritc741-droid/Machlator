#!/usr/bin/env python3
"""A kernel with [[stage_in]] (exec/stage_in_exec.metal) reads its vertices as the pipeline's descriptor says: every format the
runtime hands on, attributes that begin inside a word (an offset or a stride that is not a multiple of 4), the packed
10-10-10-2 and BGRA formats, attributes that are not described. And it reads nothing behind the last vertex: a stream that
ends with the mapped memory.

The descriptor is the module's specialization constants (metal_shaders.hpp kStageInSpecBase); they are written into the module
here, as the pipeline would do it. It is executed on Mesa's software driver inside WSL (gcc, libvulkan-dev,
mesa-vulkan-drivers); says so and passes when there is no WSL.

    python tests/test_msl/run_stage_in_exec_test.py
"""

import random
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = Path(__file__).resolve().parent / "exec"
WORK = ROOT / "work" / "msl_bench"
STREAM, OUT = 0x5050, 0x20000  # spv_exec.c: where buffers 1 and 3 are
END = 1 << 21                  # ... and where its memory ends
VERTICES, FIELDS = 12, 6
BASE, INDEX = 64, 64 + 16 * 4  # kStageInSpecBase, kStageInIndexSpec

# MTLAttributeFormat, as metal_runtime_setup_register.inl (stage_in_spec_of) puts it: components, kind, packed; and its reading.
U = lambda bits: lambda v: v / ((1 << bits) - 1)
I = lambda bits: lambda v: max(v / ((1 << bits - 1) - 1), -1.0)
SAME = lambda v: v
FORMATS = {}
for name, code, unpack, kind, turn, whole in (
        ("UChar", 1, "B", 5, SAME, True), ("Char", 4, "b", 6, SAME, True), ("UCharN", 7, "B", 3, U(8), False),
        ("CharN", 10, "b", 4, I(8), False), ("UShort", 13, "H", 9, SAME, True), ("Short", 16, "h", 10, SAME, True),
        ("UShortN", 19, "H", 7, U(16), False), ("ShortN", 22, "h", 8, I(16), False), ("Half", 25, "e", 11, SAME, False)):
    for n in (2, 3, 4):
        FORMATS[f"{name}{n}"] = (n, kind, 0, f"<{n}{unpack}", turn, whole)
for name, unpack, kind, whole in (("Float", "f", 0, False), ("Int", "i", 2, True), ("UInt", "I", 1, True)):
    for n in (1, 2, 3, 4):
        FORMATS[f"{name}{n}"] = (n, kind, 0, f"<{n}{unpack}", SAME, whole)
FORMATS["UInt1010102N"] = (4, 3, 1, "<I", None, False)
FORMATS["Int1010102N"] = (4, 3, 2, "<I", None, False)
FORMATS["UChar4N_BGRA"] = (4, 3, 3, "<4B", None, False)


def read(fmt: str, data: bytes, at: int) -> list:
    n, _, packed, layout, turn, whole = FORMATS[fmt]
    v = struct.unpack_from(layout, data, at)
    if packed in (1, 2):
        parts = [v[0] >> 10 * k & (3 if k == 3 else 1023) for k in range(4)]
        if packed == 1:
            v = [p / (3 if k == 3 else 1023) for k, p in enumerate(parts)]
        else:
            half = lambda k: 2 if k == 3 else 512
            v = [max((p - 2 * half(k) if p >= half(k) else p) / (half(k) - 1), -1.0) for k, p in enumerate(parts)]
    elif packed == 3:
        v = [v[2] / 255, v[1] / 255, v[0] / 255, v[3] / 255]
    else:
        v = [turn(x) for x in v]
    return list(v) + ([0, 0, 0, 1] if whole else [0.0, 0.0, 0.0, 1.0])[n:]


def specialised(module: bytes, spec: dict) -> bytes:
    """The module with other values of its specialization constants, by SpecId."""
    words = list(struct.unpack(f"<{len(module) // 4}I", module))
    of, at = {}, 5
    while at < len(words):
        length, op = words[at] >> 16, words[at] & 0xFFFF
        if op == 71 and words[at + 2] == 1:  # OpDecorate id SpecId n
            of[words[at + 1]] = words[at + 3]
        elif op == 50 and words[at + 2] in of:  # OpSpecConstant type id value
            words[at + 3] = spec.get(of[words[at + 2]], words[at + 3])
        at += length
    return struct.pack(f"<{len(words)}I", *words)


def spec_words(layout: dict, stride: int, moved: int = 0) -> dict:
    out = {}
    for loc, (fmt, offset) in layout.items():
        n, kind, packed = FORMATS[fmt][:3]
        across = (offset + moved | stride) & 3 != 0
        out[BASE + loc * 4] = n | kind << 4 | across << 8 | packed << 9
        out[BASE + loc * 4 + 1] = offset + moved
        out[BASE + loc * 4 + 2] = 1 | 5 << 8 | 1 << 16  # buffer 1, by the thread's position, a step for each
        out[BASE + loc * 4 + 3] = stride
    return out


# The attributes 0..5 of the kernel: float3, float4, float4, float2, uint4, int3.
LAYOUTS = [
    ("on words", {0: ("Float3", 0), 1: ("UCharN4", 12), 2: ("Half4", 16), 3: ("UShortN2", 24), 4: ("UShort4", 28), 5: ("Char3", 36)}, 40),
    ("22 bytes a vertex, halves", {0: ("Half3", 0), 1: ("Half4", 6), 2: ("Half4", 14)}, 22),
    ("packed", {0: ("Float3", 0), 1: ("UInt1010102N", 12), 2: ("Int1010102N", 16), 3: ("Half2", 20)}, 24),
    ("packed and BGRA inside words", {0: ("Half3", 0), 1: ("UInt1010102N", 6), 2: ("UChar4N_BGRA", 10), 3: ("Half2", 14), 4: ("UChar4", 18)}, 22),
    ("BGRA", {0: ("Float3", 0), 1: ("UChar4N_BGRA", 12), 2: ("Int1010102N", 16)}, 20),
    ("words at odd bytes", {0: ("Float3", 1), 1: ("Float4", 13), 2: ("ShortN4", 29), 3: ("Float1", 37), 4: ("UInt4", 41), 5: ("Int3", 57)}, 71),
    ("small ones at odd bytes", {0: ("UCharN3", 1), 1: ("CharN2", 4), 2: ("ShortN3", 7), 3: ("Half2", 13), 4: ("UChar3", 17), 5: ("Short3", 21)}, 27),
    ("nothing described but one", {2: ("UInt1010102N", 2)}, 6),
]


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=80)


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    r = subprocess.run([sys.executable, "-I", str(SRC.parent / "run_msl_bench.py"), str(SRC)], capture_output=True, text=True, errors="replace")
    spv = next(iter((WORK / "spv").glob("stage_in_exec.k@none.spv")), None)
    if r.returncode or not spv:
        print(r.stdout + r.stderr)
        return 1
    exe = f"/tmp/machlator_spv_exec_stage_in_{zlib.crc32(str(ROOT).encode()):08x}"
    r = wsl(f"cc -O1 -DRESULT_WORDS={VERTICES * FIELDS * 4} -o {exe} '{posix(ROOT)}/tests/test_shaders/spv_exec.c' -lvulkan")
    if r.returncode:
        print(r.stderr)
        return 1
    icd = f"VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1) SPV_GROUPS={VERTICES} SPV_GRID={VERTICES}"
    module, image = WORK / "stage_in.spv", WORK / "stage_in.bin"
    rnd, bad, checked = random.Random(27), 0, 0

    def run(spec: dict, data: bytes) -> subprocess.CompletedProcess:
        memory = bytearray(0x80000)
        memory[STREAM:STREAM + len(data)] = data
        image.write_bytes(memory)
        module.write_bytes(specialised(spv.read_bytes(), spec))
        return wsl(f"{icd} {exe} '{posix(module)}' base '{posix(image)}'")

    for name, layout, stride in LAYOUTS:
        data = bytearray(rnd.randrange(256) for _ in range(stride * VERTICES + 16))
        for i in range(VERTICES):  # floats and halves that are numbers
            for fmt, offset in layout.values():
                if fmt.startswith(("Float", "Half")):
                    form = FORMATS[fmt][3]
                    values = [rnd.randrange(-4096, 4096) / 64 for _ in range(FORMATS[fmt][0])]
                    struct.pack_into(form, data, i * stride + offset, *values)
        r = run(spec_words(layout, stride), bytes(data))
        if r.returncode:
            print(f"{name}: failed ({r.returncode})\n{r.stderr}")
            return 1
        got = [int(line.split()[1], 16) for line in r.stdout.splitlines()]
        wrong = 0
        for i in range(VERTICES):
            for loc, lanes in enumerate((3, 4, 4, 2, 4, 3)):
                fmt, offset = layout.get(loc, (None, 0))
                # Not described: (0, 0, 0, 1) of the attribute's own type.
                want = read(fmt, data, i * stride + offset) if fmt else [0, 0, 0, 1]
                for k in range(lanes):
                    v = got[(i * FIELDS + loc) * 4 + k]
                    if loc < 4:
                        value = struct.unpack("<f", struct.pack("<I", v))[0]
                        ok = abs(value - want[k]) <= 1e-6 * max(1.0, abs(want[k]))
                    else:
                        value, ok = v, v == int(want[k]) & 0xFFFFFFFF
                    checked += 1
                    wrong += not ok
                    if not ok and wrong <= 4:
                        print(f"{name}: vertex {i}, attribute {loc} ({fmt}), lane {k}: {value}, not {want[k]}")
        print(f"{'FAILED' if wrong else 'ok'}: {name}")
        bad += bool(wrong)
        # The last vertex ends with the memory: one more word is a page nobody mapped. Four bytes further must be the end of it.
        ends = max(offset + struct.calcsize(FORMATS[fmt][3]) for fmt, offset in layout.values()) + stride * (VERTICES - 1)
        inside = run(spec_words(layout, stride, END - STREAM - ends), b"").returncode
        outside = run(spec_words(layout, stride, END - STREAM - ends + 4), b"").returncode
        if inside or not outside:
            print(f"FAILED: {name}: at the end of the memory {inside}, over it {outside}")
            bad += 1
    print(f"{checked} values: " + ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
