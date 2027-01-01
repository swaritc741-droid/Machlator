#!/usr/bin/env python3
"""Fetch the external corpora the single-instruction tests need.

The data is not kept in this repository (it is large and belongs to other
projects); this script downloads it into a local folder:

    python tests/test_x86/fetch_test_data.py [--data DIR]

  DIR/               default: work/test_data (under the repo root)
    binit/           instructions.parquet, test_cases.parquet, test_results.parquet
                     from https://binit.wazab.in/data/ (the BiNit dataset)
    focaccia/        TUM-DSE/focaccia source (the symbolic oracle), always the same commit

`binit_export.py` turns the BiNit parquet into the line format that
`binit_harness` and `diff64` read; both can then be run with
`run_binit_test.py`.
"""
import argparse
import pathlib
import subprocess
import sys
import urllib.request

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]

BINIT = ("instructions", "test_cases", "test_results")
FOCACCIA = "https://codeload.github.com/TUM-DSE/focaccia/tar.gz/42764584d7cc8339d3777d25727a9d8f0ce20441"


def wget(url: str, out: pathlib.Path) -> None:
    out.parent.mkdir(parents=True, exist_ok=True)
    if out.exists() and out.stat().st_size > 0:
        print(f"have {out}")
        return
    print(f"get  {url} -> {out}")
    req = urllib.request.Request(url, headers={"User-Agent": "machlator-test-data"})
    part = out.with_name(out.name + ".part")  # a download that breaks off is not taken for the file
    with urllib.request.urlopen(req, timeout=300) as r, open(part, "wb") as f:
        while True:
            b = r.read(1 << 20)
            if not b:
                break
            f.write(b)
    part.replace(out)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default=str(ROOT / "work" / "test_data"))
    args = ap.parse_args()
    data = pathlib.Path(args.data)

    for name in BINIT:
        wget(f"https://binit.wazab.in/data/{name}.parquet", data / "binit" / f"{name}.parquet")

    fc = data / "focaccia"
    if not (fc / "src" / "focaccia").is_dir():
        tar = data / "focaccia.tar.gz"
        wget(FOCACCIA, tar)
        fc.mkdir(parents=True, exist_ok=True)
        subprocess.run(["tar", "xzf", str(tar), "-C", str(fc), "--strip-components=1"], check=True)
    print(f"test data in {data}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
