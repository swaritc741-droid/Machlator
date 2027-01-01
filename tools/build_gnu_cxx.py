"""GNU's C++ library for programs of Intel Macs: /usr/lib/libstdc++.6.dylib, which macOS had until 10.14 and nearly every
game of 2010 - 2017 was built against (all Unity games of that time among them).

    python tools/build_gnu_cxx.py [--out DIR] [--check]

The library of the installed GCC (Linux on x86-64: the same machine code, the same C++ ABI, and it still carries the
strings and streams of GCC 4.2) is linked as one piece with runtime/x86/gnu_cxx, and the ELF file is written again as a
Mach-O library: its places, its references and its names are a table each in either format. What it needs of the C
library and of the C++ language's own support (exceptions, type information, operator new) stays with the runtime.
Result: android-app/src/main/assets/x86/libstdc++.6.dylib, committed; a build does not make it. On Windows it runs itself
in WSL. Licence: GPL-3.0 with the GCC Runtime Library Exception (THIRD_PARTY_NOTICES.md).
"""
import argparse
import hashlib
import pathlib
import re
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SOURCES = ROOT / "runtime" / "x86" / "gnu_cxx"
RESULT = ROOT / "android-app" / "src" / "main" / "assets" / "x86" / "libstdc++.6.dylib"

# The support of the language: the runtime's, so that an exception and its type are the same for everybody. Two things only
# GNU's compiler and library know are the library's own (gnu_side.c, streams.cpp).
LANGUAGE = re.compile(
    r"^(?!__cxa_call_terminate$|_ZT[ISV]N10__cxxabiv115__forced_unwind|_ZN10__cxxabiv115__forced_unwind)"
    r"(__cxa_|__gxx_|__dynamic_cast|_Unwind_|_Zn[wa]|_Zd[la]|_ZT[IS]P?K?[a-z]$|_ZT[ISV]N10__cxxabiv1|_ZNK?10__cxxabiv1"
    r"|_ZT[ISV]St(9exception|9bad_alloc|8bad_cast|10bad_typeid|9type_info|13bad_exception)$"
    r"|_ZNK?St(9exception|9bad_alloc|8bad_cast|10bad_typeid|9type_info|13bad_exception)"
    r"|_ZSt(9terminatev|10unexpectedv|13set_terminate|14set_unexpected|18uncaught_exception|19uncaught_exceptions"
    r"|15set_new_handler|15get_new_handler|13get_terminate|14get_unexpected|7nothrow)"
    r"|_ZN9__gnu_cxx(27__verbose|15__freeres|9__freeres))")
# what has another name there
OTHER_NAMES = {"stdin": "___stdinp", "stdout": "___stdoutp", "stderr": "___stderrp", "fseeko64": "_fseeko",
               "ftello64": "_ftello"}


def run(*cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, **kw)
    if r.returncode:
        sys.exit(f"{' '.join(str(c) for c in cmd[:4])} ...\n{r.stdout[-1500:]}{r.stderr[-4000:]}")
    return r.stdout


