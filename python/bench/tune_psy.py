"""Psychoacoustic tuning helper: PEAQ ODG of ANCLE at 64/96/128 kbit/s on a folder of WAV files.

The encoder reads tuning overrides from ANCLE_* environment variables (see `tune()` in
ancle/src/encoder.cpp: ANCLE_SU, ANCLE_SD, ANCLE_TO, ANCLE_NO, ANCLE_NFS, ANCLE_PE, ANCLE_TA,
ANCLE_TB, ANCLE_NFG, ANCLE_TILT, ANCLE_LFB, ANCLE_IBG). Each run encodes every file at a sweep of
VBR qualities, measures bitrate and PEAQ, and interpolates the ODG at 64, 96 and 128 kbit/s.

    python3 bench/tune_psy.py --input tune_audio/ --peaq /path/to/peaq ANCLE_TILT=1.0 ANCLE_TO=8
    python3 bench/tune_psy.py --input tune_audio/ --peaq /path/to/peaq --opus     # Opus reference

The shipped defaults were chosen with this script on six files (five 12 s music excerpts and an
ESC-50 mix). Those songs also appear in the benchmark set, so the benchmark's music results are
not independent of the tuning; see docs/BENCHMARKS.md.
"""
from __future__ import annotations

import argparse
import concurrent.futures as cf
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[2]


def peaq(peaq_bin, ref, test):
    r = subprocess.run([peaq_bin, "--advanced", ref, test], capture_output=True, text=True)
    for line in r.stdout.splitlines():
        if "Objective" in line:
            return float(line.split()[-1])
    return float("nan")


def ancle_point(exe, peaq_bin, f, q, env):
    d = tempfile.mkdtemp(prefix="ancle_tune_")
    try:
        e = dict(os.environ, **env)
        subprocess.run([exe, "encode", f, f"{d}/x.ancl", "-q", str(q)], env=e, capture_output=True, check=True)
        subprocess.run([exe, "decode", f"{d}/x.ancl", f"{d}/x.wav"], capture_output=True, check=True)
        info = sf.info(f)
        kbps = os.path.getsize(f"{d}/x.ancl") * 8 / (info.frames / info.samplerate) / 1000
        return kbps, peaq(peaq_bin, f, f"{d}/x.wav")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def opus_point(peaq_bin, f, kbps):
    d = tempfile.mkdtemp(prefix="opus_tune_")
    try:
        sr = sf.info(f).samplerate
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", f, "-c:a", "libopus", "-b:a", f"{kbps}k", f"{d}/o.opus"],
                       check=True)
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", f"{d}/o.opus", "-ar", str(sr), f"{d}/o.wav"], check=True)
        return peaq(peaq_bin, f, f"{d}/o.wav")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--input", required=True)
    ap.add_argument("--peaq", required=True)
    ap.add_argument("--ancle", default=str(ROOT / "ancle/build/ancle"))
    ap.add_argument("--opus", action="store_true", help="measure the Opus reference instead")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("overrides", nargs="*", help="ANCLE_X=value encoder tuning overrides")
    a = ap.parse_args()
    files = sorted(str(p) for p in Path(a.input).glob("*.wav"))
    targets = (64, 96, 128)
    rows = []
    if a.opus:
        for f in files:
            rows.append([opus_point(a.peaq, f, t) for t in targets])
    else:
        env = dict(o.split("=", 1) for o in a.overrides)
        qs = (-3, -1, 1, 3, 5, 7, 9, 11)
        with cf.ThreadPoolExecutor(a.jobs) as ex:
            futs = {(f, q): ex.submit(ancle_point, a.ancle, a.peaq, f, q, env) for f in files for q in qs}
            res = {k: v.result() for k, v in futs.items()}
        for f in files:
            pts = sorted(res[(f, q)] for q in qs)
            kb, od = np.array([p[0] for p in pts]), np.array([p[1] for p in pts])
            rows.append([float(np.interp(t, kb, od)) for t in targets])
    for f, r in zip(files, rows):
        print(f"  {Path(f).name[:28]:28s} " + " ".join(f"{x:6.2f}" for x in r))
    print("MEAN ODG @64/96/128 kbit/s:", " ".join(f"{x:6.2f}" for x in np.nanmean(rows, 0)))


if __name__ == "__main__":
    main()
