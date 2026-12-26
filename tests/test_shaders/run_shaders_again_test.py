#!/usr/bin/env python3
"""Builds shaders_again_test.cpp with the translator and runs it through WSL, under the thread and the address sanitizer. No GPU."""
import hashlib
import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
METAL = ROOT / "runtime" / "graphics" / "metal"
OUT = "/tmp/mlr_shaders_again_test_" + hashlib.sha1(str(ROOT).lower().encode()).hexdigest()[:8]
KINDS = {"tsan": "-O1 -fsanitize=thread", "asan": "-O1 -fsanitize=address,undefined"}


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    sources = sorted(METAL.glob("air_*.cpp")) + sorted(METAL.glob("msl_*.cpp")) + [
        METAL / "metal_shaders.cpp", METAL / "spirv_relaxed.cpp", METAL / "constexpr_sampler.cpp",
        ROOT / "tests" / "test_shaders" / "air_warn_stub.cpp", ROOT / "tests" / "test_shaders" / "shaders_again_test.cpp"]
    failed = 0
    for kind, flags in KINDS.items():
        out = f"{OUT}/{kind}"
        listed = "\n".join(wsl_path(p) for p in sources)
        script = (f"set -e\nrm -rf {out}\nmkdir -p {out}\ncat > {out}/list <<'END'\n{listed}\nEND\n"
                  f"xargs -P 3 -I@ sh -c 'g++ -std=c++20 {flags} -w -g1 -pthread -I{wsl_path(ROOT)}/runtime -c @ "
                  f"-o {out}/$(basename @).o' < {out}/list\n"
                  f"g++ {flags} -pthread {out}/*.o -o {out}/test\n{out}/test {out}/cache </dev/null\n")
        print(f"== {kind}", flush=True)
        failed += subprocess.run(["wsl", "-e", "bash", "-s"], input=script.encode()).returncode != 0
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
