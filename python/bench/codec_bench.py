#!/usr/bin/env python3
"""Codec benchmark: every ANCL and ANNE version against FLAC, ALAC, MP3, AAC, M4A, Ogg Vorbis and Opus.

    python3 python/bench/codec_bench.py SONG.flac [MORE FILES ...] --out bench-out/
    python3 python/bench/codec_bench.py SONG.flac --out q/ --start 60 --duration 30 --bitrates 128
    python3 python/bench/codec_bench.py SONG.flac --out s/ --spatial        # + 7.1.4 and ambisonic tests

Inputs are anything FFmpeg reads. Versions of ANCL and ANNE come from python/bench/codecs.toml:
each is built from a git tag or commit of this repository (cached in ~/.cache/vmf1-bench), so a
new version is one line there.

Lossless codecs (FLAC, ALAC, ANNE) run on the source at its own sample rate and bit depth and are
checked sample for sample. Lossy codecs (ANCL, MP3, AAC, M4A, Ogg, Opus) all get the same
reference: the source resampled with SoX's resampler to --lossy-rate (48 kHz by default, the rate
Opus and MP3 work at), and every decoded file is compared with that reference after lining it up.

Measured for every lossy run (nothing is estimated):
  * size, kbit/s, encode and decode speed
  * SNR, segmental SNR (median over 50 ms blocks with sound in them), largest and 99.9th
    percentile sample error, SNR up to 16 kHz and from 16 to 20 kHz
  * top end kept: highest frequency whose level stays within 20 dB of the original's, per frame
  * log-spectral distance
  * NMR: noise-to-mask ratio from an independent Johnston-style masking model (not ANCL's own),
    and the share of frames where some band's noise is over its mask by 1.5 dB or more
  * PEAQ ODG, if GstPEAQ's `peaq` is on PATH (or --peaq PATH)
  * delay and length change (how well the codec keeps the track's exact length)
NMR and PEAQ are models of hearing, not listening tests.
"""
from __future__ import annotations

import argparse
import datetime as _dt
import html
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
import tomllib
from pathlib import Path

import numpy as np
import soundfile as sf

sys.path.insert(0, str(Path(__file__).resolve().parent))
from band_error import band_errors  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
CACHE = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "vmf1-bench"
DEFAULT_BITRATES = "96,128,192,256,320"


# ----------------------------------------------------------------------------- helpers
def run(cmd, **kw):
    p = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, **kw)
    if p.returncode != 0:
        raise RuntimeError(f"{Path(str(cmd[0])).name} failed ({p.returncode}): {(p.stderr or p.stdout).strip()[-500:]}")
    return p


def timed(cmd):
    t = time.perf_counter()
    run(cmd)
    return time.perf_counter() - t


def probe(path):
    p = run(["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
             "stream=sample_rate,channels,bits_per_raw_sample,bits_per_sample,sample_fmt,codec_name,channel_layout",
             "-of", "json", path])
    s = json.loads(p.stdout)["streams"][0]
    bits = int(s.get("bits_per_raw_sample") or 0) or int(s.get("bits_per_sample") or 0)
    if s.get("sample_fmt", "").startswith(("flt", "dbl")):
        bits = 32 if bits == 0 else bits
    return {"rate": int(s["sample_rate"]), "channels": int(s["channels"]), "bits": bits or 16,
            "codec": s.get("codec_name"), "layout": s.get("channel_layout", "")}


def pcm_codec(bits, floating=False):
    if floating:
        return "pcm_f32le"
    return {8: "pcm_s16le", 16: "pcm_s16le", 24: "pcm_s24le"}.get(bits, "pcm_s32le")


def db(x, floor=-200.0):
    return float(max(10 * np.log10(max(float(x), 1e-30)), floor))


def git(*a):
    return run(["git", "-C", ROOT, *a]).stdout.strip()


# ----------------------------------------------------------------------------- ANCL / ANNE builds
def build_tool(kind, name, spec):
    """Return the path of the `ancle` (kind ancl) or `anle` (kind anne) binary for a version."""
    if "bin" in spec:
        b = Path(os.path.expanduser(spec["bin"]))
        if not b.exists():
            raise RuntimeError(f"{kind} {name}: {b} does not exist")
        return b
    sub, exe = ("ancle", "ancle") if kind == "ancl" else ("anle", "anle")
    ref = spec.get("ref", "worktree")
    flags = ["-G", "Ninja"] if shutil.which("ninja") else []
    flags += ["-DCMAKE_BUILD_TYPE=Release", "-DANCLE_BUILD_TESTS=OFF", "-DANCLE_VULKAN=OFF", "-DANLE_BUILD_TESTS=OFF"]
    if ref == "worktree":
        bdir = CACHE / "builds" / f"{kind}-worktree"
        src = ROOT / sub
    else:
        try:
            sha = git("rev-parse", "--verify", f"{ref}^{{commit}}")
        except RuntimeError:
            raise RuntimeError(f"{kind} {name}: git ref '{ref}' not found (git fetch --tags?)") from None
        bdir = CACHE / "builds" / f"{kind}-{sha[:12]}"
        src = bdir / "src" / sub
        if not (bdir / "build" / exe).exists():
            (bdir / "src").mkdir(parents=True, exist_ok=True)
            # anle uses ancle/src/tags.h, so both folders come along.
            arch = subprocess.run(["git", "-C", str(ROOT), "archive", sha, "ancle", "anle"], capture_output=True,
                                  check=True).stdout
            subprocess.run(["tar", "-x", "-C", str(bdir / "src")], input=arch, check=True)
    exe_path = bdir / "build" / exe
    if ref == "worktree" or not exe_path.exists():
        print(f"  building {kind} {name} ({ref}) ...", flush=True)
        run(["cmake", "-S", src, "-B", bdir / "build", *flags])
        run(["cmake", "--build", bdir / "build", "--parallel", "--target", exe if kind == "ancl" else "anle_cli"])
    if not exe_path.exists():
        raise RuntimeError(f"{kind} {name}: build produced no {exe}")
    return exe_path


