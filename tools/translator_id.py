#!/usr/bin/env python3
"""The numbers of the shader translator, compiled into metal_shaders.cpp: the shader cache keeps them and drops what was made
by a translator with another one. One rule for tools/build_apk.py, linux/build_linux.py and android-app/CMakeLists.txt, which
runs this file:

    python3 tools/translator_id.py        AIR -> SPIR-V (MLR_TRANSLATOR_ID), 16 hex digits
    python3 tools/translator_id.py msl    Metal source -> AIR (MLR_MSL_TRANSLATOR_ID)
    python3 tools/translator_id.py mesh   the parts for mesh and object functions alone (MLR_MESH_TRANSLATOR_ID)

The first counts everything in runtime/graphics/metal but the metal_runtime* files, those of RUNTIME_ONLY and the compiler for
Metal source (msl_*): of that only the files the rest includes. When it changes, every shader is translated anew.

The second counts the msl_* files and all they are made of: what they include, however far down, and the .cpp files beside
those headers. A file both halves use is in both numbers. When only this one changes, the shaders of compiled libraries stay,
and what was made from source goes; when only the first does, what is known of the sources stays.

The mesh parts (files with "mesh" in their name, lines between "// MLR_MESH_BEGIN" and "// MLR_MESH_END" in the others) do not
count in the first number: they must not change what the other stages get, so a change there need not empty the shader cache
of games without mesh shaders. Their own number is in the cache keys of mesh and object functions.

Lines between "// MLR_ADDR_BEGIN" and "// MLR_ADDR_END" count nowhere: they act only with drivers whose buffers have high
addresses (AMD's RADV), and the cache entries made there carry a number raised by hand (kHighAddressForm in metal_shaders.hpp).

Lines between "// MLR_MENDS_BEGIN" and "// MLR_MENDS_END" count nowhere either: they act only on functions that came out as an
invalid module or read the wrong memory before, and leave every other one as it was, byte for byte. That has to be shown, not
believed: translate the shaders of several games with and without the change (tests/test_shaders/run_air_corpus.py) and compare.

Lines between "// MLR_STAGE_IN_BEGIN" and "// MLR_STAGE_IN_END" count nowhere either: they act only on kernels with [[stage_in]],
whose cache keys carry a number raised by hand (kStageInForm in metal_shaders.hpp).
"""

from __future__ import annotations

import hashlib
import re
import sys
from pathlib import Path

METAL = Path(__file__).resolve().parents[1] / "runtime" / "graphics" / "metal"
# Parts of the runtime without its name. Nothing they make is stored: how large draws are cut, and vertex functions rewritten
# for merged draws, anew in every run.
RUNTIME_ONLY = ("indexed_draw_split.hpp", "spirv_draw_merge.cpp", "spirv_draw_merge.hpp")


def split_marked(text: bytes, name: str, what: str) -> tuple[bytes, bytes]:
    """The lines outside and inside the marks "// <what>_BEGIN" and "// <what>_END" (the marks belong to the inside)."""
    begin, end = f"// {what}_BEGIN".encode(), f"// {what}_END".encode()
    out, marked, inside = [], [], False
    for line in text.splitlines(keepends=True):
        mark = line.strip()
        if mark in (begin, end) and inside == (mark == begin):
            raise ValueError(f"{name}: {what} marks do not pair")
        inside = inside or mark == begin
        (marked if inside else out).append(line)
        inside = inside and mark != end
    if inside:
        raise ValueError(f"{name}: {what}_BEGIN without an end")
    return b"".join(out), b"".join(marked)


def split_mesh(text: bytes, name: str) -> tuple[bytes, bytes]:
    """The lines outside and inside the MLR_MESH marks."""
    return split_marked(text, name, "MLR_MESH")


INCLUDE = re.compile(rb'^\s*#\s*include\s*"([^"]+)"', re.M)
# What the compiler for Metal source calls in a .cpp file that has not the name of the header it is declared in.
MSL_ALSO = ("air_layout.cpp",)


def sources() -> dict[str, bytes]:
    """The translator's files by name, line endings normalised, without the lines that count nowhere."""
    def counted(p: Path) -> bytes:
        text = p.read_bytes().replace(b"\r\n", b"\n")
        for mark in ("MLR_ADDR", "MLR_MENDS", "MLR_STAGE_IN"):
            text = split_marked(text, p.name, mark)[0]
        return text

    return {p.name: counted(p) for p in sorted(METAL.iterdir())
            if p.is_file() and p.suffix in (".cpp", ".hpp", ".inl", ".h") and not p.name.startswith("metal_runtime") and
            p.name not in RUNTIME_ONLY}


def includes(files: dict[str, bytes], name: str) -> set[str]:
    return {i for i in (m.decode() for m in INCLUDE.findall(files[name])) if i in files}


def msl_files(files: dict[str, bytes]) -> set[str]:
    """What the second number counts."""
    todo, seen = [n for n in files if n.startswith("msl_")] + list(MSL_ALSO), set()
    while todo:
        name = todo.pop()
        if name in seen:
            continue
        seen.add(name)
        todo += includes(files, name)
        if (beside := Path(name).stem + ".cpp") in files:
            todo.append(beside)
    return seen


def general_files(files: dict[str, bytes]) -> set[str]:
    """What the first number counts."""
    seen = {n for n in files if not n.startswith("msl_")}
    todo = list(seen)
    while todo:
        new = includes(files, todo.pop()) - seen
        seen |= new
        todo += new
    return seen


def translator_ids(files: dict[str, bytes] | None = None) -> tuple[str, str, str]:
    """(AIR -> SPIR-V, Metal source -> AIR, mesh parts), 16 hex digits each: SHA-256 of the files."""
    files = sources() if files is None else files
    of_general, of_msl = general_files(files), msl_files(files)
    h, s, m = hashlib.sha256(), hashlib.sha256(), hashlib.sha256()
    for name, text in files.items():
        general, mesh = (b"", text) if "mesh" in name else split_mesh(text, name)
        if "mesh" not in name and name in of_general:
            h.update(name.encode())
            h.update(general)
        if name in of_msl:
            s.update(name.encode())
            s.update(text)
        if mesh:
            m.update(name.encode())
            m.update(mesh)
    return h.hexdigest()[:16], s.hexdigest()[:16], m.hexdigest()[:16]


def translator_id() -> str:
    return translator_ids()[0]


def msl_translator_id() -> str:
    return translator_ids()[1]


def mesh_translator_id() -> str:
    return translator_ids()[2]


if __name__ == "__main__":
    which = {(): translator_id, ("msl",): msl_translator_id, ("mesh",): mesh_translator_id}
    print(which[tuple(sys.argv[1:])]())
