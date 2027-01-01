"""runtime/x86/own_code/sort.c as x86-64 code: writes sort_code.inc beside it, which runtime/x86/guest.cpp includes.

    python tools/build_own_code.py [--check]

--check  only says whether the file is what the sources give
"""
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests" / "test_x86"))
from run_core_test import NDK  # noqa: E402

SOURCE = ROOT / "runtime" / "x86" / "own_code" / "sort.c"
FLAGS = ["--target=x86_64-unknown-linux-gnu", "-std=gnu11", "-Os", "-fPIC", "-fvisibility=hidden", "-ffreestanding", "-fno-builtin",
         "-fno-vectorize", "-fno-unroll-loops", "-fno-slp-vectorize", "-fno-jump-tables", "-fno-stack-protector", "-fno-asynchronous-unwind-tables",
         "-fno-omit-frame-pointer", "-mno-implicit-float", "-Wall", "-Werror"]


def make() -> str:
    with tempfile.TemporaryDirectory() as tmp:
        obj = pathlib.Path(tmp) / "sort.o"
        subprocess.run([str(NDK / "clang.exe"), *FLAGS, "-c", str(SOURCE), "-o", str(obj)], check=True)
        head = subprocess.run([str(NDK / "llvm-readelf.exe"), "-S", "-r", "-s", "-W", str(obj)], check=True, capture_output=True, text=True).stdout
        if re.search(r"R_X86_64", head) or re.search(r"\.rodata|\.data ", head):
            sys.exit("the code refers to something outside itself:\n" + head)
        code = pathlib.Path(tmp) / "sort.bin"
        subprocess.run([str(NDK / "llvm-objcopy.exe"), "-O", "binary", "--only-section=.text", str(obj), str(code)], check=True)
        data = code.read_bytes()
    at = {m[3]: (int(m[1], 16), int(m[2])) for m in re.finditer(r"([0-9a-f]{16}) +(\d+) FUNC +\w+ +\w+ +\d+ +(\w+)", head)}
    out = ["// made by tools/build_own_code.py of sort.c"]
    for name, (start, size) in sorted(at.items(), key=lambda x: x[1]):
        out.append(f"const uint8_t k{''.join(w.capitalize() for w in name.split('_'))}[] = {{")
        body = data[start:start + size]
        if body[:13] != bytes.fromhex("554889e5415741564155415453"):  # kFullFrame of guest.cpp
            sys.exit(f"{name} does not begin with a frame of rbp, r15, r14, r13, r12 and rbx")
        out += ["    " + " ".join(f"0x{b:02x}," for b in body[i:i + 20]) for i in range(0, size, 20)]
        out[-1] = out[-1][:-1] + "};"
    return "\n".join(out) + "\n"


def main() -> int:
    text, to = make(), SOURCE.with_name("sort_code.inc")
    if "--check" in sys.argv:
        same = to.exists() and to.read_text(encoding="utf-8") == text
        print("the same" if same else "DIFFERENT")
        return 0 if same else 1
    to.write_text(text, encoding="utf-8", newline="\r\n")
    print(f"{to.name}: {len(text)} characters, " + ", ".join(re.findall(r"uint8_t (\w+)", text)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