# ----------------------------------------------------------------------------- codec runs
class Job:
    def __init__(self, codec, version, kbps, lossless, encode, decode, ext, max_ch=64, note="", max_kbps=None):
        self.codec, self.version, self.kbps, self.lossless = codec, version, kbps, lossless
        self.max_kbps = max_kbps  # for a stereo pair; scaled with the channel count
        self.encode, self.decode, self.ext, self.max_ch, self.note = encode, decode, ext, max_ch, note

    @property
    def label(self):
        return self.codec + (f" {self.version}" if self.version else "")


def ffmpeg_jobs(cfg, bitrates):
    jobs = []
    for name, c in cfg.get("ffmpeg", {}).items():
        args = list(c.get("args", []))
        fmt = ["-f", c["format"]] if "format" in c else []
        rate = ["-ar", str(c["rate"])] if "rate" in c else []
        maxch = c.get("max_channels", 8)

        def enc(src, out, kb, c=c, args=args, fmt=fmt, rate=rate, ch=None, layout="", name=name):
            extra = []
            if name == "opus" and ch and ch > 2:
                # Ambisonics use Opus channel mapping family 2; other layouts beyond 5.1/7.1 need 255.
                extra = ["-mapping_family", "2" if layout.startswith("ambisonic") else ("1" if ch <= 8 and not layout else "255")]
            b = ["-b:a", f"{kb}k"] if kb else []
            return ["ffmpeg", "-v", "error", "-y", "-i", src, "-map", "0:a:0", "-map_metadata", "-1",
                    "-c:a", c["codec"], *b, *args, *extra, *rate, *fmt, out]

        def dec(inp, out, rate_out, bits, floating):
            return ["ffmpeg", "-v", "error", "-y", "-i", inp, "-map", "0:a:0", "-ar", str(rate_out),
                    "-c:a", pcm_codec(bits, floating), out]

        if c.get("bitrate"):
            for kb in bitrates:
                jobs.append(Job(name, "", kb, False, enc, dec, c["ext"], maxch, max_kbps=c.get("max_kbps")))
        else:
            jobs.append(Job(name, "", 0, True, enc, dec, c["ext"], maxch))
    return jobs


_TOOLS = {}
_HELP = {}


def has_option(tool, opt):
    """Whether a version's CLI lists an option (older versions lack e.g. --ambisonic; they then
    code ambisonic input as ordinary speaker channels, and the report says so)."""
    if tool not in _HELP:
        p = subprocess.run([str(tool), "--help"], capture_output=True, text=True)
        _HELP[tool] = p.stdout + p.stderr
    return opt in _HELP[tool]


def native_jobs(cfg, bitrates, pick):
    jobs = []
    for kind in ("ancl", "ancls", "anne"):
        for ver, spec in cfg.get(kind, {}).items():
            if pick.get(kind) is not None and ver not in pick[kind]:
                continue
            args = [str(a) for a in spec.get("args", [])]
            def tool(kind=kind, ver=ver, spec=spec):
                if (kind, ver) not in _TOOLS:
                    _TOOLS[(kind, ver)] = build_tool("ancl" if kind == "ancls" else kind, ver, spec)
                return _TOOLS[(kind, ver)]

            if kind == "ancls":
                # ANCLS (studio) is VBR with an error bound, so it runs once at the size it comes out.
                def enc(src, out, kb, tool=tool, args=args, ch=None, layout=""):
                    amb = ["--ambisonic"] if layout.startswith("ambisonic") else []
                    return [tool(), "encode", src, out, "--studio", "--no-tags", *amb, *args]

                def dec(inp, out, rate_out, bits, floating, tool=tool):
                    return [tool(), "decode", inp, out, "--bits", "32"]
                jobs.append(Job("ancls", ver, 0, False, enc, dec, "ancls", note="studio"))
                continue

            if kind == "ancl":
                def enc(src, out, kb, tool=tool, args=args, ch=None, layout=""):
                    amb = ["--ambisonic"] if layout.startswith("ambisonic") and has_option(tool(), "--ambisonic") else []
                    return [tool(), "encode", src, out, "-b", str(kb), "--no-tags", *amb, *args]

                def dec(inp, out, rate_out, bits, floating, tool=tool):
                    return [tool(), "decode", inp, out, "--bits", "32"]
                for kb in bitrates:
                    jobs.append(Job("ancl", ver, kb, False, enc, dec, "ancl"))
            else:
                def enc(src, out, kb, tool=tool, args=args, ch=None, layout=""):
                    return [tool(), "encode", src, out, "--no-tags", *args]

                def dec(inp, out, rate_out, bits, floating, tool=tool):
                    return [tool(), "decode", inp, out, "--no-tags"]
                near = any(a == "--level" for a in args)
                jobs.append(Job("anne", ver, 0, not near, enc, dec, "anne",
                                note="nearly lossless" if near else ""))
    return jobs


# ----------------------------------------------------------------------------- measurements
def load(path, dtype="float32"):
    x, sr = sf.read(str(path), always_2d=True, dtype=dtype)
    return x, sr


