#!/usr/bin/env python3
"""Contract test for phi/select lowering of local pointers.

The structured-CFG case is the Cronos SM5 contract shape: a phi in a switch-structured CFG takes one
incoming pointer from a select between rows of one local array. The struct-member case is the same
access-path merging machinery at a position where SPIR-V requires a constant: different struct members
may not be merged into a dynamic OpSelect index.
"""
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "tools"))
import run_air_corpus as corpus  # noqa: E402
import toolchain  # noqa: E402

PRELUDE = r'''target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx13.0.0"
'''

STRUCTURED_PHI_IR = PRELUDE + r'''
define void @structured_phi(i32 %c) {
entry:
  %S = alloca [4 x float], align 4
  %T = alloca [4 x float], align 4
  %sa = getelementptr inbounds [4 x float], ptr %S, i64 0, i64 1
  %ta = getelementptr inbounds [4 x float], ptr %T, i64 0, i64 2
  %sb = getelementptr inbounds [4 x float], ptr %S, i64 0, i64 3
  %sc = getelementptr inbounds [4 x float], ptr %S, i64 0, i64 0
  store float 1.000000e+00, ptr %sa, align 4
  store float 2.000000e+00, ptr %ta, align 4
  store float 4.000000e+00, ptr %sb, align 4
  switch i32 %c, label %merge [
    i32 0, label %case0
    i32 1, label %case1
  ]

case0:
  br label %merge

case1:
  %cond = icmp eq i32 %c, 1
  %sel = select i1 %cond, ptr %sa, ptr %sc
  br label %merge

merge:
  %p = phi ptr [ %sa, %case0 ], [ %sel, %case1 ], [ %sb, %entry ]
  store float 3.000000e+00, ptr %p, align 4
  ret void
}
'''

STRUCT_SELECT_IR = PRELUDE + r'''
%Pair = type { float, float }

define void @struct_select(i32 %c) {
entry:
  %S = alloca %Pair, align 4
  %T = alloca %Pair, align 4
  %ga = getelementptr inbounds %Pair, ptr %S, i64 0, i32 0
  %gb = getelementptr inbounds %Pair, ptr %T, i64 0, i32 1
  store float 1.000000e+00, ptr %ga, align 4
  store float 2.000000e+00, ptr %gb, align 4
  %cond = icmp eq i32 %c, 0
  %p = select i1 %cond, ptr %ga, ptr %gb
  store float 3.000000e+00, ptr %p, align 4
  ret void
}
'''

STRUCTURED_CROSS_ROOT_PHI_IR = STRUCTURED_PHI_IR.replace(
    "case0:\n  br label %merge",
    "case0:\n  %case_cond = icmp eq i32 %c, 0\n  %case_sel = select i1 %case_cond, ptr %sa, ptr %ta\n  br label %merge",
).replace("[ %sa, %case0 ]", "[ %case_sel, %case0 ]")

CASES = {
    "0000_cs_structured_phi_cs_abcdef0123456789": STRUCTURED_PHI_IR,
    "0000_cs_structured_cross_root_phi_cs_abcdef0123456789": STRUCTURED_CROSS_ROOT_PHI_IR,
    "0000_cs_struct_select_cs_abcdef0123456789": STRUCT_SELECT_IR,
}


def wrap_bitcode(bc: bytes) -> bytes:
    if bc[:4] == struct.pack("<I", 0x0B17C0DE):
        return bc
    return struct.pack("<IIIII", 0x0B17C0DE, 0, 20, len(bc), 0xFFFFFFFF) + bc


def main():
    llvm_as = toolchain.find().ndk_tool("llvm-as")
    if not llvm_as.exists():
        print(f"llvm-as not found ({llvm_as})", file=sys.stderr)
        return 2
    val = corpus.find_spirv_val()
    if not val:
        print("spirv-val not found; the contract requires validation, refusing to run half-blind", file=sys.stderr)
        return 2

    work = corpus.WORK / "local_ptr_phi_contract"
    in_dir = work / "in"
    out_dir = work / "out"
    in_dir.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)
    for old in in_dir.glob("*.air.bc"):
        old.unlink()
    for name, ir in CASES.items():
        ll = work / f"{name}.ll"
        bc = work / f"{name}.bc"
        ll.write_text(f'source_filename = "{name}"\n' + ir, encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"{name}.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))

    exe = corpus.build()
    res = subprocess.run([str(exe), str(in_dir), str(out_dir)], capture_output=True, text=True)
    if res.returncode != 0:
        print(f"corpus host exited {res.returncode}: {res.stderr[-400:]}", file=sys.stderr)
        return 1
    bad = []
    for name in CASES:
        line = next((x for x in res.stdout.splitlines() if x.startswith(name)), "")
        parts = line.split("\t")
        if len(parts) < 4 or parts[2] != "ok":
            reason = parts[3] if len(parts) >= 4 else "malformed corpus result"
            bad.append(f"{name}: translation failed: {reason}")
            continue
        spv = out_dir / f"{name}.spv"
        chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
        if chk.returncode != 0:
            bad.append(f"{name}: invalid SPIR-V: {(chk.stderr or chk.stdout).strip()}")
    if bad:
        for failure in bad:
            print(failure, file=sys.stderr)
        return 1
    print(f"local pointer phi contract: {len(CASES)} cases translate and validate")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
