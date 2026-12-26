#!/usr/bin/env python3
"""Runs of neighbouring words behind one bounds check in vertex functions (air_field_checks.hpp find(run), the launcher's
MACHLATOR_JOINED_READS=1), by their results.

A vertex function written here reads words of a buffer the way Metal's shader converter does where a game decodes its vertices
itself: each word behind its own comparison with the buffer's length and its own `select ptr, null`, the words one behind the
other from a place the vertex is told. It is translated twice, as it is by itself (every word its own check) and with runs
(MLR_CORPUS_AB=2048), and run as points nobody rasterises on Mesa's software driver inside WSL (spv_exec.c), a vertex a place:
inside the buffer, the last places before its end, those the end cuts, behind it, and numbers that wrap round to its start.
What lies around the buffer is not 0, so a read that gets out of it shows.

With its own checks a word reads as 0 when it lies behind the end. In a run all words do when the run's last one does: that is
the difference the switch makes, and the numbers expected here say so.

Also: a kernel with the same reads is translated word for word the same with the switch and without (vertex functions only), and
so is a vertex function none of whose words has a neighbour.

Needs gcc, libvulkan-dev and mesa-vulkan-drivers in WSL; without them the functions are only translated and validated.

    python tests/test_shaders/joined_reads_exec_test.py
"""
import os
import random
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

M32 = 0xFFFFFFFF
AT_ITEMS, AT_ASKED = 0x1030, 0x5050  # spv_exec.c: buffers 0 and 1; the results are buffer 3
RESULTS = 1024  # words of buffer 3
RUN = 4  # metal_shaders.hpp kJoinedRunWords
JOINED = 2048  # metal_shaders.hpp kTranslatorAbJoinedRuns
THERE = 500  # words of the buffer


def vertex(fields: list[int], in_bytes: bool, split: int | None, space: int) -> str:
    """Vertex `vid` reads the words `fields` from the place asked[2 + vid] (a word number, or bytes) and writes them to the results.

    `split`: the fields from that one on are read in another block."""
    body = ""
    for j, k in enumerate(fields):
        t = f"f{j}"
        if split is not None and j == split:
            body += "  %odd = icmp eq i32 %n, 123456\n  br i1 %odd, label %end, label %more\nmore:\n"
        index = f"%{t}i"
        if in_bytes:
            body += (f"  %{t}o = add i32 %n, {4 * k}\n" if k else "") + f"  %{t}i = lshr i32 {f'%{t}o' if k else '%n'}, 2\n"
        elif k:
            body += f"  %{t}i = add i32 %n, {k}\n"
        else:
            index = "%n"  # the first word has no sum
        body += f"""  %{t}w = lshr i32 %bytes, 2
  %{t}c = icmp ult i32 {index}, %{t}w
  %{t}p = select i1 %{t}c, ptr addrspace({space}) %items, ptr addrspace({space}) null
  %{t}x = zext i32 {index} to i64
  %{t}a = getelementptr i32, ptr addrspace({space}) %{t}p, i64 %{t}x
  %{t}v = load i32, ptr addrspace({space}) %{t}a, align 4
  %{t}q = add i64 %at, {j}
  %{t}r = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %{t}q
  store i32 %{t}v, ptr addrspace(1) %{t}r, align 4
"""
    return PRELUDE + f"""
define <4 x float> @v(i32 %vid, ptr addrspace({space}) %items, ptr addrspace(2) %asked, ptr addrspace(1) %out) {{
entry:
  %bytes = load i32, ptr addrspace(2) %asked, align 4
  %l6 = zext i32 %vid to i64
  %ln = add i64 %l6, 2
  %np = getelementptr inbounds i32, ptr addrspace(2) %asked, i64 %ln
  %n = load i32, ptr addrspace(2) %np, align 4
  %at = mul i64 %l6, {len(fields)}
{body}  br label %end
end:
  ret <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>
}}
!air.vertex = !{{!0}}
!0 = !{{ptr @v, !1, !2}}
!1 = !{{!10}}
!10 = !{{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}}
!2 = !{{!3, !4, !5, !6}}
!3 = !{{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}}
!4 = !{{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 {space}, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"items"}}
!5 = !{{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"asked"}}
!6 = !{{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}}
"""