def find_lag(x, y, sr, maxlag=16384):
    n = len(x)
    seg = min(1 << 20, n)
    start = max(0, min(n - seg, int(0.25 * n)))
    a = x[start:start + seg].mean(1).astype(np.float64)
    m = min(seg, len(y) - start)
    if m < 4096:
        return 0, 0.0
    b = y[start:start + m].mean(1).astype(np.float64)
    L = 1 << int(np.ceil(np.log2(seg + m)))
    c = np.fft.irfft(np.fft.rfft(b, L) * np.conj(np.fft.rfft(a, L)), L)
    c = np.concatenate([c[-maxlag:], c[:maxlag + 1]])
    k = int(np.argmax(c))
    den = np.sqrt((a * a).sum() * (b * b).sum()) + 1e-30
    return k - maxlag, float(c[k] / den)


def align(x, y, lag):
    """Return x and y cut to the part where y[i + lag] lines up with x[i]."""
    if lag > 0:
        y = y[lag:]
    elif lag < 0:
        x = x[-lag:]
    n = min(len(x), len(y))
    return x[:n], y[:n, :x.shape[1]]


# Johnston-style masking model, kept independent of ANCL's own psychoacoustic model.
def _bark(f):
    return 13.0 * np.arctan(0.00076 * f) + 3.5 * np.arctan((f / 7500.0) ** 2)


def _ath_db(f):
    f = np.maximum(f, 20.0) / 1000.0
    return np.minimum(3.64 * f ** -0.8 - 6.5 * np.exp(-0.6 * (f - 3.3) ** 2) + 1e-3 * f ** 4, 96.0)


class MaskModel:
    def __init__(self, sr, n=2048):
        self.n, self.hop = n, n // 2
        self.win = np.hanning(n)
        self.freqs = np.fft.rfftfreq(n, 1 / sr)
        z = _bark(self.freqs)
        top = min(sr / 2, 20000.0)
        nb = int(np.ceil(_bark(top) * 2))          # half-Bark bands up to 20 kHz
        self.band = np.minimum((z * 2).astype(int), nb)  # bins above 20 kHz fall in band nb (ignored)
        self.nb = nb
        centers = (np.arange(nb) + 0.5) / 2
        dz = centers[:, None] - centers[None, :]   # maskee - masker
        sfdb = 15.81 + 7.5 * (dz + 0.474) - 17.5 * np.sqrt(1 + (dz + 0.474) ** 2)
        self.spread = 10 ** (sfdb / 10)             # [maskee, masker]
        self.centers = centers
        # Full-scale sine = 96 dB SPL. Window gain: a full-scale sine gives (sum(win)/2)^2 in its bin.
        ref = (self.win.sum() / 2) ** 2
        ath = ref * 10 ** ((_ath_db(self.freqs) - 96.0) / 10)
        self.ath = np.array([ath[self.band == b].min() if np.any(self.band == b) else 1e30 for b in range(nb)])
        self.width = np.array([max(1, int((self.band == b).sum())) for b in range(nb)])

    def frames(self, x):
        fr = np.lib.stride_tricks.sliding_window_view(x, self.n)[:: self.hop]
        return np.abs(np.fft.rfft(fr * self.win, axis=1)) ** 2

    def bands(self, P):
        out = np.zeros((P.shape[0], self.nb + 1))
        for b in range(self.nb + 1):
            sel = self.band == b
            if sel.any():
                out[:, b] = P[:, sel].sum(1)
        return out[:, : self.nb]

    def nmr(self, x, e):
        """x, e: 1-D reference and error. Returns per-frame mean NMR (linear) and max band NMR (dB),
        with silent frames removed."""
        PX, PE = self.frames(x), self.frames(e)
        EX, EE = self.bands(PX), self.bands(PE)
        # tonality from spectral flatness per band
        logp = np.log10(PX + 1e-20)
        ton = np.zeros_like(EX)
        for b in range(self.nb):
            sel = self.band == b
            if sel.sum() < 2:
                ton[:, b] = 1.0
                continue
            gm = logp[:, sel].mean(1)
            am = np.log10(PX[:, sel].mean(1) + 1e-20)
            sfm = 10 * (gm - am)
            ton[:, b] = np.clip(sfm / -60.0, 0, 1)
        spread = EX @ self.spread.T
        off = ton * (14.5 + self.centers[None, :]) + (1 - ton) * 5.5
        thr = np.maximum(spread * 10 ** (-off / 10), self.ath[None, :])
        r = EE / thr
        active = 10 * np.log10(EX.sum(1) + 1e-30) > 10 * np.log10(EX.sum(1).max() + 1e-30) - 50
        return r.mean(1)[active], 10 * np.log10(r.max(1)[active] + 1e-30)


