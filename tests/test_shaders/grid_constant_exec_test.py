#!/usr/bin/env python3
"""The trial MACHLATOR_GRID_CONSTANT=1 (metal_shaders.hpp kTranslatorAbGridConstant), by its results.

Metal starts no thread outside the grid of a dispatchThreads; Vulkan starts whole groups, so every thread of a translated kernel
asks whether it lies outside the grid the runtime wrote into the kernel's arguments. With the trial that question stands behind
a specialization constant (SpecId 3, default 1), and a dispatch that has no grid takes a pipeline with the constant 0.

Two kernels, one of them with a barrier (there a thread outside the grid runs on and its writes go nowhere), each translated
as now and with the trial, run as two groups of four threads on Mesa's software driver inside WSL (spv_exec.c):
  - a grid of six threads: the trial's kernel with the constant left alone, and with it 1, writes what today's kernel writes:
    six threads' words;
  - no grid: the trial's kernel with the constant 0 writes what today's kernel writes: all eight threads' words. That is the
    only way the runtime uses the constant 0 (compute_variant, cenc_prepare_dispatch_args);
  - a grid of six threads and the constant 0, which the runtime never makes: all eight write, so the constant is what decides.

Needs gcc, libvulkan-dev and mesa-vulkan-drivers in WSL; without them the kernels are only translated and validated.

    python tests/test_shaders/grid_constant_exec_test.py
"""
import os
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "tools"))
import field_checks_exec_test as fields_test  # noqa: E402
import run_air_corpus as corpus  # noqa: E402
import toolchain  # noqa: E402
from local_ptr_phi_contract_test import PRELUDE, wrap_bitcode  # noqa: E402

TRIAL = 32768  # metal_shaders.hpp kTranslatorAbGridConstant
SPEC_ID = 3    # ... kGridSpecId
RESULTS = 64   # words of buffer 3
FRESH = 0xABABABAB  # what spv_exec.c fills the results with
GROUP, GROUPS, GRID = 4, 2, 6


def kernel(barrier: bool) -> str:
    """Thread x writes 4096 + x to word x; with a barrier, behind it, 8192 + x to word 16 + x."""
    more = """  call void @air.wg.barrier(i32 2, i32 1)
  %x16 = add i64 %x6, 16
  %p2 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %x16
  %v2 = add i32 %x, 8192
  store i32 %v2, ptr addrspace(1) %p2, align 4
""" if barrier else ""
    return PRELUDE + f"""
declare void @air.wg.barrier(i32, i32)
define void @k(ptr addrspace(1) %out, <3 x i32> %tid) {{
entry:
  %x = extractelement <3 x i32> %tid, i32 0
  %x6 = zext i32 %x to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %x6
  %v = add i32 %x, 4096
  store i32 %v, ptr addrspace(1) %p, align 4
{more}  ret void
}}
!air.kernel = !{{!0}}
!0 = !{{ptr @k, !1, !2}}
!1 = !{{}}
!2 = !{{!3, !4}}
!3 = !{{i32 0, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}}
!4 = !{{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tid"}}
"""


def expected(threads: int, barrier: bool) -> list:
    w = [FRESH] * RESULTS
    for x in range(threads):
        w[x] = 4096 + x
        if barrier:
            w[16 + x] = 8192 + x
    return w


def spec_ids(spv: bytes) -> set:
    w = struct.unpack(f"<{len(spv) // 4}I", spv)
    i, ids = 5, set()
    while i < len(w):
        if (w[i] & 0xFFFF) == 71 and (w[i] >> 16) >= 4 and w[i + 2] == 1:  # OpDecorate ... SpecId
            ids.add(w[i + 3])
        i += w[i] >> 16
    return ids


