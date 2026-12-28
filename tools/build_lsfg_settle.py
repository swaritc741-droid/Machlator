#!/usr/bin/env python3
"""Compiles the two passes that check LSFG's generated frame (runtime/third_party/lsfg/settle/*.comp, Machlator's own) into the
SPIR-V words libmlr_lsfg.so embeds: settle_ways.spv.inc and settle_draw.spv.inc next to them. Run it after a change and
commit the outputs.

    python tools/build_lsfg_settle.py            writes them
    python tools/build_lsfg_settle.py --check    fails when they are older than their sources
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

DIR = ROOT / "runtime" / "third_party" / "lsfg" / "settle"


def words(name: str, glslc: Path) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "a.spv"
        subprocess.run([str(glslc), "--target-env=vulkan1.1", "-O", f"{name}.comp", "-o", str(out)], cwd=DIR, check=True)
        data = out.read_bytes()
    w = [f"0x{int.from_bytes(data[i:i + 4], 'little'):08x}" for i in range(0, len(data), 4)]
    return "".join(",".join(w[i:i + 12]) + ",\n" for i in range(0, len(w), 12))


def main() -> int:
    glslc = toolchain.find().shader_tool("glslc")
    stale = []
    for name in ("settle_ways", "settle_draw"):
        path, text = DIR / f"{name}.spv.inc", words(name, glslc)
        if "--check" in sys.argv[1:]:
            if not path.exists() or path.read_text() != text:
                stale.append(path.name)
        else:
            path.write_bytes(text.encode())
            print(f"{path.relative_to(ROOT)}: {text.count('0x')} words")
    if stale:
        print("older than their sources: " + ", ".join(stale))
    return 1 if stale else 0


if __name__ == "__main__":
    sys.exit(main())