def spectral(x, y, sr, n=8192):
    """Top end kept per frame, LSD, SNR below 16 kHz and 16-20 kHz, long-term spectra."""
    hop = n // 2
    win = np.hanning(n)
    freqs = np.fft.rfftfreq(n, 1 / sr)
    edges = 20.0 * 2 ** (np.arange(0, 200) / 12)
    edges = edges[edges <= sr / 2]
    bidx = np.digitize(freqs, edges) - 1
    nbands = len(edges) - 1
    keep, lsd_v = [], []
    lt_x = np.zeros(len(freqs)); lt_y = np.zeros(len(freqs)); lt_e = np.zeros(len(freqs))
    lo16, hi = freqs <= 16000, (freqs > 16000) & (freqs <= 20000)
    acc = np.zeros(4)
    nfr = 0
    for c in range(x.shape[1]):
        for s0 in range(0, len(x) - n, hop * 64):
            xs = x[s0:s0 + hop * 64 + n, c].astype(np.float64)
            ys = y[s0:s0 + hop * 64 + n, c].astype(np.float64)
            if len(xs) < n:
                break
            fx = np.lib.stride_tricks.sliding_window_view(xs, n)[::hop] * win
            fy = np.lib.stride_tricks.sliding_window_view(ys, n)[::hop] * win
            X = np.fft.rfft(fx, axis=1); Y = np.fft.rfft(fy, axis=1)
            PX, PY, PE = np.abs(X) ** 2, np.abs(Y) ** 2, np.abs(Y - X) ** 2
            lt_x += PX.sum(0); lt_y += PY.sum(0); lt_e += PE.sum(0); nfr += len(PX)
            acc += [PX[:, lo16].sum(), PE[:, lo16].sum(), PX[:, hi].sum(), PE[:, hi].sum()]
            tot = PX.sum(1)
            act = 10 * np.log10(tot + 1e-30) > 10 * np.log10(tot.max() + 1e-30) - 50
            BX = np.zeros((len(PX), nbands)); BY = np.zeros((len(PX), nbands))
            for b in range(nbands):
                sel = bidx == b
                if sel.any():
                    BX[:, b] = PX[:, sel].mean(1); BY[:, b] = PY[:, sel].mean(1)
            peak = BX.max(1, keepdims=True)
            audible = BX > peak * 1e-6                       # within 60 dB of the frame's loudest band
            ok = audible & (BY >= BX * 0.01)                 # coded level within 20 dB of the original
            lost = audible & ~ok
            for i in np.where(act)[0]:
                bands_ok = np.where(ok[i])[0]
                if len(bands_ok) == 0:
                    continue
                # highest band before the first run of 3 lost bands above 1 kHz
                top = edges[bands_ok.max() + 1]
                lost_idx = np.where(lost[i] & (edges[1:] > 1000))[0]
                for j in lost_idx:
                    if lost[i, j:j + 3].all() or j + 1 >= nbands:
                        top = edges[j]
                        break
                keep.append(min(top, sr / 2))
            d = 10 * np.log10(PX[act] + 1e-10) - 10 * np.log10(PY[act] + 1e-10)
            lsd_v.extend(np.sqrt((d ** 2).mean(1)).tolist())
    keep = np.array(keep) if keep else np.array([0.0])
    return {
        "top_end_khz_median": float(np.median(keep) / 1000), "top_end_khz_p5": float(np.percentile(keep, 5) / 1000),
        "lsd_db": float(np.mean(lsd_v)) if lsd_v else None,
        "snr_le16k_db": db(acc[0] / max(acc[1], 1e-30)),
        "snr_16_20k_db": db(acc[2] / max(acc[3], 1e-30)) if acc[2] > 0 else None,
    }, (freqs, lt_x / max(nfr, 1), lt_y / max(nfr, 1), lt_e / max(nfr, 1))


def lossy_metrics(ref, dec, sr, peaq_bin, ref_path, tmp):
    x, _ = load(ref)
    y, sr2 = load(dec)
    if sr2 != sr:
        raise RuntimeError(f"decoded at {sr2} Hz, expected {sr}")
    lag, corr = find_lag(x, y, sr)
    out = {"delay_samples": lag, "length_change_samples": int(len(y) - len(x) - lag), "alignment_corr": round(corr, 4)}
    x, y = align(x, y, lag)
    e = y.astype(np.float64) - x
    sx, se = float((x.astype(np.float64) ** 2).sum()), float((e * e).sum())
    out["snr_db"] = db(sx / max(se, 1e-30))
    ae = np.abs(e)
    out["max_err_dbfs"] = round(20 * np.log10(max(float(ae.max()), 1e-10)), 2)
    out["p999_err_dbfs"] = round(20 * np.log10(max(float(np.percentile(ae, 99.9)), 1e-10)), 2)
    out["peak_dbfs"] = round(20 * np.log10(max(float(np.abs(y).max()), 1e-10)), 2)
    out["clipped_samples"] = int((np.abs(y) >= 1.0).sum())
    blk = int(0.05 * sr)
    nb = len(x) // blk
    if nb > 0:
        xs = (x[: nb * blk].astype(np.float64) ** 2).reshape(nb, blk, -1).sum((1, 2))
        es = (e[: nb * blk] ** 2).reshape(nb, blk, -1).sum((1, 2))
        act = xs > blk * x.shape[1] * 1e-6
        seg = np.clip(10 * np.log10((xs[act] + 1e-30) / (es[act] + 1e-30)), -10, 80)
        out["seg_snr_db"] = float(np.median(seg)) if len(seg) else None
        out["seg_snr_p5_db"] = float(np.percentile(seg, 5)) if len(seg) else None
    sp, lt = spectral(x, y, sr)
    out.update(sp)
    # Relative error of the top band (ANCLS promises at most 1.01 % from 20.6 to 24 kHz, and 8.1 %
    # above 24 kHz at 96 kHz): whole file, and the worst 1-second stretch.
    bands = [(20600.0, min(24000.0, sr / 2))] + ([(24000.0, sr / 2)] if sr > 48000 else [])
    be = band_errors(x.astype(np.float64), y.astype(np.float64), sr, bands)
    out["err_20k6_24k_pct"] = be[0]["pct_whole"]
    out["err_20k6_24k_worst_pct"] = be[0]["pct_worst_1s"]
    if len(be) > 1:
        out["err_above_24k_pct"] = be[1]["pct_whole"]
        out["err_above_24k_worst_pct"] = be[1]["pct_worst_1s"]
    mm = MaskModel(sr)
    ratios, maxes = [], []
    for c in range(x.shape[1]):
        r, m = mm.nmr(x[:, c].astype(np.float64), e[:, c])
        ratios.append(r); maxes.append(m)
    r = np.concatenate(ratios); m = np.concatenate(maxes)
    out["nmr_db"] = db(r.mean()) if len(r) else None
    out["nmr_disturbed_pct"] = float((m >= 1.5).mean() * 100) if len(m) else None
    out["peaq_odg"] = None
    if peaq_bin:
        if sr != 48000:
            out["peaq_note"] = "PEAQ needs 48 kHz"
        else:
            decw = os.path.join(tmp, "aligned.wav")
            sf.write(decw, y, sr, subtype="FLOAT")
            refw = os.path.join(tmp, "ref_aligned.wav")
            sf.write(refw, x, sr, subtype="FLOAT")
            p = subprocess.run([peaq_bin, "--advanced", refw, decw], capture_output=True, text=True)
            for line in p.stdout.splitlines():
                if line.startswith("Objective Difference Grade"):
                    v = float(line.split(":")[1])
                    out["peaq_odg"] = None if np.isnan(v) else v
    return out, lt