def link(out: pathlib.Path) -> pathlib.Path:
    out.mkdir(parents=True, exist_ok=True)
    flags = ["-O2", "-fPIC", "-fno-stack-protector", "-fcf-protection=none", "-ffunction-sections", "-fdata-sections", "-Wall",
             "-Werror", "-c"]
    streams, side = out / "streams.o", out / "gnu_side.o"
    run("g++", "-std=gnu++98", "-D_GLIBCXX_USE_CXX11_ABI=0", *flags, SOURCES / "streams.cpp", "-o", streams)
    run("gcc", "-std=gnu11", "-fno-builtin", *flags, SOURCES / "gnu_side.c", "-o", side)
    archive = run("g++", "-print-file-name=libstdc++.a").strip()
    shared = pathlib.Path(run("g++", "-print-file-name=libstdc++.so").strip()).resolve()
    # the names of GCC 4.2's library: those with the versions up to its own
    names = set()
    for line in run("objdump", "-T", shared).splitlines():
        m = re.search(r"\b(GLIBCXX_3\.4(?:\.[1-9])?|CXXABI_1\.3(?:\.1)?)\)?\s+(\S+)$", line)
        if m and not LANGUAGE.match(m[2]) and not m[2].startswith(("GLIBCXX", "CXXABI")):
            names.add(m[2])
    # the streams' own: an offset in a file is a long long there and a mutex a structure, which their names say
    wanted = set(names)
    for line in run("nm", "--defined-only", streams).splitlines():
        name = line.split()[-1]
        linux = re.sub(r"(seekoff|seekg|seekp)Ex", r"\1El", name).replace("P23_opaque_pthread_mutex_t", "P15pthread_mutex_t")
        if linux != name:
            wanted.discard(linux)
            wanted.add(name)
    abi = sorted({u for u in run("nm", "-u", archive, streams).split() if LANGUAGE.match(u)})
    (out / "abi.s").write_text("".join(f".globl {n}\n.type {n},@function\n{n}:\n" for n in abi) +
                               ".section .note.GNU-stack,\"\",@progbits\n")
    run("gcc", "-shared", "-nostdlib", "-o", out / "libabi.so", out / "abi.s")
    (out / "names.map").write_text("{ global:\n" + "".join(f"{n};\n" for n in sorted(wanted)) + "local: *; };\n")
    (out / "wanted.rsp").write_text("".join(f"-u {n}\n" for n in sorted(wanted)))
    elf = out / "libstdc++.so"
    # the first definition counts: ours stands in front of the archive
    run("ld", "-shared", "--gc-sections", "--allow-multiple-definition", "-Bsymbolic", f"--version-script={out / 'names.map'}", "--unresolved-symbols=ignore-all",
        "-z", "norelro", "-z", "noseparate-code", "-z", "max-page-size=0x4000", "-z", "now", "--hash-style=gnu", f"-Map={out / 'link.map'}", "-o", elf,
        f"@{out / 'wanted.rsp'}", streams, side, out / "libabi.so", archive, run("gcc", "-print-libgcc-file-name").strip())
    missing = sorted(wanted - {l.split()[-1].split("@")[0] for l in run("nm", "-D", "--defined-only", elf).splitlines()})
    if missing:
        print("not in the archive:", " ".join(missing))
    return elf


def uleb(v: int) -> bytes:
    b = bytearray()
    while True:
        b.append(v & 0x7F | (0x80 if v > 0x7F else 0))
        v >>= 7
        if not v:
            return bytes(b)


def sleb(v: int) -> bytes:
    b = bytearray()
    while True:
        low, v = v & 0x7F, v >> 7
        done = v == (-1 if low & 0x40 else 0)
        b.append(low | (0 if done else 0x80))
        if done:
            return bytes(b)


def pad(b: bytes, n: int) -> bytes:
    return bytes(b) + bytes(-len(b) % n)


def link_test(source: pathlib.Path, out: pathlib.Path) -> bytes:
    """A program's C++ source as a Mac library that names libstdc++.6.dylib."""
    out.mkdir(parents=True, exist_ok=True)
    elf = out / "test.so"
    run("g++", "-std=gnu++98", "-D_GLIBCXX_USE_CXX11_ABI=0", "-include", SOURCES / "sizes.h", "-O1", "-fPIC", "-fno-stack-protector",
        "-fcf-protection=none", "-U_FORTIFY_SOURCE", "-Wall", "-c", source, "-o", out / "test.o")
    run("ld", "-shared", "-Bsymbolic", "--unresolved-symbols=ignore-all", "-z", "norelro", "-z", "noseparate-code", "-z",
        "max-page-size=0x4000", "-z", "now", "-o", elf, out / "test.o", run("gcc", "-print-libgcc-file-name").strip())
    return as_macho(elf.read_bytes(), "@rpath/test.dylib")


