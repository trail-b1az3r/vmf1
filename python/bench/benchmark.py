#!/usr/bin/env python3
"""Benchmark ANCLE against Opus, AAC and FLAC on a folder of WAV files.

    python3 python/bench/benchmark.py --input bench_audio/ --out results/ [--peaq PATH_TO_peaq]

For every file and target bitrate it encodes, decodes, and measures: actual bitrate, encode and
decode time, peak memory of the ANCLE command-line tool, PEAQ ODG (ITU-R BS.1387, through
GstPEAQ, if available), SI-SDR, log-spectral distance and, for files whose name starts with
"speech", STOI. Results go to results.json and results.md. Nothing here is estimated: every
number comes from an actual encode/decode run.
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[2]
ANCLE = os.environ.get("ANCLE_BIN", str(ROOT / "ancle" / "build" / "ancle"))

MEMWRAP = ("import resource,subprocess,sys,time;t=time.time();r=subprocess.run(sys.argv[1:],capture_output=True);"
           "print(time.time()-t, resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss, r.returncode);"
           "sys.stderr.write(r.stderr.decode())")


def run_timed(cmd):
    p = subprocess.run([sys.executable, "-c", MEMWRAP, *cmd], capture_output=True, text=True)
    t, rss, rc = p.stdout.split()
    if int(rc) != 0:
        raise RuntimeError(f"{cmd[0]} failed: {p.stderr[-400:]}")
    return float(t), int(rss)  # seconds, KiB


def si_sdr(ref, est):
    ref = ref - ref.mean()
    est = est - est.mean()
    a = np.dot(est, ref) / (np.dot(ref, ref) + 1e-12)
    t = a * ref
    return 10 * np.log10((t @ t + 1e-12) / ((est - t) @ (est - t) + 1e-12))


def lsd(ref, est, n=2048):
    def spec(x):
        frames = np.lib.stride_tricks.sliding_window_view(x, n)[:: n // 2] * np.hanning(n)
        return np.abs(np.fft.rfft(frames, axis=1)) ** 2 + 1e-10
    a, b = spec(ref), spec(est)
    m = min(len(a), len(b))
    d = 10 * np.log10(a[:m]) - 10 * np.log10(b[:m])
    active = 10 * np.log10(a[:m].sum(1)) > 10 * np.log10(a[:m].sum(1)).max() - 60
    return float(np.sqrt((d[active] ** 2).mean(1)).mean())


def peaq(peaq_bin, ref, test):
    if not peaq_bin:
        return None
    env = dict(os.environ)
    p = subprocess.run([peaq_bin, "--advanced", ref, test], capture_output=True, text=True, env=env)
    for line in p.stdout.splitlines():
        if line.startswith("Objective Difference Grade"):
            v = float(line.split(":")[1])
            return None if np.isnan(v) else v
    return None


def metrics(ref_path, dec_path, peaq_bin, speech):
    x, sr = sf.read(ref_path, always_2d=True)
    y, sr2 = sf.read(dec_path, always_2d=True)
    if sr2 != sr:
        raise RuntimeError("sample rate changed")
    n = min(len(x), len(y))
    x, y = x[:n], y[:n, : x.shape[1]]
    out = {
        "si_sdr_db": float(np.mean([si_sdr(x[:, c], y[:, c]) for c in range(x.shape[1])])),
        "lsd_db": float(np.mean([lsd(x[:, c], y[:, c]) for c in range(x.shape[1])])),
        "peaq_odg": peaq(peaq_bin, ref_path, dec_path),
        "length_error_samples": int(len(sf.read(dec_path)[0]) - len(sf.read(ref_path)[0])),
    }
    if speech:
        from pystoi import stoi
        out["stoi"] = float(stoi(x.mean(1), y.mean(1), sr, extended=False))
    return out


def codec_run(codec, src, kbps, tmp, extra):
    info = sf.info(src)
    dec = os.path.join(tmp, "dec.wav")
    if codec == "ancle":
        enc = os.path.join(tmp, "x.ancl")
        te, mem_e = run_timed([ANCLE, "encode", src, enc, "-b", str(kbps), *extra])
        td, mem_d = run_timed([ANCLE, "decode", enc, dec, "--bits", "32"])
    elif codec == "opus":
        enc = os.path.join(tmp, "x.opus")
        te, mem_e = run_timed(["ffmpeg", "-v", "error", "-y", "-i", src, "-c:a", "libopus", "-b:a", f"{kbps}k", enc])
        td, mem_d = run_timed(["ffmpeg", "-v", "error", "-y", "-i", enc, "-ar", str(info.samplerate), "-c:a", "pcm_f32le", dec])
    elif codec == "aac":
        enc = os.path.join(tmp, "x.m4a")
        te, mem_e = run_timed(["ffmpeg", "-v", "error", "-y", "-i", src, "-c:a", "aac", "-b:a", f"{kbps}k", enc])
        td, mem_d = run_timed(["ffmpeg", "-v", "error", "-y", "-i", enc, "-c:a", "pcm_f32le", dec])
    elif codec == "flac":
        enc = os.path.join(tmp, "x.flac")
        te, mem_e = run_timed(["ffmpeg", "-v", "error", "-y", "-i", src, "-c:a", "flac", "-compression_level", "8", enc])
        td, mem_d = run_timed(["ffmpeg", "-v", "error", "-y", "-i", enc, "-c:a", "pcm_f32le", dec])
    else:
        raise ValueError(codec)
    dur = info.frames / info.samplerate
    return {"bytes": os.path.getsize(enc), "kbps": os.path.getsize(enc) * 8 / dur / 1000, "enc_s": te, "dec_s": td,
            "enc_x_realtime": dur / te, "dec_x_realtime": dur / td, "enc_peak_kib": mem_e, "dec_peak_kib": mem_d,
            "duration_s": dur}, dec


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--input", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--peaq", default=shutil.which("peaq"), help="GstPEAQ 'peaq' binary")
    ap.add_argument("--per-channel-kbps", default="32,48,64", help="targets per channel (stereo doubles them)")
    ap.add_argument("--codecs", default="ancle,opus,aac,flac")
    ap.add_argument("--ancle-args", default="", help="extra ancle encode options, e.g. '--entropy mix'")
    a = ap.parse_args()
    files = sorted(str(p) for p in Path(a.input).glob("*.wav"))
    os.makedirs(a.out, exist_ok=True)
    rows = []
    for f in files:
        info = sf.info(f)
        name = Path(f).stem
        for codec in a.codecs.split(","):
            targets = [0] if codec == "flac" else [int(k) * info.channels for k in a.per_channel_kbps.split(",")]
            for kb in targets:
                with tempfile.TemporaryDirectory() as tmp:
                    try:
                        r, dec = codec_run(codec, f, kb, tmp, a.ancle_args.split())
                        r.update(metrics(f, dec, a.peaq, name.startswith("speech")))
                    except Exception as ex:  # noqa: BLE001
                        r = {"error": str(ex)}
                r.update({"file": name, "codec": codec, "target_kbps": kb, "channels": info.channels,
                          "sample_rate": info.samplerate})
                rows.append(r)
                print(json.dumps(r), flush=True)
    Path(a.out, "results.json").write_text(json.dumps(rows, indent=1))
    # Markdown summary
    lines = ["| file | codec | target kbit/s | actual kbit/s | PEAQ ODG | SI-SDR dB | LSD dB | enc x RT | dec x RT |",
             "|---|---|---:|---:|---:|---:|---:|---:|---:|"]
    for r in rows:
        if "error" in r:
            lines.append(f"| {r['file']} | {r['codec']} | {r['target_kbps']} | error: {r['error'][:60]} | | | | | |")
            continue
        od = "n/a" if r["peaq_odg"] is None else f"{r['peaq_odg']:.2f}"
        lines.append(f"| {r['file']} | {r['codec']} | {r['target_kbps'] or 'lossless'} | {r['kbps']:.1f} | {od} | "
                     f"{r['si_sdr_db']:.1f} | {r['lsd_db']:.2f} | {r['enc_x_realtime']:.0f} | {r['dec_x_realtime']:.0f} |")
    Path(a.out, "results.md").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