def lossless_metrics(ref, dec):
    x, _ = load(ref, "int32")
    y, _ = load(dec, "int32")
    out = {"length_change_samples": int(len(y) - len(x))}
    n = min(len(x), len(y))
    if y.shape[1] != x.shape[1]:
        out["bit_exact"] = False
        out["note"] = f"{y.shape[1]} channels back, {x.shape[1]} sent"
        return out
    d = np.abs(x[:n].astype(np.int64) - y[:n].astype(np.int64))
    out["bit_exact"] = bool(len(x) == len(y) and not d.any())
    out["differing_samples"] = int((d > 0).sum())
    out["max_err_dbfs"] = round(20 * np.log10(max(float(d.max()) / 2 ** 31, 1e-12)), 2) if d.any() else None
    return out


# ----------------------------------------------------------------------------- spatial test material
def make_spatial(stereo_wav, out_dir, sr):
    """Build a 7.1.4 bed (12 channels) and a first-order ambisonic (AmbiX, 4 channel) signal from a
    stereo file, so multichannel coding can be measured without a real multichannel recording.
    These are test signals (delays and filters of the stereo mix), not real upmixes."""
    x, _ = load(stereo_wav)
    if x.shape[1] == 1:
        x = np.repeat(x, 2, 1)
    L, R = x[:, 0].astype(np.float64), x[:, 1].astype(np.float64)
    M, S = 0.5 * (L + R), 0.5 * (L - R)

    def delay(v, ms):
        k = int(sr * ms / 1000)
        return np.concatenate([np.zeros(k), v[: len(v) - k]])

    def onepole(v, fc, high=False):
        a = np.exp(-2 * np.pi * fc / sr)
        from scipy.signal import lfilter  # noqa: PLC0415
        lp = lfilter([1 - a], [1, -a], v)
        return v - lp if high else lp

    lfe = onepole(onepole(M, 120), 120)
    ch = [L, R, 0.7 * M, lfe,                                   # FL FR FC LFE
          onepole(delay(S, 12), 200, True) + 0.3 * delay(L, 15),  # BL
          onepole(delay(-S, 13), 200, True) + 0.3 * delay(R, 16),  # BR
          0.5 * delay(L, 6), 0.5 * delay(R, 7),                 # SL SR
          0.35 * onepole(delay(L, 3), 2000, True), 0.35 * onepole(delay(R, 3), 2000, True),  # TFL TFR
          0.25 * onepole(delay(S, 20), 1500, True), 0.25 * onepole(delay(-S, 21), 1500, True)]  # TBL TBR
    bed = np.stack(ch, 1)
    bed *= 0.95 / max(np.abs(bed).max(), 1e-9)
    p1 = out_dir / "spatial_7.1.4.wav"
    # WAVE_FORMAT_EXTENSIBLE mask for 7.1.4: FL FR FC LFE BL BR SL SR TFL TFR TBL TBR
    mask = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x200 | 0x400 | 0x1000 | 0x4000 | 0x8000 | 0x20000
    write_wav24(p1, bed, sr, mask)
    # FOA: sources at +-30 degrees plus a diffuse part from S.
    az = np.deg2rad(30)
    W = (L + R) * 0.7071 * 0.5
    Y = (L - R) * np.sin(az) * 0.5
    Z = 0.15 * onepole(delay(S, 9), 300, True)
    X = (L + R) * np.cos(az) * 0.5
    foa = np.stack([W, Y, Z, X], 1)  # ACN order, SN3D
    foa *= 0.95 / max(np.abs(foa).max(), 1e-9)
    p2 = out_dir / "spatial_foa_ambix.wav"
    write_wav24(p2, foa, sr, 0)
    return [(p1, {"layout": "7.1.4", "mask": mask}), (p2, {"layout": "ambisonic-1", "mask": 0})]


