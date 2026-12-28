#!/usr/bin/env python3
"""What is different in single frames of a draw's inputs.

    python tools/draw_inputs_diff.py machlator_draw_inputs_f5699_white.txt [--frame N ...] [--all]

Reads a file of the runtime's draw input watch (metal_runtime_diag_draw_inputs.inl). For every watched draw it follows each word
of its buffers and each texture and sampler through the frames kept and reports, frame by frame,
  * the odd ones out: the same before and after, another value in this frame only;
  * the jumps: numbers that move every frame (a camera, a jitter) but lie far outside of all the other frames here;
  * bytes the game wrote after the draw was recorded and before the GPU was known to be done;
  * words the GPU's own copy of a block has otherwise than the CPU saw them (half of the frames have such copies);
  * textures made in the last few frames.
The frame the file was written for is marked. Without --frame only frames with something to say are printed.
"""
import argparse
import math
import struct
import sys

MOST = 40  # lines of one kind for one frame


def read(path):
    """-> (header, draws): draws as {frame, seq, nth, changed, what, blocks {where: (address, [words])}, bound {where: text},
    gpu {where: [words]}: None where its copy is the same}."""
    header, draws, history, known = "", [], {}, {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            kind, _, rest = line.rstrip("\n").partition(" ")
            if kind == "#":
                header = header or rest
            elif kind == "D":
                left, _, what = rest.partition(" | ")
                frame, seq, nth, changed = left.split(" ", 3)
                draws.append({"frame": int(frame), "seq": int(seq), "nth": int(nth), "changed": changed, "what": what,
                              "blocks": {}, "bound": {}, "gpu": {}})
            elif kind == "B" and draws:
                left, there, words = rest.partition(" :")
                where, address, _, *more = left.split(" ")
                words = [int(w, 16) for w in words.split()]
                if more:  # up to 0.6.40 every block had its words
                    words = known.setdefault(more[1], words) if there else known.get(more[1], [])
                    if more[0] == "same":
                        draws[-1]["gpu"][where] = None
                draws[-1]["blocks"][where] = (int(address, 16), words)
            elif kind == "G" and draws:
                where, _, words = rest.partition(" :")
                draws[-1]["gpu"][where] = [int(w, 16) for w in words.split()]
            elif kind in ("T", "S") and draws:
                where, _, text = rest.partition(" ")
                draws[-1]["bound"][where] = text
            elif kind == "H":
                image, _, text = rest.partition(" ")
                history.setdefault(image, []).append(text)
    return header, draws, history


MARKS = {"white": "seen white", "over": "no longer white", "probe": "the probed frame: its file has the pictures of the seven before it"}


def marked_frame(header):
    """-> (frame, what was seen in it) of "machlator draw inputs: white, frame 5699; 24 draws"."""
    why, _, rest = header.partition(": ")[2].partition(", frame ")
    word = rest.split(";")[0]
    return (int(word) if word.isdigit() else None), MARKS.get(why, why)


def number(word):
    v = struct.unpack("<f", struct.pack("<I", word))[0]
    return v if math.isfinite(v) and (v == 0 or 1e-12 < abs(v) < 1e12) else None


def shown(word):
    v = number(word)
    return f"{word:x}" if v is None else f"{word:x} ({v:.6g})"


def series(draws):
    """{(draw, field): {frame: value}}: words as int, addresses and bindings as text."""
    out = {}
    for d in draws:
        name = f"{d['what']} #{d['nth']}"
        for where, (_, words) in d["blocks"].items():
            for i, w in enumerate(words):
                out.setdefault((name, f"{where} byte {4 * i}"), {})[d["frame"]] = w
        for where, text in d["bound"].items():
            out.setdefault((name, where), {})[d["frame"]] = text
    return out


def findings(draws):
    odd, jumps = {}, {}
    for (name, field), values in series(draws).items():
        frames = sorted(values)
        if len(frames) < 3 or len(set(values.values())) == 1:
            continue
        for i, f in enumerate(frames):
            v = values[f]
            # A frame at the end of the list has only one side to compare with: two frames of it then.
            near = frames[i - 1:i] + frames[i + 1:i + 2] if 0 < i < len(frames) - 1 else (frames[1:3] if i == 0 else frames[-3:-1])
            sides = {values[n] for n in near}
            if len(sides) == 1 and v not in sides:
                odd.setdefault(f, []).append((name, field, next(iter(sides)), v))
        if not all(isinstance(v, int) for v in values.values()) or len(frames) < 6:
            continue
        numbers = {f: number(v) for f, v in values.items()}
        if None in numbers.values():
            continue
        for f in frames:
            others = [numbers[n] for n in frames if n != f]
            low, high = min(others), max(others)
            away = max(low - numbers[f], numbers[f] - high)
            if low != high and away > 4 * (high - low) and away > 1e-6:
                jumps.setdefault(f, []).append((name, field, low, high, numbers[f]))
    return odd, jumps


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("file")
    p.add_argument("--frame", type=int, action="append", help="only this frame (again for more)")
    p.add_argument("--all", action="store_true", help="every line, not the first %d of a kind" % MOST)
    a = p.parse_args()
    header, draws, history = read(a.file)
    if not draws:
        print("no draws in the file")
        return 1
    marked, seen = marked_frame(header)
    frames = sorted({d["frame"] for d in draws})
    print(header)
    print(f"{len(draws)} draws in frames {frames[0]} - {frames[-1]}")
    for name in sorted({f"{d['what']} #{d['nth']}" for d in draws}):
        there = [d for d in draws if f"{d['what']} #{d['nth']}" == name]
        print(f"  {name}: in {len(there)} frames, {len(there[-1]['blocks'])} buffers, {len(there[-1]['bound'])} textures and samplers")
    compared = [w for d in draws for w in d["gpu"].values()]
    print(f"  {len(compared)} blocks compared with the GPU's copy, {sum(w is not None for w in compared)} different")
    odd, jumps = findings(draws)
    most = sys.maxsize if a.all else MOST

    def tell(title, lines):
        if not lines:
            return
        print(f"  {title}: {len(lines)}")
        for line in lines[:most]:
            print("    " + line)
        if len(lines) > most:
            print(f"    ... {len(lines) - most} more (--all)")

    for f in frames:
        if a.frame and f not in a.frame:
            continue
        here = [d for d in draws if d["frame"] == f]
        changed = [f"{d['what']} #{d['nth']}: {d['changed']}" for d in here if d["changed"] not in ("-", "?")]
        read_other = []
        for d in here:
            for where, words in d["gpu"].items():
                for i, (cpu, gpu) in enumerate(zip(d["blocks"].get(where, (0, []))[1], words or [])):
                    if cpu != gpu:
                        read_other.append(f"#{d['nth']} {where} byte {4 * i}: the CPU saw {shown(cpu)}, the GPU read {shown(gpu)}")
        young = []
        for d in here:
            for where, text in d["bound"].items():
                parts = text.split(" ")
                if len(parts) >= 9 and parts[8].isdigit() and 0 < int(parts[8]) and f - int(parts[8]) <= 3:
                    young.append(f"#{d['nth']} {where} {text}")
                    young += [f"      {line}" for line in history.get(parts[7], [])]
        if not (a.frame or f == marked or f in odd or f in jumps or changed or read_other or young):
            continue
        print(f"\nframe {f}" + (f"   <- {seen}" if f == marked else ""))
        tell("another value in this frame only", [
            f"{n[n.rfind('#'):]} {field}: {o if isinstance(o, str) else shown(o)} -> {v if isinstance(v, str) else shown(v)}"
            for n, field, o, v in odd.get(f, [])])
        tell("far outside of the other frames", [f"{n[n.rfind('#'):]} {field}: {low:.6g} .. {high:.6g}, here {v:.6g}"
                                                 for n, field, low, high, v in jumps.get(f, [])])
        tell("written by the game after the draw was recorded", changed)
        tell("read by the GPU otherwise than the CPU saw it", read_other)
        tell("textures made in the last 3 frames", young)
    return 0


if __name__ == "__main__":
    sys.exit(main())
