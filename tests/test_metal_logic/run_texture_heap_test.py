#!/usr/bin/env python3
"""-[MTLTexture heap] must be the heap the texture was made from, with the same strong ownership as
-[MTLBuffer heap], including textures whose Vulkan memory the implementation could not place inside the heap.

The deviceful Metal runtime cannot be instantiated on a PC (it is the Android/Vulkan runtime), so this is a
focused source-wiring test of the three production files that together define that object lifetime. It fails on the
unfixed tree at its own assertions and is intentionally specific about retain/release balance.

    python3 tests/test_metal_logic/run_texture_heap_test.py
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CORE = ROOT / "runtime" / "graphics" / "metal" / "metal_runtime_core_objects.inl"
SETUP = ROOT / "runtime" / "graphics" / "metal" / "metal_runtime_setup_register.inl"
MEM = ROOT / "runtime" / "graphics" / "metal" / "metal_runtime_mem_resources.inl"

checks = 0
failed = 0


def check(ok: bool, what: str) -> None:
    global checks, failed
    checks += 1
    if not ok:
        failed += 1
        print(f"FAIL: {what}")


def function_body(text: str, signature: str) -> str:
    start = text.index(signature)
    open_at = text.index("{", start)
    depth = 0
    i = open_at
    state = "code"
    while i < len(text):
        c = text[i]
        n = text[i + 1] if i + 1 < len(text) else ""
        if state == "code":
            if c == "/" and n == "/":
                state = "line"
                i += 1
            elif c == "/" and n == "*":
                state = "block"
                i += 1
            elif c == '"':
                state = "string"
            elif c == "'":
                state = "char"
            elif c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                if depth == 0:
                    return text[start:i + 1]
        elif state == "line":
            if c == "\n":
                state = "code"
        elif state == "block":
            if c == "*" and n == "/":
                state = "code"
                i += 1
        elif state == "string":
            if c == "\\":
                i += 1
            elif c == '"':
                state = "code"
        elif state == "char":
            if c == "\\":
                i += 1
            elif c == "'":
                state = "code"
        i += 1
    raise ValueError(f"no closing brace for {signature}")


def main() -> int:
    core = CORE.read_text(encoding="utf-8")
    setup = SETUP.read_text(encoding="utf-8")
    mem = MEM.read_text(encoding="utf-8")

    tex_struct = core[core.index("struct MlrMTLTexture"):core.index("// Layout a texture rests", core.index("struct MlrMTLTexture"))]
    check(re.search(r"void\*\s+heap\s*=\s*nullptr\s*;", tex_struct) is not None,
          "MlrMTLTexture owns a heap pointer, as MlrMTLBuffer does")
    check("tex_hold_heap" in core and "tex_drop_heap" in core,
          "texture heap ownership has one retain helper and one release helper")
    if "tex_hold_heap" in core:
        hold_body = function_body(core, "void tex_hold_heap")
        check("if (t && t->heap)" in hold_body and hold_body.count("objc::retain_object") == 1,
              "tex_hold_heap retains a non-null heap exactly once")
    if "tex_drop_heap" in core:
        drop = function_body(core, "void tex_drop_heap")
        clear = drop.find("t->heap = nullptr")
        release = drop.find("objc::release_object")
        check(clear != -1 and release != -1 and clear < release and drop.count("objc::release_object") == 1,
              "tex_drop_heap clears the pointer before its one release")

    heap_method = re.search(r'objc::register_method\(g_cls_texture,\s*"heap"\s*,(.*?)\)\);', setup, re.S)
    check(heap_method is not None and "t->heap" in heap_method.group(1) and "return nullptr" not in heap_method.group(1),
          "-[MTLTexture heap] returns the texture's heap instead of nil")

    create = function_body(setup, "void* ExtraMetalTypes::heap_new_tex") if "void* ExtraMetalTypes::heap_new_tex" in setup \
        else function_body(setup, "static void* heap_new_tex")
    first_if = create.index("if (t) {")
    creation_head = create[first_if:first_if + 220]
    check(re.search(r"if \(t\) \{\s*t->heap\s*=\s*h\s*;\s*tex_hold_heap\(t\)\s*;", creation_head) is not None,
          "every texture made through an MTLHeap is associated with it before placement details are examined")
    assign = create.find("->heap = h")
    hold = create.find("tex_hold_heap", assign if assign != -1 else 0)
    check(assign != -1 and hold != -1 and assign < hold,
          "heap_new_tex retains the heap it stores")
    placement_condition = re.search(r"if\s*\([^)]*(?:is_fixed_tex|tbuf_backing)[^)]*\)\s*\{[^{}]*->heap\s*=\s*h", create, re.S)
    check(placement_condition is None,
          "a texture with memory outside the heap still answers the heap it was made from")

    dtor = function_body(mem, "void mtl_texture_dtor")
    check(dtor.count("tex_drop_heap(t)") == 1,
          "the texture destructor drops its heap reference exactly once")

    view = function_body(mem, "void* tex_new_view(MlrMTLTexture* t")
    twin = function_body(mem, "MlrMTLTexture* heap_twin_of")
    view_copy = view.find("*v = *t;")
    view_hold = view.find("tex_hold_heap(v);")
    check(view_copy != -1 and view_copy < view_hold < view_copy + 80,
          "a texture view retains the heap pointer it copies")
    twin_copy = twin.find("*t = *live;")
    twin_hold = twin.find("tex_hold_heap(t);")
    check(twin_copy != -1 and twin_copy < twin_hold < twin_copy + 80,
          "a heap twin retains the heap pointer it copies")

    print(f"texture heap: {checks} checks, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
