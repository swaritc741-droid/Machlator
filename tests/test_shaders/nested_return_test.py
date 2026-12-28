#!/usr/bin/env python3
"""A return inside an if inside an if: every module must be valid (spirv-val), whatever way its blocks are laid out.

`if (a) { ...; if (b) return; } ...`: the arms of the inner if meet nowhere, and one of them goes on to the outer if's merge block. In
block order that is no structured exit, and Mesa's compiler refuses the module (Elden Ring through nxnative, 2026-12-26).
"""
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "tools"))
import run_air_corpus as corpus  # noqa: E402
import toolchain  # noqa: E402
from local_ptr_phi_contract_test import PRELUDE, wrap_bitcode  # noqa: E402

HEAD = PRELUDE + "define void @main0(i32 %c, i32 %d) {\nentry:\n  %S = alloca [4 x i32], align 4\n  %p = getelementptr inbounds [4 x i32], ptr %S, i64 0, i64 1\n"
A = "  %a = icmp eq i32 %c, 1\n"
B = "  %b = icmp eq i32 %d, 2\n"


def store(n):
    return f"  store i32 {n}, ptr %p, align 4\n"


CASES = {
    # if (a) { if (b) return; } rest
    "return_then": HEAD + A + "  br i1 %a, label %in, label %out\nin:\n" + B + "  br i1 %b, label %ret, label %go\nret:\n  ret void\ngo:\n" +
    store(1) + "  br label %out\nout:\n" + store(2) + "  ret void\n}\n",
    # if (a) { if (b) go on; else return; } rest
    "return_else": HEAD + A + "  br i1 %a, label %in, label %out\nin:\n" + B + "  br i1 %b, label %go, label %ret\ngo:\n" + store(1) +
    "  br label %out\nret:\n  ret void\nout:\n" + store(2) + "  ret void\n}\n",
    # the inner if branches to the outer merge itself
    "return_direct": HEAD + A + "  br i1 %a, label %in, label %out\nin:\n" + B + "  br i1 %b, label %ret, label %out\nret:\n" + store(1) +
    "  ret void\nout:\n" + store(2) + "  ret void\n}\n",
    # both arms of the inner if return: nothing leaves it for the outer merge
    "return_both": HEAD + A + "  br i1 %a, label %in, label %out\nin:\n" + B + "  br i1 %b, label %r1, label %r2\nr1:\n" + store(1) +
    "  ret void\nr2:\n" + store(3) + "  ret void\nout:\n" + store(2) + "  ret void\n}\n",
    # no outer if: the plain early return, which block order can say
    "return_flat": HEAD + B + "  br i1 %b, label %ret, label %go\nret:\n  ret void\ngo:\n" + store(1) + "  ret void\n}\n",
    # two levels of it, and a loop around the inner one
    "return_deep": HEAD + A + "  br i1 %a, label %in, label %out\nin:\n" + B + "  br i1 %b, label %in2, label %join\nin2:\n  %e = icmp ugt i32 %d, 7\n"
    "  br i1 %e, label %ret, label %go\nret:\n  ret void\ngo:\n" + store(1) + "  br label %join\njoin:\n" + store(4) + "  br label %out\nout:\n" +
    store(2) + "  ret void\n}\n",
    "return_in_loop": HEAD + A + "  br i1 %a, label %loop, label %out\nloop:\n  %i = phi i32 [ 0, %entry ], [ %n, %latch ]\n  %b = icmp eq i32 %i, %d\n"
    "  br i1 %b, label %ret, label %latch\nret:\n  ret void\nlatch:\n" + store(1) + "  %n = add i32 %i, 1\n  %m = icmp ult i32 %n, 9\n"
    "  br i1 %m, label %loop, label %out\nout:\n" + store(2) + "  ret void\n}\n",
}


def main():
    llvm_as = toolchain.find().ndk_tool("llvm-as")
    val = corpus.find_spirv_val()
    if not llvm_as.exists() or not val:
        print("llvm-as or spirv-val not found", file=sys.stderr)
        return 2
    work = corpus.WORK / "nested_return"
    in_dir, out_dir = work / "in", work / "out"
    in_dir.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)
    for old in [*in_dir.glob("*.air.bc"), *out_dir.glob("*.spv")]:
        old.unlink()
    names = {}
    for i, (case, ir) in enumerate(CASES.items()):
        name = names[case] = f"{i:04}_main0_cs_{i:016x}"
        ll, bc = work / f"{case}.ll", work / f"{case}.bc"
        ll.write_text(ir, encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"{name}.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))
    res = subprocess.run([str(corpus.build()), str(in_dir), str(out_dir)], capture_output=True, text=True)
    if res.returncode != 0:
        print(f"corpus host exited {res.returncode}: {res.stderr[-400:]}", file=sys.stderr)
        return 1
    failed = 0
    for case, name in names.items():
        line = next((x for x in res.stdout.splitlines() if x.startswith(name)), "")
        parts = line.split("\t")
        why = "" if len(parts) > 2 and parts[2] == "ok" else f"not translated: {line}"
        if not why:
            chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(out_dir / f"{name}.spv")], capture_output=True, text=True)
            why = "" if chk.returncode == 0 else (chk.stderr or chk.stdout).strip()
        print(f"{'ok  ' if not why else 'FAIL'} {case} {why}")
        failed += bool(why)
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
