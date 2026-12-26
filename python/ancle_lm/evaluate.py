#!/usr/bin/env python3
"""Compare ANCLE's entropy coders on real files: ACM (adaptive context model, no neural network),
LM (ANCLE-LM only) and MIX (both). Quantisation is identical in all three, so the decoded audio is
the same and the size difference is exactly the coding gain of the model.

    python3 -m ancle_lm.evaluate --model M.anlm [-q 6 | -b 128] FILES...
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ANCLE = os.environ.get("ANCLE_BIN", str(Path(__file__).resolve().parents[2] / "ancle" / "build" / "ancle"))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--model", required=True)
    ap.add_argument("-q", "--quality", default="6")
    ap.add_argument("files", nargs="+")
    a = ap.parse_args()
    tot = {"acm": 0, "lm": 0, "mix": 0}
    print(f"{'file':40s} {'acm':>10s} {'lm':>10s} {'mix':>10s}  lm vs acm  mix vs acm")
    with tempfile.TemporaryDirectory() as tmp:
        for f in a.files:
            sizes = {}
            for m in ("acm", "lm", "mix"):
                out = os.path.join(tmp, m + ".ancl")
                cmd = [ANCLE, "encode", f, out, "-q", a.quality, "--entropy", m]
                if m != "acm":
                    cmd += ["--model", a.model]
                subprocess.run(cmd, check=True, capture_output=True)
                sizes[m] = os.path.getsize(out)
                tot[m] += sizes[m]
            print(f"{Path(f).name[:40]:40s} {sizes['acm']:10d} {sizes['lm']:10d} {sizes['mix']:10d}  "
                  f"{100 * (sizes['lm'] / sizes['acm'] - 1):+8.2f}%  {100 * (sizes['mix'] / sizes['acm'] - 1):+8.2f}%")
    print(f"{'TOTAL':40s} {tot['acm']:10d} {tot['lm']:10d} {tot['mix']:10d}  "
          f"{100 * (tot['lm'] / tot['acm'] - 1):+8.2f}%  {100 * (tot['mix'] / tot['acm'] - 1):+8.2f}%")


if __name__ == "__main__":
    sys.exit(main())