def runs_of(fields: list[int], split: int | None) -> list[tuple[int, int] | None]:
    """For each field: (the first word of its run, the last one - the first), or None: a word by itself. As FieldChecks::find."""
    out: list[tuple[int, int] | None] = [None] * len(fields)
    for block in (0, 1):
        js = sorted((j for j in range(len(fields)) if (split is not None and j >= split) == bool(block)), key=lambda j: fields[j])
        i = 0
        while i < len(js):
            e = i
            while e + 1 < len(js) and fields[js[e + 1]] - fields[js[e]] <= 1 and fields[js[e + 1]] - fields[js[i]] < RUN:
                e += 1
            if fields[js[e]] != fields[js[i]]:
                for j in js[i:e + 1]:
                    out[j] = (fields[js[i]], fields[js[e]] - fields[js[i]])
            i = e + 1
    return out


def expected(fields, in_bytes, runs, n, there, data, joined):
    """What vertex `n` reads, and how many of its words are in the buffer but in a run that is not."""
    want, cut = [], 0
    for k, run in zip(fields, runs):
        word = ((n + 4 * k & M32) >> 2) if in_bytes else (n + k & M32)
        own = data[word] if word < there else 0
        if not joined or run is None:
            want.append(own)
            continue
        first, span = run
        if in_bytes:
            at = n + 4 * first & M32
            inside, at = at < (max(there, span) - span) << 2, at >> 2
        else:
            at = n + first & M32
            inside = at < max(there, span) - span
        want.append(data[at + k - first] if inside else 0)
        cut += own != 0 and not inside
    return want, cut