def main() -> int:
    tc = toolchain.find()
    llvm_as, val = tc.ndk_tool("llvm-as"), corpus.find_spirv_val()
    work = corpus.WORK / "grid_constant"
    in_dir = work / "in"
    in_dir.mkdir(parents=True, exist_ok=True)
    for old in in_dir.glob("*"):
        old.unlink()
    names = {"plain": False, "barrier": True}
    for name, barrier in names.items():
        ll, bc = work / f"{name}.ll", work / f"{name}.bc"
        ll.write_text(kernel(barrier), encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"0000_cs_{name}_cs_abcdef0123456789.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))
    bad, spv = 0, {}
    exe = corpus.build()
    for way, ab in (("now", 0), ("trial", TRIAL)):
        out = work / way
        out.mkdir(exist_ok=True)
        res = subprocess.run([str(exe), str(in_dir), str(out)], capture_output=True, text=True, env={**os.environ, "MLR_CORPUS_AB": str(ab)})
        for name in names:
            p = out / f"0000_cs_{name}_cs_abcdef0123456789.spv"
            if f"{p.stem}.air.bc\tcs\tok" not in res.stdout:
                print(f"{name}, {way}: not translated: {res.stdout.strip()[:300]} {res.stderr.strip()[:300]}")
                return 1
            if val:
                chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(p)], capture_output=True, text=True)
                if chk.returncode:
                    print(f"{name}, {way}: invalid SPIR-V: {(chk.stderr or chk.stdout).strip()}")
                    bad += 1
            spv[name, way] = p
            if (SPEC_ID in spec_ids(p.read_bytes())) != (way == "trial"):
                print(f"{name}, {way}: the grid's constant is {'there' if way == 'now' else 'missing'}")
                bad += 1

    if not shutil.which("wsl"):
        print("no WSL here: translated and validated only")
        return 1 if bad else 0
    run = f"/tmp/machlator_spv_exec_grid_{zlib.crc32(str(HERE).encode()):08x}"  # one per tree
    r = fields_test.wsl(f"cc -O1 -DRESULT_WORDS={RESULTS} -o {run} '{fields_test.posix(HERE)}/spv_exec.c' -lvulkan")
    if r.returncode:
        print("no compiler with Vulkan in WSL: translated and validated only\n" + r.stderr[:300])
        return 1 if bad else 0
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    all_threads = GROUP * GROUPS
    runs = [  # (what, the module, the grid's width, the constant or None, the threads that write)
        ("today's kernel, a grid", "now", GRID, None, GRID),
        ("today's kernel, no grid", "now", 0, None, all_threads),
        ("the trial's kernel, a grid, the constant left alone", "trial", GRID, None, GRID),
        ("the trial's kernel, a grid, the constant 1", "trial", GRID, 1, GRID),
        ("the trial's kernel, no grid, the constant 1", "trial", 0, 1, all_threads),
        ("the trial's kernel, no grid, the constant 0", "trial", 0, 0, all_threads),
        ("the trial's kernel, a grid, the constant 0 (never made by the runtime)", "trial", GRID, 0, all_threads),
    ]
    checked = 0
    for name, barrier in names.items():
        for what, way, grid, const, threads in runs:
            env = f"SPV_GROUP={GROUP} SPV_GROUPS={GROUPS} SPV_GRID={grid}" + (f" SPV_SPEC3={const}" if const is not None else "")
            r = fields_test.wsl(f"{icd} {env} {run} '{fields_test.posix(spv[name, way])}' base")
            if r.returncode:
                print(f"{name}, {what}: failed ({r.returncode}) {r.stderr[:300]}")
                bad += 1
                continue
            got = [int(line.split()[1], 16) for line in r.stdout.splitlines()]
            want = expected(threads, barrier)
            checked += len(want)
            wrong = [i for i, (w, h) in enumerate(zip(want, got)) if w != h]
            if wrong or len(got) < len(want) or any(v != FRESH for v in got[len(want):]):
                bad += 1
                print(f"{name}, {what}: {len(wrong)} words differ" + (f", first word {wrong[0]}: {got[wrong[0]]:08x}, not {want[wrong[0]]:08x}" if wrong else ""))
    print(f"grid constant: {checked} words of {len(names) * len(runs)} dispatches compared: " + ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
