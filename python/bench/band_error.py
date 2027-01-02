#!/usr/bin/env python3
"""Relative error of a decoded file against its source, per frequency range.

    python band_error.py SOURCE.wav DECODED.wav [--band 20600:24000] [--band 24000:48000] ...

"% off" here is the relative RMS error of the band: sqrt(sum |Y - X|^2 / sum |X|^2) over the
band's STFT bins (Hann, 8192 points, 50 % overlap), where X is the source and Y the decoded
file after aligning them. It is given for the whole file and for the worst 1-second stretch
(stretches whose level in the band is under --floor, -120 dBFS by default, are skipped: they
hold no sound, such as a resampler's stop band just under Nyquist, and a relative error of
them means nothing; ANCLS uses the same silence level). ANCLS promises at most 1.01 % from 20.6 to
24 kHz and at most 8.1 % above 24 kHz (96 kHz files).
"""
import argparse
import json
import sys

import numpy as np
import soundfile as sf


def find_lag(x, y, maxlag=16384):
    a = x[: min(len(x), 48000 * 30)].mean(1)
    b = y[: min(len(y), 48000 * 30)].mean(1)
    n = 1 << int(np.ceil(np.log2(len(a) + len(b))))
    c = np.fft.irfft(np.fft.rfft(b, n) * np.conj(np.fft.rfft(a, n)), n)
    c = np.concatenate([c[-maxlag:], c[: maxlag + 1]])
    return int(np.argmax(c)) - maxlag


def band_errors(x, y, sr, bands, n=8192, floor_db=-120.0, sec=1.0):
    hop = n // 2
    win = np.hanning(n)
    freqs = np.fft.rfftfreq(n, 1 / sr)
    sel = [(freqs >= lo) & (freqs < hi) for lo, hi in bands]
    per = max(1, int(round(sec * sr / hop)))
    tot_x = np.zeros(len(bands)); tot_e = np.zeros(len(bands))
    worst = np.zeros(len(bands)); cur_x = np.zeros(len(bands)); cur_e = np.zeros(len(bands))
    cnt = 0
    # Full-scale sine power in one Hann-windowed bin group: used for the dBFS floor.
    ref = (win.sum() / 2) ** 2 * 2
    wins, where = [], []
    for c in range(x.shape[1]):
        t0 = 0.0
        for s0 in range(0, len(x) - n, hop * 256):
            xs = x[s0:s0 + hop * 256 + n, c].astype(np.float64)
            ys = y[s0:s0 + hop * 256 + n, c].astype(np.float64)
            if len(xs) < n:
                break
            fx = np.lib.stride_tricks.sliding_window_view(xs, n)[::hop] * win
            fy = np.lib.stride_tricks.sliding_window_view(ys, n)[::hop] * win
            X = np.fft.rfft(fx, axis=1); E = np.fft.rfft(fy - fx, axis=1)
            PX, PE = np.abs(X) ** 2, np.abs(E) ** 2
            for i in range(len(PX)):
                for k, s in enumerate(sel):
                    cur_x[k] += PX[i, s].sum(); cur_e[k] += PE[i, s].sum()
                cnt += 1
                if cnt == per:
                    wins.append((cur_x.copy(), cur_e.copy())); where.append((c, t0)); t0 += per * hop / sr
                    tot_x += cur_x; tot_e += cur_e
                    cur_x[:] = 0; cur_e[:] = 0; cnt = 0
        if cnt:  # the channel's last, shorter stretch
            wins.append((cur_x.copy(), cur_e.copy())); where.append((c, t0)); tot_x += cur_x; tot_e += cur_e
            cur_x[:] = 0; cur_e[:] = 0; cnt = 0
    out = []
    for k, (lo, hi) in enumerate(bands):
        r, at = [], []
        for (wx, we), w in zip(wins, where):
            lvl = 10 * np.log10(wx[k] / (per * ref) + 1e-300)
            if lvl > floor_db:
                r.append(np.sqrt(we[k] / wx[k])); at.append(w)
        worst_at = at[int(np.argmax(r))] if r else (0, 0.0)
        r = np.array(r)
        out.append({"band_hz": [lo, hi], "pct_whole": float(100 * np.sqrt(tot_e[k] / max(tot_x[k], 1e-300))),
                    "pct_worst_1s": float(100 * r.max()) if len(r) else None,
                    "pct_p99_1s": float(100 * np.percentile(r, 99)) if len(r) else None,
                    "level_dbfs": float(10 * np.log10(tot_x[k] / max(len(wins), 1) / (per * ref) + 1e-300)),
                    "seconds_measured": int(np.isfinite(r).sum()),
                    "worst_at": {"channel": int(worst_at[0]), "second": round(float(worst_at[1]), 1)}})
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source"); ap.add_argument("decoded")
    ap.add_argument("--band", action="append", default=[], help="LO:HI in Hz (default 20600:24000 and 24000:Nyquist)")
    ap.add_argument("--floor", type=float, default=-120.0, help="skip 1-s stretches quieter than this in the band (dBFS)")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    x, sr = sf.read(a.source, always_2d=True, dtype="float64")
    y, sr2 = sf.read(a.decoded, always_2d=True, dtype="float64")
    if sr != sr2:
        sys.exit(f"sample rates differ: {sr} and {sr2}")
    lag = find_lag(x, y)
    if lag > 0:
        y = y[lag:]
    elif lag < 0:
        x = x[-lag:]
    m = min(len(x), len(y)); x, y = x[:m], y[:m]
    bands = [tuple(float(v) for v in b.split(":")) for b in a.band]
    if not bands:
        bands = [(20600.0, min(24000.0, sr / 2))]
        if sr > 48000:
            bands.append((24000.0, sr / 2))
    res = band_errors(x, y, sr, bands, floor_db=a.floor)
    if a.json:
        print(json.dumps({"lag": lag, "bands": res}))
        return
    print(f"lag {lag} samples")
    for r in res:
        lo, hi = r["band_hz"]
        if r["pct_worst_1s"] is None:
            print(f"{lo/1000:6.2f}-{hi/1000:6.2f} kHz  level {r['level_dbfs']:7.1f} dBFS  silent (under --floor in every second)")
            continue
        print(f"{lo/1000:6.2f}-{hi/1000:6.2f} kHz  level {r['level_dbfs']:7.1f} dBFS  whole {r['pct_whole']:.3f} %  "
              f"worst 1 s {r['pct_worst_1s']:.3f} % (ch {r['worst_at']['channel']} at {r['worst_at']['second']:.0f} s)  p99 {r['pct_p99_1s']:.3f} %  ({r['seconds_measured']} s)")


if __name__ == "__main__":
    main()
