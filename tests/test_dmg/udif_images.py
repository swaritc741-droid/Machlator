#!/usr/bin/env python3
"""Disk images for the tests of the launcher's reader (tests/test_dmg), made with Python's own zlib and liblzma, so that
what the launcher unpacks was not packed by the library it unpacks with. No Mac is needed, and none was used: the layout
is that of hdiutil's images (a "koly" trailer, a property list, one "mish" chunk table per partition), and an LZMA chunk
(type 0x80000008, hdiutil's format ULMO) is an .xz stream.

  write_samples(folder)           small images for XzImageTest.kt: good ones with the bytes they must unpack to
                                  (<name>.dmg and <name>.raw), damaged ones (bad_<name>.dmg)
  repack(source, target)          a real image with its stored chunks packed again as LZMA

Usage: python tests/test_dmg/udif_images.py SOURCE.dmg TARGET.dmg
"""
import bz2
import concurrent.futures
import lzma
import os
import plistlib
import random
import struct
import sys
import zlib
from pathlib import Path

SECTOR = 512
ZERO, RAW, IGNORE, ADC, ZLIB, BZIP2, LZFSE, LZMA = 0, 1, 2, 0x80000004, 0x80000005, 0x80000006, 0x80000007, 0x80000008
COMMENT, END = 0x7FFFFFFE, 0xFFFFFFFF


def mish(first: int, sectors: int, chunks: list, crc: "int | None") -> bytes:
    """chunks: (type, first sector, sectors, offset in the image file, length there)."""
    head = struct.pack(">4sIQQQII24x", b"mish", 1, first, sectors, 0, 0x808, 0)
    check = struct.pack(">III124x", 2, 32, crc) if crc is not None else struct.pack(">II128x", 0, 0)
    rows = [struct.pack(">IIQQQQ", t, 0, s, n, o, l) for t, s, n, o, l in chunks]
    rows.append(struct.pack(">IIQQQQ", END, 0, sectors, 0, 0, 0))
    out = head + check + struct.pack(">I", len(rows)) + b"".join(rows)
    assert len(head + check) == 200
    return out


def finish(f, tables: list) -> None:
    """The property list and the trailer at the end of an image whose chunks are written; tables: (name, mish)."""
    data_end = f.tell()
    blkx = [{"Attributes": "0x0050", "CFName": n, "Data": m, "ID": str(i - 1), "Name": n} for i, (n, m) in enumerate(tables)]
    xml = plistlib.dumps({"resource-fork": {"blkx": blkx, "plst": []}})
    f.write(xml)
    koly = bytearray(512)
    struct.pack_into(">4sIIIQQQ", koly, 0, b"koly", 4, 512, 1, 0, 0, data_end)
    struct.pack_into(">II", koly, 56, 1, 1)
    struct.pack_into(">QQ", koly, 216, data_end, len(xml))
    f.write(koly)


def xz(data: bytes, preset: int = 1, check: int = lzma.CHECK_CRC32, **kw) -> bytes:
    return lzma.compress(data, format=lzma.FORMAT_XZ, check=check, preset=preset, **kw)