def as_macho(elf: bytes, called: str = "/usr/lib/libstdc++.6.dylib") -> bytes:
    phoff, shoff = struct.unpack_from("<QQ", elf, 32)
    phnum, _, shnum, shstr = struct.unpack_from("<4H", elf, 56)
    heads = [struct.unpack_from("<IIQQQQQQ", elf, phoff + 56 * i) for i in range(phnum)]
    assert not any(h[0] == 7 for h in heads), "thread-local variables"
    loads = [h for h in heads if h[0] == 1]
    assert len(loads) == 2 and loads[0][3] == 0 and loads[0][1] == 5 and loads[1][1] == 6, "one segment of code, one of data"
    sections = [struct.unpack_from("<IIQQQQIIQQ", elf, shoff + 64 * i) for i in range(shnum)]

    def text(at: int, n: int) -> str:
        return elf[at + n:elf.index(b"\0", at + n)].decode()

    sec = {text(sections[shstr][4], h[0]): h for h in sections}
    syms = []
    for at in range(sec[".dynsym"][4], sec[".dynsym"][4] + sec[".dynsym"][5], 24):
        name, info, _, shndx, value, _ = struct.unpack_from("<IBBHQQ", elf, at)
        syms.append((text(sec[".dynstr"][4], name).split("@")[0], info >> 4, shndx, value))
    code, data = loads
    data_at, data_len, data_mem = data[3], data[5], data[6]
    image = bytearray(elf[data[2]:data[2] + data_len])
    page = 0x4000
    code_len = data_at & -page  # the data starts somewhere in its first page
    lead = data_at - code_len
    assert code[6] <= code_len

    # ---- references: a place in the data that moves with the library, or that takes the address of a name
    moved, bound = [], []
    for rel in (".rela.dyn", ".rela.plt"):
        if rel not in sec:
            continue
        for at in range(sec[rel][4], sec[rel][4] + sec[rel][5], 24):
            place, info, add = struct.unpack_from("<QQq", elf, at)
            kind = info & 0xFFFFFFFF
            name, _, shndx, value = syms[info >> 32]
            assert data_at <= place <= data_at + data_len - 8 and kind in (1, 6, 7, 8), (hex(place), kind)
            if kind == 8 or shndx:  # R_X86_64_RELATIVE, or a name of our own
                struct.pack_into("<Q", image, place - data_at, (0 if kind == 8 else value) + (add if kind in (1, 8) else 0))
                moved.append(place - code_len)
            else:
                bound.append((name, add if kind == 1 else 0, place - code_len))
    rebase = bytearray(b"\x11")  # pointers
    for place in sorted(moved):
        rebase += b"\x21" + uleb(place) + b"\x51"  # in segment 1 at, one
    rebase = pad(rebase + b"\0", 8)
    binds, last, needed = bytearray(b"\x51"), None, {}
    for name, add, place in sorted(bound):
        # 1: the C++ language's support, 2: the C library, 3: this library, for a program that uses it
        there = OTHER_NAMES.get(name, "_" + name.removeprefix("mac$"))
        needed[there] = lib = 1 if LANGUAGE.match(name) else 3 if name.startswith("_Z") else 2
        if (there, add) != last:
            binds += bytes([0x10 | lib, 0x40]) + there.encode() + b"\0\x60" + sleb(add)
            last = (there, add)
        binds += b"\x71" + uleb(place) + b"\x90"
    binds = pad(binds + b"\0", 8)

    # ---- names
    names, table = bytearray(b" \0"), bytearray()
    exported = sorted((n, v) for n, kind, shndx, v in syms if n and shndx and kind in (1, 2, 10))
    for name, value in exported:
        table += struct.pack("<IBBHQ", len(names), 0x0F, 1 if value < data_at else 4, 0, value)
        names += b"_" + name.encode() + b"\0"
    for name, lib in sorted(needed.items()):
        table += struct.pack("<IBBHQ", len(names), 0x01, 0, lib << 8, 0)
        names += name.encode() + b"\0"
    table, names = pad(table, 8), pad(names, 8)

    data_vm = (lead + data_mem + page - 1) & -page
    data_file = (lead + len(image) + page - 1) & -page
    edit_vm, edit_at = code_len + data_vm, code_len + data_file
    edit = rebase + binds + table + names

    def segment(name, vm, vmsize, off, size, prot, parts):
        s = b"".join(struct.pack("<16s16sQQIIIIIIII", n.encode(), name.encode(), a, z, o, al, 0, 0, fl, 0, 0, 0)
                     for n, a, z, o, al, fl in parts)
        return struct.pack("<II16sQQQQIIII", 0x19, 72 + len(s), name.encode(), vm, vmsize, off, size, prot, prot, len(parts), 0) + s

    def dylib(cmd, name, version):
        s = pad(name.encode() + b"\0", 8)
        return struct.pack("<6I", cmd, 24 + len(s), 24, 2, version, 0x10000) + s

    first = min(h[3] for n, h in sec.items() if n in (".plt", ".init", ".text", ".plt.got", ".plt.sec"))
    eh, init, const = sec[".eh_frame"], sec[".init_array"], sec[".rodata"]
    text_end = sec[".text"][3] + sec[".text"][5]
    symoff = edit_at + len(rebase) + len(binds)
    commands = [
        segment("__TEXT", 0, code_len, 0, code_len, 5, [
            ("__text", first, text_end - first, first, 4, 0x80000400),
            ("__const", const[3], const[5], const[3], 5, 0),
            ("__eh_frame", eh[3], eh[5], eh[3], 3, 0)]),
        segment("__DATA", code_len, data_vm, code_len, data_file, 3, [
            ("__data", data_at, len(image), data_at, 5, 0),
            ("__mod_init_func", init[3], init[5], init[3], 3, 9)]),
        segment("__LINKEDIT", edit_vm, (len(edit) + page - 1) & -page, edit_at, len(edit), 1, []),
        dylib(0xD, called, 0x68000),
        struct.pack("<12I", 0x80000022, 48, edit_at, len(rebase), edit_at + len(rebase), len(binds), 0, 0, 0, 0, 0, 0),
        struct.pack("<6I", 0x2, 24, symoff, len(exported) + len(needed), symoff + len(table), len(names)),
        struct.pack("<20I", 0xB, 80, 0, 0, 0, len(exported), len(exported), len(needed), *([0] * 12)),
        struct.pack("<II", 0x1B, 24) + hashlib.sha256(edit + image + elf[first:code[5]]).digest()[:16],
        struct.pack("<4I", 0x24, 16, 0xA0600, 0xA0600),
        dylib(0xC, "/usr/lib/libc++abi.dylib", 0x10000),
        dylib(0xC, "/usr/lib/libSystem.B.dylib", 0x10000),
    ]
    if 3 in needed.values():
        commands.append(dylib(0xC, "/usr/lib/libstdc++.6.dylib", 0x10000))
    head = struct.pack("<8I", 0xFEEDFACF, 0x1000007, 3, 6, len(commands), sum(map(len, commands)), 0x100085, 0) + b"".join(commands)
    assert len(head) <= first, "no room for the header"
    print(f"{len(exported)} names, {len(needed)} needed, {len(moved)} places moved, {len(bound)} bound, code {code_len >> 10} KiB")
    print("needed of the C library:", " ".join(n for n, lib in sorted(needed.items()) if lib == 2))
    return (head + bytes(first - len(head)) + elf[first:code[5]] + bytes(code_len - code[5]) +
            bytes(lead) + bytes(image) + bytes(data_file - lead - len(image)) + edit)


