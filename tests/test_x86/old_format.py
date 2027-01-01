"""A Mach-O file as linkers made it before macOS 10.6: relocations and the indirect symbol table say what its pointers are,
where later ones have LC_DYLD_INFO. No linker of today writes it, so one of theirs is rewritten."""
import struct


def as_before_10_6(file: bytes) -> bytes:
    f = bytearray(file)
    ncmds, size = struct.unpack_from("<II", f, 16)
    commands, at = [], 32
    for _ in range(ncmds):
        n = struct.unpack_from("<I", f, at + 4)[0]
        commands.append(bytearray(f[at:at + n]))
        at += n
    kinds = [struct.unpack_from("<I", c)[0] for c in commands]
    segments = [struct.unpack_from("<16sQQQQII", c, 8) for c, k in zip(commands, kinds) if k == 0x19]
    info = struct.unpack_from("<10I", commands[kinds.index(0x80000022)], 8)
    symoff, nsyms, stroff, _ = struct.unpack_from("<4I", commands[kinds.index(2)], 8)
    number = {}
    for i in range(nsyms):
        strx, kind = struct.unpack_from("<IB", f, symoff + 16 * i)
        if not kind & 0xE0:  # not a debugger's
            number[bytes(f[stroff + strx:f.index(0, stroff + strx)])] = i

    def leb(at, signed=False):
        v = shift = 0
        while True:
            b = f[at]
            at += 1
            v |= (b & 0x7F) << shift
            shift += 7
            if not b & 0x80:
                return (v - (1 << shift) if signed and b & 0x40 else v), at

    moved, bound = set(), {}
    at, end = info[0], info[0] + info[1]
    place = 0
    while at < end:
        op, imm = f[at] & 0xF0, f[at] & 0x0F
        at += 1
        times, skip = 0, 0
        if op == 0x20:
            n, at = leb(at)
            place = segments[imm][1] + n
        elif op == 0x30:
            n, at = leb(at)
            place += n
        elif op == 0x40:
            place += 8 * imm
        elif op == 0x50:
            times = imm
        elif op == 0x60:
            times, at = leb(at)
        elif op == 0x70:
            times = 1
            skip, at = leb(at)
        elif op == 0x80:
            times, at = leb(at)
            skip, at = leb(at)
        for _ in range(times):
            moved.add(place)
            place += 8 + skip
    for start, length, lazy in ((info[2], info[3], False), (info[4], info[5], False), (info[6], info[7], True)):
        at, end, place, name, add = start, start + length, 0, b"", 0
        while at < end:
            op, imm = f[at] & 0xF0, f[at] & 0x0F
            at += 1
            times, skip = 0, 0
            if op == 0x40:
                z = f.index(0, at)
                name, at = bytes(f[at:z]), z + 1
            elif op == 0x60:
                add, at = leb(at, True)
            elif op == 0x70:
                n, at = leb(at)
                place = segments[imm][1] + n
            elif op == 0x20:
                _, at = leb(at)
            elif op == 0x80:
                n, at = leb(at)
                place = (place + n) & (1 << 64) - 1
            elif op == 0x90:
                times = 1
            elif op == 0xA0:
                times = 1
                skip, at = leb(at)
            elif op == 0xB0:
                times, skip = 1, 8 * imm
            elif op == 0xC0:
                times, at = leb(at)
                skip, at = leb(at)
            for _ in range(times):
                if not lazy:  # the indirect table has those
                    bound[place] = (name, add)
                place = (place + 8 + skip) & (1 << 64) - 1

    base = next(s[1] for s in segments if s[6] & 2)  # addresses count from the first segment that can be written
    relocations = [b"", b""]
    for place, (name, add) in sorted(bound.items()):
        s = next(s for s in segments if s[1] <= place < s[1] + s[2])
        struct.pack_into("<q", f, place - s[1] + s[3], add)
        relocations[0] += struct.pack("<iI", place - base, number[name] | 3 << 25 | 1 << 27)
    for place in sorted(moved - set(bound)):
        relocations[1] += struct.pack("<iI", place - base, 1 | 3 << 25)
    f += bytes(-len(f) % 8)
    external = len(f)
    f += relocations[0] + relocations[1]
    out = []
    for c, k in zip(commands, kinds):
        if k == 0x80000022:
            continue
        if k == 0xB:
            struct.pack_into("<4I", c, 72 - 8, external, len(relocations[0]) // 8, external + len(relocations[0]), len(relocations[1]) // 8)
        if k == 0x19 and c[8:24].rstrip(b"\0") == b"__LINKEDIT":
            length = len(f) - struct.unpack_from("<Q", c, 40)[0]
            struct.pack_into("<Q", c, 32, (length + 0x3FFF) & -0x4000)
            struct.pack_into("<Q", c, 48, length)
        out.append(bytes(c))
    joined = b"".join(out)
    struct.pack_into("<II", f, 16, len(out), len(joined))
    f[32:32 + size] = joined + bytes(size - len(joined))
    return bytes(f)