def main() -> int:
    tc = toolchain.find()
    llvm_as, val = tc.ndk_tool("llvm-as"), corpus.find_spirv_val()
    work = corpus.WORK / "joined_reads"
    in_dir = work / "in"
    in_dir.mkdir(parents=True, exist_ok=True)

    words = [0, 5, THERE - 6, THERE - 5, THERE - 4, THERE - 3, THERE - 2, THERE - 1, THERE, THERE + 1, M32, M32 - 1, M32 - 2, M32 - 3,
             1 << 30, 1 << 31]
    in_bytes = [0, 4, 6, 4 * (THERE - 5), 4 * (THERE - 4), 4 * (THERE - 4) + 3, 4 * (THERE - 3), 4 * (THERE - 1) + 1, 4 * THERE, M32, M32 - 3,
                M32 - 11, 1 << 31]
    cases = {  # name: (the fields' words, the place is in bytes, the block's cut, address space, places, words there)
        "four": ([0, 1, 2, 3], False, None, 1, words, THERE),
        "six": ([0, 1, 2, 3, 4, 5], False, None, 1, words, THERE),              # a run of four and one of two
        "gaps": ([0, 2, 3, 7, 8, 9, 10, 11, 12], False, None, 2, words, THERE),  # one alone, 2-3, 7-10, 11-12
        "any_order": ([3, 1, 2, 0], False, None, 1, words, THERE),
        "twice": ([1, 1, 2], False, None, 1, words, THERE),                      # a word read twice is still one word
        "two_blocks": ([0, 1, 2, 3], False, 2, 1, words, THERE),                 # 0-1 and 2-3: a run does not leave its block
        "bytes": ([0, 1, 2, 3], True, None, 1, in_bytes, THERE),
        "bytes_later": ([2, 3, 4], True, None, 2, in_bytes, THERE),
        "no_buffer": ([0, 1, 2], False, None, 1, words, 0),
        "no_neighbours": ([0, 2, 5], False, None, 1, words, THERE),              # and two blocks of one word each
        "one_a_block": ([0, 1], False, 1, 1, words, THERE),
    }
    alone = {"no_neighbours", "one_a_block"}
    for old in in_dir.glob("*"):
        old.unlink()
    for name, (fs, by, split, space, _, _) in cases.items():
        ll, bc = work / f"{name}.ll", work / f"{name}.bc"
        ll.write_text(vertex(fs, by, split, space), encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"0000_vs_{name}_vs_abcdef0123456789.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))
    # The same reads in a kernel: its words keep their own checks.
    ll, bc = work / "kernel.ll", work / "kernel.bc"
    ll.write_text(fields_test.kernel(fields_test.LIST, [0, 1, 2, 3], False, 1), encoding="utf-8")
    subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
    (in_dir / "0000_cs_kernel_cs_abcdef0123456789.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))

    bad, spv = 0, {}
    exe = corpus.build()
    for way, env in (("own", {}), ("runs", {"MLR_CORPUS_AB": str(JOINED)})):
        out = work / way
        out.mkdir(exist_ok=True)
        res = subprocess.run([str(exe), str(in_dir), str(out)], capture_output=True, text=True, env={**os.environ, **env})
        for name in [*cases, "kernel"]:
            stage = "cs" if name == "kernel" else "vs"
            p = out / f"0000_{stage}_{name}_{stage}_abcdef0123456789.spv"
            if f"{p.stem}.air.bc\t{stage}\tok" not in res.stdout:
                print(f"{name}, {way}: not translated: {res.stdout.strip()[:300]}")
                return 1
            if val:
                chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(p)], capture_output=True, text=True)
                if chk.returncode:
                    print(f"{name}, {way}: invalid SPIR-V: {(chk.stderr or chk.stdout).strip()}")
                    bad += 1
            spv[name, way] = p
    for name in [*cases, "kernel"]:
        same = spv[name, "own"].read_bytes() == spv[name, "runs"].read_bytes()
        if same != (name == "kernel" or name in alone):
            print(f"{name}: the switch {'changes nothing' if same else 'changes the module'}")
            bad += 1

    if not shutil.which("wsl"):
        print("no WSL here: translated and validated only")
        return 1 if bad else 0
    run = f"/tmp/machlator_spv_exec_runs_{zlib.crc32(str(HERE).encode()):08x}"  # one per tree
    r = fields_test.wsl(f"cc -O1 -DRESULT_WORDS={RESULTS} -o {run} '{fields_test.posix(HERE)}/spv_exec.c' -lvulkan")
    if r.returncode:
        print("no compiler with Vulkan in WSL: translated and validated only\n" + r.stderr[:300])
        return 1 if bad else 0
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    rnd, checked, cut = random.Random(11), 0, 0
    for name, (fs, by, split, _, places, there) in cases.items():
        memory = bytearray(struct.pack("<131072I", *(rnd.randrange(1, 1 << 32) for _ in range(131072))))
        data = struct.unpack_from(f"<{THERE + 64}I", memory, AT_ITEMS)
        struct.pack_into(f"<{2 + len(places)}I", memory, AT_ASKED, 4 * there + 2, len(places), *places)  # 2: bytes of no whole word
        image = work / f"{name}.mem"
        image.write_bytes(memory)
        runs = runs_of(fs, split)
        for way in ("own", "runs"):
            r = fields_test.wsl(f"{icd} {run} '{fields_test.posix(spv[name, way])}' base '{fields_test.posix(image)}' {len(places)}")
            if r.returncode:
                print(f"{name}, {way}: failed ({r.returncode}) {r.stderr[:300]}")
                bad += 1
                continue
            got = [int(line.split()[1], 16) for line in r.stdout.splitlines()]
            for i, n in enumerate(places):
                want, lost = expected(fs, by, runs, n, there, data, way == "runs")
                have = got[i * len(fs):(i + 1) * len(fs)]
                checked += len(want)
                cut += lost
                if want != have:
                    bad += 1
                    print(f"{name}, {way}, place {n:#x}: {[f'{v:08x}' for v in have]}\n   not {[f'{v:08x}' for v in want]}")
            if any(v != 0xABABABAB for v in got[len(places) * len(fs):]):
                bad += 1
                print(f"{name}, {way}: written past the results")
    print(f"runs of words: {checked} words read by vertex functions behind joined and own checks, {cut} of them in runs that are only "
          "partly there: " + ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
