"""ANLE benchmark: size and speed against FLAC, WavPack, TTA and ALAC (all through FFmpeg), a
bit-exactness check on every file, near-lossless levels, and robustness checks.

    python3 bench/anle_bench.py --input ~/data/bench --out results/anle

Every number comes from a run; nothing is estimated.
"""
from __future__ import annotations

import argparse
import json
import os
import random
import subprocess
import sys
import time
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[2]

OTHERS = {
    "flac -8": ["-c:a", "flac", "-compression_level", "8"],
    "flac -12": ["-c:a", "flac", "-compression_level", "12"],
    "wavpack -x": ["-c:a", "wavpack", "-compression_level", "8"],
    "tta": ["-c:a", "tta"],
    "alac": ["-c:a", "alac"],
}
EXT = {"flac -8": "flac", "flac -12": "flac", "wavpack -x": "wv", "tta": "tta", "alac": "m4a"}


def run(cmd):
    cmd = [str(c) for c in cmd]
    t = time.time()
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"{' '.join(map(str, cmd))}: {r.stderr.strip()[-300:]}")
    return time.time() - t, r.stderr


def pcm_equal(a, b):
    x, _ = sf.read(a, dtype="int32", always_2d=True)
    y, _ = sf.read(b, dtype="int32", always_2d=True)
    return x.shape == y.shape and np.array_equal(x, y)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--input", nargs="+", required=True, help="folders of WAV files")
    ap.add_argument("--out", required=True)
    ap.add_argument("--anle", default=str(ROOT / "anle/build/anle"))
    ap.add_argument("--levels", default="0,3,6,9")
    a = ap.parse_args()
    out = Path(a.out)
    work = out / "work"
    work.mkdir(parents=True, exist_ok=True)
    files = sorted(p for d in a.input for p in Path(d).glob("*.wav"))
    rows = []
    for f in files:
        info = sf.info(str(f))
        pcm_bytes = os.path.getsize(f)
        dur = info.frames / info.samplerate
        for lv in [int(x) for x in a.levels.split(",")]:
            enc = work / f"{f.stem}.l{lv}.anne"
            dec = work / f"{f.stem}.l{lv}.wav"
            te, log = run([a.anle, "encode", f, enc, "--level", lv])
            td, dlog = run([a.anle, "decode", enc, dec])
            x, _ = sf.read(str(f), dtype="int32", always_2d=True)
            y, _ = sf.read(str(dec), dtype="int32", always_2d=True)
            exact = x.shape == y.shape and np.array_equal(x, y)
            row = {"file": f.stem, "codec": f"anle level {lv}", "bytes": os.path.getsize(enc),
                   "pct_of_wav": 100 * os.path.getsize(enc) / pcm_bytes, "enc_x_rt": dur / te, "dec_x_rt": dur / td,
                   "bit_exact": exact, "hash_ok": "PCM hash matches" in dlog}
            if not exact and x.shape == y.shape:
                d = (x.astype(np.int64) - y.astype(np.int64)).astype(np.float64)
                row["max_abs_diff_lsb"] = int(np.max(np.abs(d)))
                row["snr_db"] = float(10 * np.log10(np.sum(x.astype(np.float64) ** 2) / max(np.sum(d ** 2), 1e-30)))
            rows.append(row)
        for name, args in OTHERS.items():
            enc = work / f"{f.stem}.{name.replace(' ', '')}.{EXT[name]}"
            dec = work / f"{f.stem}.{name.replace(' ', '')}.wav"
            try:
                te, _ = run(["ffmpeg", "-v", "error", "-y", "-i", f, *args, enc])
                codec = "pcm_s24le" if info.subtype == "PCM_24" else ("pcm_s32le" if info.subtype == "PCM_32" else "pcm_s16le")
                td, _ = run(["ffmpeg", "-v", "error", "-y", "-i", enc, "-c:a", codec, dec])
            except RuntimeError as e:
                rows.append({"file": f.stem, "codec": name, "error": str(e)})
                continue
            rows.append({"file": f.stem, "codec": name, "bytes": os.path.getsize(enc),
                         "pct_of_wav": 100 * os.path.getsize(enc) / pcm_bytes, "enc_x_rt": dur / te, "dec_x_rt": dur / td,
                         "bit_exact": pcm_equal(f, dec)})
        print(f"[anle_bench] {f.stem} done", flush=True)

    # Robustness on the first stereo file.
    rob = {}
    src = next((f for f in files if sf.info(str(f)).channels == 2), files[0])
    ref = work / "rob.anne"
    run([a.anle, "encode", src, ref])
    full = work / "rob_full.wav"
    run([a.anle, "decode", ref, full])
    fx, sr = sf.read(str(full), dtype="int32", always_2d=True)
    seeks = []
    for s in (0.5, 3.21, 7.0, 12.345):
        if s + 1 > len(fx) / sr:
            continue
        o = work / "rob_seek.wav"
        run([a.anle, "decode", ref, o, "--start", s, "--duration", 1])
        y, _ = sf.read(str(o), dtype="int32", always_2d=True)
        st = int(np.floor(s * sr + 0.5))
        seeks.append({"start_s": s, "identical": bool(np.array_equal(y, fx[st:st + len(y)])) and len(y) == sr})
    rob["seeking"] = seeks
    data = ref.read_bytes()
    trunc = []
    for frac in (0.1, 0.5, 0.9):
        t = work / "rob_trunc.anne"
        t.write_bytes(data[: int(len(data) * frac)])
        o = work / "rob_trunc.wav"
        r = subprocess.run([a.anle, "decode", str(t), str(o)], capture_output=True, text=True)
        y, _ = sf.read(str(o), dtype="int32", always_2d=True) if o.exists() else (np.zeros((0, 1)), 0)
        n = min(len(y), len(fx))
        trunc.append({"cut_at": frac, "crash": r.returncode < 0, "samples": len(y),
                      "decoded_prefix_matches": bool(n == 0 or np.array_equal(y[: n // 2], fx[: n // 2]))})
    rob["truncation"] = trunc
    flips = []
    for k in (1, 10, 100):
        d = bytearray(data)
        rng = random.Random(k)
        for _ in range(k):
            i = rng.randrange(60, len(d))
            d[i] ^= 1 << rng.randrange(8)
        t = work / "rob_flip.anne"
        t.write_bytes(bytes(d))
        o = work / "rob_flip.wav"
        r = subprocess.run([a.anle, "decode", str(t), str(o)], capture_output=True, text=True)
        y, _ = sf.read(str(o), dtype="int32", always_2d=True)
        flips.append({"flipped_bits": k, "crash": r.returncode < 0, "length_kept": len(y) == len(fx),
                      "reported": "DOES NOT MATCH" in r.stderr or "muted" in r.stderr,
                      "message": r.stderr.strip().splitlines()[-1][-160:]})
    rob["bit_errors"] = flips
    p = subprocess.run(f"ffmpeg -v error -i '{src}' -f wav - | '{a.anle}' encode - '{work}/rob_pipe.anne'",
                       shell=True, capture_output=True)
    rob["stdin_encode_identical"] = (work / "rob_pipe.anne").read_bytes() == data if p.returncode == 0 else False
    (out / "anle_results.json").write_text(json.dumps({"rows": rows, "robustness": rob}, indent=2))

    # Summary: total bytes per codec over the files every codec handled.
    codecs = sorted({r["codec"] for r in rows if "bytes" in r}, key=lambda c: (not c.startswith("anle"), c))
    ok_files = [f.stem for f in files if all(any(r["file"] == f.stem and r["codec"] == c and "bytes" in r for r in rows)
                                             for c in codecs)]
    wav_total = sum(os.path.getsize(f) for f in files if f.stem in ok_files)
    lines = ["| codec | total bytes | % of WAV | all files bit-exact | encode × real time (median) | decode × real time (median) |",
             "|---|---:|---:|---|---:|---:|"]
    for c in codecs:
        rs = [r for r in rows if r["codec"] == c and r["file"] in ok_files]
        tot = sum(r["bytes"] for r in rs)
        lines.append(f"| {c} | {tot:,} | {100 * tot / wav_total:.2f} | {'yes' if all(r['bit_exact'] for r in rs) else 'no'} | "
                     f"{np.median([r['enc_x_rt'] for r in rs]):.0f} | {np.median([r['dec_x_rt'] for r in rs]):.0f} |")
    (out / "anle_summary.md").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    print(json.dumps(rob, indent=1))


if __name__ == "__main__":
    main()