def write_wav24(path, x, sr, mask):
    """24-bit WAVE_FORMAT_EXTENSIBLE writer with an explicit channel mask (0 = no speaker
    positions, as for ambisonics). soundfile writes no mask for 12 channels."""
    import struct  # noqa: PLC0415
    n, ch = x.shape
    q = np.clip(np.round(x * 8388607.0), -8388608, 8388607).astype("<i4")
    pcm = q.view(np.uint8).reshape(n, ch, 4)[:, :, :3].tobytes()
    guid = bytes.fromhex("0100000000001000800000aa00389b71")  # KSDATAFORMAT_SUBTYPE_PCM
    fmt = struct.pack("<HHIIHHHHI", 0xFFFE, ch, sr, sr * ch * 3, ch * 3, 24, 22, 24, mask) + guid
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 4 + 8 + len(fmt) + 8 + len(pcm)) + b"WAVE")
        f.write(b"fmt " + struct.pack("<I", len(fmt)) + fmt)
        f.write(b"data" + struct.pack("<I", len(pcm)) + pcm)


# ----------------------------------------------------------------------------- main
def prepare(src, work, lossy_rate, start, duration):
    info = probe(src)
    cut = []
    if start:
        cut += ["-ss", str(start)]
    if duration:
        cut += ["-t", str(duration)]
    native = work / "ref_native.wav"
    bits = info["bits"] if info["bits"] in (16, 24) else 24
    floating = info["codec"] in ("pcm_f32le", "pcm_f64le")
    run(["ffmpeg", "-v", "error", "-y", *cut, "-i", src, "-map", "0:a:0", "-map_metadata", "-1",
         "-c:a", pcm_codec(bits, floating), native])
    lossy = work / "ref_lossy.wav"
    af = [] if info["rate"] == lossy_rate else ["-af", f"aresample={lossy_rate}:resampler=soxr:precision=28"]
    run(["ffmpeg", "-v", "error", "-y", "-i", native, *af, "-c:a", "pcm_f32le", lossy])
    frames = sf.info(str(native)).frames
    return info, native, lossy, bits, floating, frames


