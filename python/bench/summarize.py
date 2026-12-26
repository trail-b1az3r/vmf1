"""Summarise benchmark results.json files into the tables used in docs/BENCHMARKS.md.

Codecs do not land exactly on the requested bitrate (Opus VBR often overshoots, ANCLE undershoots
on sparse sound effects), so comparing rows with the same *target* is unfair. For each file and
codec this interpolates PEAQ ODG linearly in log-bitrate at common bitrates, using only bitrates
inside the measured range (no extrapolation), and reports codec-vs-codec differences there.

    python3 -m bench.summarize results/bench/results.json [more.json ...] --at 64,96,128
"""
from __future__ import annotations

import argparse
import json
import math
from collections import defaultdict


def interp(points, rate):
    pts = sorted(points)
    for (r0, q0), (r1, q1) in zip(pts, pts[1:]):
        if r0 <= rate <= r1:
            if r1 == r0:
                return q0
            t = (math.log(rate) - math.log(r0)) / (math.log(r1) - math.log(r0))
            return q0 + t * (q1 - q0)
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("results", nargs="+")
    ap.add_argument("--at", default="", help="kbit/s per stereo file (mono files use half), default: per file targets")
    ap.add_argument("--codecs", default="ancle,opus,aac")
    a = ap.parse_args()
    rows = []
    for p in a.results:
        rows += json.load(open(p))
    by = defaultdict(lambda: defaultdict(list))
    chans = {}
    for r in rows:
        if r.get("peaq_odg") is None or r["codec"] == "flac":
            continue
        by[r["file"]][r["codec"]].append((r["kbps"], r["peaq_odg"]))
        chans[r["file"]] = r["channels"]
    codecs = a.codecs.split(",")
    rates_stereo = [float(x) for x in a.at.split(",")] if a.at else None
    print("| file | kbit/s | " + " | ".join(f"{c} ODG" for c in codecs) + " |")
    print("|---|---:|" + "---:|" * len(codecs))
    diffs = defaultdict(list)
    for f in sorted(by):
        if rates_stereo:
            rates = [x if chans[f] >= 2 else x / 2 for x in rates_stereo]
        else:
            rates = sorted(r for r, _ in by[f][codecs[0]])
        for rate in rates:
            vals = {c: interp(by[f][c], rate) for c in codecs}
            cells = ["n/a" if v is None else f"{v:.2f}" for v in vals.values()]
            print(f"| {f} | {rate:.0f} | " + " | ".join(cells) + " |")
            for c in codecs[1:]:
                if vals[codecs[0]] is not None and vals[c] is not None:
                    diffs[c].append(vals[codecs[0]] - vals[c])
    print()
    for c, d in diffs.items():
        if d:
            better = sum(x > 0 for x in d)
            print(f"{codecs[0]} minus {c}: mean {sum(d) / len(d):+.2f} ODG over {len(d)} comparable points "
                  f"({better} where {codecs[0]} scores higher)")


if __name__ == "__main__":
    main()