def main() -> int:
    if sys.platform == "win32":
        def there(p: str) -> str:
            return "/mnt/" + p[0].lower() + p[2:].replace("\\", "/")
        args = [a if a.startswith("--") else there(str(pathlib.Path(a).resolve())) for a in sys.argv[1:]]
        return subprocess.run(["wsl", "-e", "python3", there(str(pathlib.Path(__file__).resolve())), *args]).returncode
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=pathlib.Path, default=pathlib.Path.home() / ".cache" / "machlator_gnu_cxx")
    ap.add_argument("--check", action="store_true", help="only say whether the committed file is what these sources give")
    ap.add_argument("--test", nargs=2, type=pathlib.Path, metavar=("SOURCE", "LIBRARY"),
                    help="make a Mac library of a program's C++ source instead, for the tests")
    args = ap.parse_args()
    if args.test:
        args.test[1].write_bytes(link_test(args.test[0], args.out / "test"))
        return 0
    made = as_macho(link(args.out).read_bytes())
    if args.check:
        same = RESULT.exists() and RESULT.read_bytes() == made
        print("the same" if same else "DIFFERENT")
        return 0 if same else 1
    RESULT.parent.mkdir(parents=True, exist_ok=True)
    RESULT.write_bytes(made)
    print(f"{RESULT.relative_to(ROOT)}: {len(made)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