def bench_file(src, jobs, args, peaq_bin, outdir, spatial_meta=None):
    name = Path(src).stem
    work = Path(tempfile.mkdtemp(prefix="vmf1bench-"))
    rows, spectra = [], {}
    try:
        if spatial_meta:
            info = {"rate": args.lossy_rate, "channels": sf.info(str(src)).channels, "bits": 24,
                    "codec": "pcm_s24le", "layout": spatial_meta["layout"]}
            native = lossy = Path(src)
            bits, floating, frames = 24, False, sf.info(str(src)).frames
        else:
            info, native, lossy, bits, floating, frames = prepare(src, work, args.lossy_rate, args.start, args.duration)
        dur_native = frames / info["rate"]
        dur_lossy = sf.info(str(lossy)).frames / args.lossy_rate
        print(f"\n== {name}: {info['rate']} Hz, {info['channels']} ch, {bits}-bit, {dur_native:.1f} s", flush=True)
        raw_bytes = frames * info["channels"] * bits // 8
        for j in jobs:
            row = {"file": name, "codec": j.codec, "version": j.version, "label": j.label, "target_kbps": j.kbps,
                   "lossless": j.lossless, "channels": info["channels"], "layout": info.get("layout", ""),
                   "note": j.note}
            pairs = max(info["channels"], 2) / 2
            if info["channels"] > j.max_ch or (j.max_kbps and j.kbps > j.max_kbps * pairs):
                row["skipped"] = (f"{j.codec} takes at most {j.max_ch} channels" if info["channels"] > j.max_ch
                                  else f"{j.codec} goes up to {j.max_kbps} kbit/s per channel pair")
                rows.append(row)
                print(f"  {j.label:>12} {j.kbps or '':>4}  skipped: {row['skipped']}", flush=True)
                continue
            native_ref = j.lossless or (j.note and j.codec != "ancls")
            src_for = native if native_ref else lossy
            rate = info["rate"] if native_ref else args.lossy_rate
            dur = dur_native if native_ref else dur_lossy
            enc = work / f"x.{j.ext}"
            dec = work / "dec.wav"
            try:
                for p in (enc, dec):
                    if p.exists():
                        p.unlink()
                te = timed(j.encode(src_for, enc, j.kbps, ch=info["channels"], layout=info.get("layout", "")))
                td = timed(j.decode(enc, dec, rate, bits, floating or not j.lossless))
                if j.codec in ("ancl", "ancls") and info.get("layout", "").startswith("ambisonic"):
                    t = _TOOLS.get(("ancl", j.version))
                    if t and not has_option(t, "--ambisonic"):
                        row["note"] = "no ambisonic mode: coded as speaker channels"
                size = enc.stat().st_size
                row.update({"bytes": size, "kbps": size * 8 / dur / 1000, "enc_x_realtime": dur / te,
                            "dec_x_realtime": dur / td, "rate": rate})
                if j.lossless:
                    row.update(lossless_metrics(src_for, dec))
                    row["ratio_pct"] = 100.0 * size / raw_bytes
                else:
                    m, lt = lossy_metrics(src_for, dec, rate, peaq_bin, src_for, str(work))
                    row.update(m)
                    f, px, py, pe = lt
                    if "freqs" not in spectra:
                        spectra["freqs"] = f; spectra["original"] = px
                    spectra[f"{j.label} {j.kbps}"] = (py, pe)
            except Exception as ex:  # noqa: BLE001
                row["error"] = str(ex)
            rows.append(row)
            print("  " + summary_line(row), flush=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return rows, spectra


def summary_line(r):
    head = f"{r['label']:>12} {r['target_kbps'] or '':>4}"
    if "error" in r:
        return f"{head}  ERROR {r['error'][:160]}"
    if r.get("lossless"):
        return (f"{head}  {r['kbps']:8.1f} kbit/s  {r['ratio_pct']:5.1f}% of PCM  bit-exact={r.get('bit_exact')}"
                f"  enc {r['enc_x_realtime']:.0f}x dec {r['dec_x_realtime']:.0f}x")
    pq = "" if r.get("peaq_odg") is None else f" ODG {r['peaq_odg']:.2f}"
    return (f"{head}  {r['kbps']:6.1f} kbit/s  SNR {r['snr_db']:5.1f}  seg {r.get('seg_snr_db') or 0:5.1f}"
            f"  NMR {r['nmr_db']:6.1f} dist {r['nmr_disturbed_pct']:5.1f}%  maxerr {r['max_err_dbfs']:6.1f}"
            f"  top {r['top_end_khz_median']:.1f} kHz{pq}  enc {r['enc_x_realtime']:.0f}x dec {r['dec_x_realtime']:.0f}x")


def write_markdown(rows, path, meta):
    L = [f"# Codec benchmark\n", f"{meta['when']} on {meta['host']}. Lossy codecs compared at {meta['lossy_rate']} Hz.\n"]
    for f in dict.fromkeys(r["file"] for r in rows):
        fr = [r for r in rows if r["file"] == f]
        L.append(f"\n## {f} ({fr[0]['channels']} channels{', ' + fr[0]['layout'] if fr[0].get('layout') else ''})\n")
        ll = [r for r in fr if r["lossless"]]
        if ll:
            L.append("| codec | kbit/s | % of PCM | bit-exact | enc ×RT | dec ×RT |\n|---|---:|---:|---|---:|---:|")
            for r in ll:
                if "bytes" not in r:
                    L.append(f"| {r['label']} | {r.get('skipped') or 'error: ' + r.get('error', '')[:80]} | | | | |")
                    continue
                L.append(f"| {r['label']} | {r['kbps']:.0f} | {r['ratio_pct']:.1f} | {'yes' if r.get('bit_exact') else 'NO'} |"
                         f" {r['enc_x_realtime']:.0f} | {r['dec_x_realtime']:.0f} |")
        ly = [r for r in fr if not r["lossless"]]
        if ly:
            L.append("\n| codec | target | kbit/s | NMR dB | disturbed % | SNR dB | seg SNR | max err dBFS | top end kHz |"
                     " 20.6–24k err % | PEAQ | enc ×RT | dec ×RT |\n|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
            for r in sorted(ly, key=lambda r: (r["target_kbps"], r["label"])):
                if "bytes" not in r or "snr_db" not in r:
                    L.append(f"| {r['label']} | {r['target_kbps']} | {r.get('skipped') or 'error: ' + r.get('error', '')[:80]} |"
                             " | | | | | | | | | |")
                    continue
                pq = "n/a" if r.get("peaq_odg") is None else f"{r['peaq_odg']:.2f}"
                L.append(f"| {r['label']} | {r['target_kbps']} | {r['kbps']:.0f} | {r['nmr_db']:.1f} | "
                         f"{r['nmr_disturbed_pct']:.1f} | {r['snr_db']:.1f} | {r.get('seg_snr_db') or 0:.1f} | "
                         f"{r['max_err_dbfs']:.1f} | {r['top_end_khz_median']:.1f} | "
                         f"{'–' if r.get('err_20k6_24k_pct') is None else format(r['err_20k6_24k_pct'], '.2f')} | "
                         f"{pq} | {r['enc_x_realtime']:.0f} |"
                         f" {r['dec_x_realtime']:.0f} |")
    L.append("\nNMR: lower is better (noise under the mask is below 0 dB). Disturbed %: frames where some band's "
             "noise is 1.5 dB or more over its mask. Both come from an independent Johnston-style model, not ANCL's "
             "own, and are estimates of audibility, not listening tests.\n")
    Path(path).write_text("\n".join(L) + "\n")


def reduce_spectra(spectra_by_file):
    """Long-term spectra at 1/24 octave, the form kept in spectra.json."""
    spec = {}
    for f, sp in spectra_by_file.items():
        if "freqs" not in sp:
            continue
        freqs = sp["freqs"]
        edges = 20.0 * 2 ** (np.arange(0, 24 * 14) / 24)   # 1/24 octave from 20 Hz to Nyquist
        edges = edges[edges <= freqs[-1]]
        idx = [np.where((freqs >= a) & (freqs < b))[0] for a, b in zip(edges[:-1], edges[1:])]
        keep = [i for i, s in enumerate(idx) if len(s)]
        cen = [float(np.sqrt(edges[i] * edges[i + 1])) for i in keep]

        def red(p):
            return [round(db(p[idx[i]].mean()), 1) for i in keep]
        spec[f] = {"f": [round(c, 1) for c in cen], "original": red(sp["original"]),
                   "runs": {k: {"dec": red(v[0]), "err": red(v[1])} for k, v in sp.items() if k not in ("freqs", "original")}}
    return spec


def write_html(rows, spec, path, meta):
    Path(path).with_name("spectra.json").write_text(json.dumps(spec, separators=(",", ":")))
    fill_html(rows, spec, path, meta)


def fill_html(rows, spec, path, meta):
    tpl = (Path(__file__).with_name("codec_bench_report.html")).read_text()
    clean = [{k: (round(v, 3) if isinstance(v, float) else v) for k, v in r.items()} for r in rows]
    data = json.dumps({"rows": clean, "spectra": spec, "meta": meta}, separators=(",", ":"))
    Path(path).write_text(tpl.replace("/*__DATA__*/null", data).replace("__TITLE__", html.escape(meta["title"])))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inputs", nargs="*", help="audio files (anything FFmpeg reads)")
    ap.add_argument("--report-only", action="store_true",
                    help="rebuild report.html and results.md in --out from its results.json and spectra.json")
    ap.add_argument("--out", required=True, help="folder for results.json, results.md and report.html")
    ap.add_argument("--config", default=str(Path(__file__).with_name("codecs.toml")))
    ap.add_argument("--codecs", default="all", help="comma list of: ancl,ancls,anne,flac,alac,mp3,aac,m4a,ogg,opus")
    ap.add_argument("--versions", default="", help="e.g. ancl=1.0,1.1;ancls=1.1;anne=1.0 (default: every listed version)")
    ap.add_argument("--bitrates", default=DEFAULT_BITRATES, help="kbit/s for stereo; scaled by channels/2 for other counts")
    ap.add_argument("--lossy-rate", type=int, default=48000)
    ap.add_argument("--start", type=float, default=0.0, help="seconds to skip in each input")
    ap.add_argument("--duration", type=float, default=0.0, help="seconds to use (0 = all)")
    ap.add_argument("--spatial", action="store_true", help="also test a 7.1.4 bed and first-order ambisonics made from the first input")
    ap.add_argument("--peaq", default=shutil.which("peaq"), help="GstPEAQ 'peaq' binary (optional)")
    ap.add_argument("--title", default="Codec benchmark")
    ap.add_argument("--merge", action="store_true",
                    help="add these runs to the results already in --out (same file, codec label and target "
                         "replace the old row), e.g. a new version without rerunning everything")
    a = ap.parse_args()
    if a.report_only:
        out = Path(a.out)
        res = json.loads((out / "results.json").read_text())
        spf = out / "spectra.json"
        spec = json.loads(spf.read_text()) if spf.exists() else {}
        write_markdown(res["rows"], out / "results.md", res["meta"])
        fill_html(res["rows"], spec, out / "report.html", res["meta"])
        print(f"rebuilt {out / 'report.html'}")
        return
    if not a.inputs:
        ap.error("give at least one input file")

    cfg = tomllib.loads(Path(a.config).read_text())
    pick = {}
    for part in filter(None, a.versions.split(";")):
        k, v = part.split("=")
        pick[k.strip()] = [s.strip() for s in v.split(",")]
    want = None if a.codecs == "all" else set(a.codecs.split(","))
    bitrates = [int(b) for b in a.bitrates.split(",") if b]
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)

    def jobs_for(channels):
        scale = max(channels, 2) / 2
        br = [int(round(b * scale)) for b in bitrates]
        js = native_jobs(cfg, br, pick) + ffmpeg_jobs(cfg, br)
        return [j for j in js if want is None or j.codec in want]

    all_rows, all_spec = [], {}
    inputs = list(a.inputs)
    for src in inputs:
        ch = probe(src)["channels"]
        rows, sp = bench_file(src, jobs_for(ch), a, a.peaq, out)
        all_rows += rows; all_spec[Path(src).stem] = sp
    if a.spatial:
        work = Path(tempfile.mkdtemp(prefix="vmf1bench-spatial-"))
        try:
            ref = work / "stereo.wav"
            cut = (["-ss", str(a.start)] if a.start else []) + (["-t", str(a.duration or 60)])
            run(["ffmpeg", "-v", "error", "-y", *cut, "-i", inputs[0], "-map", "0:a:0", "-ac", "2", "-af",
                 f"aresample={a.lossy_rate}:resampler=soxr", "-c:a", "pcm_f32le", ref])
            for p, meta in make_spatial(ref, work, a.lossy_rate):
                rows, sp = bench_file(p, jobs_for(sf.info(str(p)).channels), a, a.peaq, out, spatial_meta=meta)
                all_rows += rows; all_spec[Path(p).stem] = sp
        finally:
            shutil.rmtree(work, ignore_errors=True)

    meta = {"when": _dt.datetime.now().strftime("%Y-%m-%d %H:%M"), "host": platform.node(), "title": a.title,
            "lossy_rate": a.lossy_rate, "inputs": [Path(i).name for i in inputs], "peaq": bool(a.peaq),
            "ffmpeg": run(["ffmpeg", "-version"]).stdout.splitlines()[0],
            "commit": (git("rev-parse", "--short", "HEAD") if (ROOT / ".git").exists() else "")}
    spec = reduce_spectra(all_spec)
    if a.merge and (out / "results.json").exists():
        old = json.loads((out / "results.json").read_text())
        key = lambda r: (r["file"], r["label"], r["target_kbps"])  # noqa: E731
        new = {key(r) for r in all_rows}
        all_rows = [r for r in old["rows"] if key(r) not in new] + all_rows
        spf = out / "spectra.json"
        old_spec = json.loads(spf.read_text()) if spf.exists() else {}
        for f, sp in spec.items():
            if f in old_spec and old_spec[f].get("f") == sp["f"]:
                old_spec[f]["runs"].update(sp["runs"])
            else:
                old_spec[f] = sp
        spec = old_spec
        om = old["meta"]
        meta = {**om, "merged": om.get("merged", []) + [{"when": meta["when"], "commit": meta["commit"],
                                                          "runs": sorted({r["label"] for r in all_rows if key(r) in new})}]}
    (out / "results.json").write_text(json.dumps({"meta": meta, "rows": all_rows}, indent=1))
    write_markdown(all_rows, out / "results.md", meta)
    write_html(all_rows, spec, out / "report.html", meta)
    print(f"\nwrote {out/'results.json'}, {out/'results.md'} and {out/'report.html'}")


if __name__ == "__main__":
    main()