def write_image(path: Path, parts: list, crc: "int | None | str" = "right") -> bytes:
    """parts: (type, unpacked bytes, stored bytes). Returns the partition's unpacked bytes; "right": its true CRC-32
    (sectors of "ignore" chunks are not counted, as in hdiutil's images)."""
    chunks, raw, want = [], bytearray(), 0
    with open(path, "wb") as f:
        for kind, data, stored in parts:
            assert len(data) % SECTOR == 0
            chunks.append((kind, len(raw) // SECTOR, len(data) // SECTOR, f.tell(), len(stored)))
            f.write(stored)
            raw += data
            if kind != IGNORE:
                want = zlib.crc32(data, want)
        finish(f, [("disk image", mish(0, len(raw) // SECTOR, chunks, want if crc == "right" else crc))])
    return bytes(raw)


def write_samples(folder: Path) -> None:
    rnd = random.Random(20261214)
    words = [rnd.randbytes(rnd.randint(3, 40)) for _ in range(2000)]

    def text(size: int) -> bytes:
        out = bytearray()
        while len(out) < size:
            out += rnd.choice(words)
        return bytes(out[:size])

    mib = 1 << 20
    a, b, c, d, e, g = text(mib), text(mib), text(3 * mib), text(512), text(mib), text(mib)
    noise = rnd.randbytes(mib // 2)
    runs = b"".join(bytes([rnd.randrange(4)]) * rnd.choice((1, 3, 4, 5, 8, 254, 255, 256, 259, 260, 700)) for _ in range(20000))
    runs = runs[:len(runs) // SECTOR * SECTOR]
    lzma2 = {"id": lzma.FILTER_LZMA2, "preset": 6}
    arm = lzma.compress(e, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC64, filters=[{"id": lzma.FILTER_X86}, lzma2])
    good = [
        (LZMA, a, xz(a, 1)), (ZERO, bytes(mib), b""), (RAW, noise, noise), (LZMA, b, xz(b, 6, lzma.CHECK_CRC64)),
        (ZLIB, g, zlib.compress(g)), (IGNORE, bytes(mib), b""), (LZMA, c, xz(c, 9, lzma.CHECK_SHA256)),
        (LZMA, d, xz(d, 0, lzma.CHECK_NONE)), (LZMA, e, arm), (LZMA, noise, xz(noise)), (LZMA, bytes(2 * mib), xz(bytes(2 * mib))),
        (LZMA, a + b, xz(a) + xz(b)),
        # bzip2: blocks of every size, runs of equal bytes, bytes that do not pack, a single sector, two streams in one chunk.
        (BZIP2, a, bz2.compress(a)), (BZIP2, c, bz2.compress(c, 1)), (BZIP2, bytes(2 * mib), bz2.compress(bytes(2 * mib), 5)),
        (BZIP2, noise, bz2.compress(noise)), (BZIP2, d, bz2.compress(d)), (BZIP2, runs, bz2.compress(runs, 2)),
        (BZIP2, a + b, bz2.compress(a) + bz2.compress(b, 3)),
    ]
    (folder / "mixed.raw").write_bytes(write_image(folder / "mixed.dmg", good))
    (folder / "no_crc.raw").write_bytes(write_image(folder / "no_crc.dmg", good[:4], crc=None))

    packed = xz(a, 6)
    flipped = bytearray(packed)
    flipped[len(flipped) // 2] ^= 0x10
    unchecked = bytearray(xz(a, 6, lzma.CHECK_NONE))
    small = bz2.compress(a)
    spoilt = bytearray(small)
    spoilt[len(small) // 2] ^= 0x10
    for name, kind, data, stored in (
        ("cut_short", LZMA, a, packed[:len(packed) // 2]), ("flipped_bit", LZMA, a, bytes(flipped)),
        ("not_xz", LZMA, a, lzma.compress(a, format=lzma.FORMAT_ALONE)), ("too_little", LZMA, a, xz(a[:-SECTOR])),
        ("too_much", LZMA, a, xz(a + bytes(SECTOR))), ("no_end", LZMA, a, packed[:-12]),
        # A dictionary of 128 MiB asked for in the stream's header: refused, not tried.
        ("memory", LZMA, a, lzma.compress(a, format=lzma.FORMAT_XZ, filters=[{"id": lzma.FILTER_LZMA2, "preset": 0, "dict_size": 128 * mib}])),
        ("adc", ADC, a, a),
        ("bz_cut", BZIP2, a, small[:len(small) // 2]), ("bz_flipped", BZIP2, a, bytes(spoilt)), ("bz_not", BZIP2, a, packed),
        ("bz_little", BZIP2, a, bz2.compress(a[:-SECTOR])), ("bz_much", BZIP2, a, bz2.compress(a + bytes(SECTOR))),
        ("bz_sum", BZIP2, a, small[:-3] + bytes([small[-3] ^ 1]) + small[-2:]), ("bz_empty", BZIP2, a, bz2.compress(b"")),
    ):
        write_image(folder / f"bad_{name}.dmg", [(kind, data, stored)])
    write_image(folder / "crc_wrong.dmg", [(LZMA, a, bytes(unchecked))], crc=0x12345678)


def _repack_one(args):
    kind, length, data = args
    plain = data if kind == RAW else zlib.decompress(data)
    packed = xz(plain, 1)
    return (RAW, plain) if len(packed) >= len(plain) else (LZMA, packed)


def repack(source: Path, target: Path, workers: int = 4) -> None:
    """The largest partition's raw and zlib chunks as LZMA (what does not get smaller stays raw); the rest as it is."""
    size = source.stat().st_size
    with open(source, "rb") as src, open(target, "wb") as out, concurrent.futures.ProcessPoolExecutor(workers) as pool:
        src.seek(size - 512)
        koly = src.read(512)
        assert koly[:4] == b"koly"
        xml_at, xml_len = struct.unpack_from(">QQ", koly, 216)
        base = struct.unpack_from(">Q", koly, 24)[0]
        src.seek(xml_at)
        blkx = plistlib.loads(src.read(xml_len))["resource-fork"]["blkx"]
        largest = max(range(len(blkx)), key=lambda i: struct.unpack_from(">Q", blkx[i]["Data"], 16)[0])
        tables, counts = [], {}
        for i, part in enumerate(blkx):
            m = part["Data"]
            first, sectors, at = struct.unpack_from(">QQQ", m, 8)
            crc = struct.unpack_from(">I", m, 72)[0] if struct.unpack_from(">II", m, 64) == (2, 32) else None
            rows = [struct.unpack_from(">IIQQQQ", m, 204 + 40 * k) for k in range(struct.unpack_from(">I", m, 200)[0])]
            rows = [r for r in rows if r[0] not in (COMMENT, END)]
            chunks = []
            for start in range(0, len(rows), 256):
                group = rows[start:start + 256]
                jobs = []
                for t, _, _, _, o, l in group:
                    if t in (RAW, ZLIB, LZFSE, LZMA):
                        src.seek(base + at + o)
                        jobs.append((t, l, src.read(l)))
                again = i == largest and all(j[0] in (RAW, ZLIB) for j in jobs)
                results = iter(pool.map(_repack_one, jobs, chunksize=4) if again else [(t, d) for t, _, d in jobs])
                for t, _, s, n, _, _ in group:
                    if t in (RAW, ZLIB, LZFSE, LZMA):
                        t, data = next(results)
                        chunks.append((t, s, n, out.tell(), len(data)))
                        out.write(data)
                    else:
                        chunks.append((t, s, n, out.tell(), 0))
                    counts[t] = counts.get(t, 0) + 1
            tables.append((part.get("Name", ""), mish(first, sectors, chunks, crc)))
        finish(out, tables)
    print(f"{source.name}: {size >> 20} MiB -> {target.stat().st_size >> 20} MiB, chunks by type "
          f"{ {hex(k): v for k, v in sorted(counts.items())} }")


if __name__ == "__main__":
    repack(Path(sys.argv[1]), Path(sys.argv[2]), max(1, min(4, (os.cpu_count() or 2) // 2)))