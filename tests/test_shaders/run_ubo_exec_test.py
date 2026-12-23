#!/usr/bin/env python3
"""Runs one kernel translated in three ways of reading its constant buffers and compares the results.

By address, through uniform blocks bound at an address rounded down to 256 (Qualcomm), and through blocks bound at the
address itself (Mali, set_ubo_cbuffers_exact). The modules are written by tests/test_msl/run_msl_test.py, which runs first
when they are missing. Runs on Mesa's software driver inside WSL (gcc, libvulkan-dev, mesa-vulkan-drivers); says so and
passes when there is no WSL.

    python tests/test_shaders/run_ubo_exec_test.py
"""

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPV = ROOT / "work" / "msl_test" / "spv"
WAYS = ("base", "rounded", "exact")


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=80)


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    if not all((SPV / f"ubo_exec_{w}.spv").exists() for w in WAYS):
        subprocess.run([sys.executable, str(ROOT / "tests" / "test_msl" / "run_msl_test.py")], check=True)
    exe = "/tmp/machlator_spv_exec"
    r = wsl(f"cc -O1 -o {exe} '{posix(ROOT)}/tests/test_shaders/spv_exec.c' -lvulkan")
    if r.returncode:
        print(r.stderr)
        return 1
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    out = {}
    for w in WAYS:
        r = wsl(f"{icd} {exe} '{posix(SPV)}/ubo_exec_{w}.spv' {w}")
        if r.returncode:
            print(f"{w}: failed ({r.returncode})\n{r.stderr}")
            return 1
        out[w] = r.stdout.splitlines()
    bad = 0
    if sum(" abababab " in line for line in out["base"][:52]) or not all(" abababab " in line for line in out["base"][52:]):
        print("the kernel did not write its 13 results")
        bad += 1
    for w in WAYS[1:]:
        for a, b in zip(out["base"], out[w]):
            if a != b:
                bad += 1
                print(f"{w}: {b}   by address: {a}")
    print("\n".join(out["base"][:4]))
    print(f"{len(out['base'])} words in {len(WAYS)} ways: " + ("FAILED" if bad else "the same, PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
