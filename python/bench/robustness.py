"""ANCLE robustness and stress tests (Stage 5).

Runs the `ancle` CLI and the Python bindings against real files and reports what was measured.
Nothing here is simulated: every line in the report comes from a run.

    python3 -m bench.robustness --ancle ../ancle/build/ancle --data ~/data/bench --out results/robustness

Checks:
  determinism      same input -> identical .ancl bytes; same .ancl -> identical PCM
  streaming        encoder fed in random-sized chunks gives the same packets as the file encoder;
                   packet-by-packet decoding equals file decoding
  packet loss      1 %, 5 %, 20 % of packets dropped: decoder keeps going, output finite, length kept
  corruption       random byte flips in a .ancl file: no crash, output finite
  truncation       file cut at 10 offsets: no crash, decodes what is there
  seeking          --start/--duration equals the same slice of a full decode
  layers           3-layer encode, `strip --layers 1` equals `decode --layers 1`; SNR per layer
  cbr              every packet the same size
  formats          8..96 kHz, mono/stereo/5 channels, short and silent files, clipping, DC
  long duration    long file (default 60 min), time and peak memory for encode and decode
"""
from __future__ import annotations

import argparse
import json
import os
import random
import resource
import subprocess
import sys
import time
import wave
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ancle  # noqa: E402

MEMWRAP = ("import resource,subprocess,sys,time;t=time.time();r=subprocess.run(sys.argv[1:],capture_output=True);"
           "print(time.time()-t, resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss, r.returncode);"
           "sys.stderr.write(r.stderr.decode(errors='replace'))")


def read_wav(path):
    import soundfile as sf
    x, sr = sf.read(str(path), dtype="float32", always_2d=True)
    return x, sr


def write_wav(path, x, sr):
    x = np.asarray(x, dtype=np.float32)
    if x.ndim == 1:
        x = x[:, None]
    pcm = (np.clip(x, -1, 1 - 1 / 32768) * 32768).astype("<i2")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(x.shape[1])
        w.setsampwidth(2)
        w.setframerate(sr)
        w.writeframes(pcm.tobytes())


def snr(ref, est):
    n = min(len(ref), len(est))
    ref, est = ref[:n].astype(np.float64), est[:n].astype(np.float64)
    e = np.sum((ref - est) ** 2)
    return float("inf") if e == 0 else 10 * np.log10(np.sum(ref ** 2) / e + 1e-30)


class Runner:
    def __init__(self, exe, work):
        self.exe, self.work = exe, Path(work)
        self.work.mkdir(parents=True, exist_ok=True)

    def run(self, *args, check=True):
        r = subprocess.run([self.exe, *map(str, args)], capture_output=True, text=True)
        if check and r.returncode != 0:
            raise RuntimeError(f"ancle {' '.join(map(str, args))} failed ({r.returncode}): {r.stderr.strip()}")
        return r

    def timed(self, *args):
        r = subprocess.run([sys.executable, "-c", MEMWRAP, self.exe, *map(str, args)], capture_output=True, text=True)
        secs, rss_kb, rc = r.stdout.split()
        return float(secs), int(rss_kb) / 1024.0, int(rc), r.stderr

    def p(self, name):
        return self.work / name


def decode_pcm(R, ancl, name, *extra):
    out = R.p(name)
    r = R.run("decode", ancl, out, "--bits", "32", *extra, check=False)
    if r.returncode < 0:
        return None, f"killed by signal {-r.returncode}"
    if not out.exists():
        return np.zeros((0, 1), np.float32), r.stderr.strip().splitlines()[-1:] or ["no output"]
    x, _ = read_wav(out)
    return x, r.returncode


# ---------------------------------------------------------------------------------- tests

def t_determinism(R, src, res):
    a, b = R.p("det_a.ancl"), R.p("det_b.ancl")
    R.run("encode", src, a, "-b", 128)
    R.run("encode", src, b, "-b", 128)
    same_enc = a.read_bytes() == b.read_bytes()
    x1, _ = decode_pcm(R, a, "det1.wav")
    x2, _ = decode_pcm(R, a, "det2.wav")
    same_dec = np.array_equal(x1, x2)
    res["determinism"] = {"file": src.name, "encode_identical": same_enc, "decode_identical": same_dec,
                          "pass": same_enc and same_dec}


def read_ancl_packets(path):
    return ancle.read_ancl(path)


def t_streaming(R, src, res):
    x, sr = read_wav(src)
    ch = x.shape[1]
    ref = R.p("stream_ref.ancl")
    R.run("encode", src, ref, "-b", 128, "--entropy", "acm")
    hdr, ref_pkts = read_ancl_packets(ref)
    enc = ancle.Encoder(sample_rate=sr, channels=ch, bitrate=128000, mode=ancle.ABR, entropy=ancle.ACM)
    enc.set_total_samples(len(x))
    rng = random.Random(1)
    pkts, pos = [], 0
    while pos < len(x):
        n = rng.randint(1, 5000)
        enc.push(x[pos:pos + n])
        pos += n
        pkts += [p for _, _, p in enc.packets()]
    enc.flush()
    pkts += [p for _, _, p in enc.packets()]
    same_packets = pkts == ref_pkts
    dec = ancle.Decoder(enc.header())
    out = np.concatenate([dec.decode(p)[0] for p in pkts] or [np.zeros((0, ch), np.float32)])
    full, _ = decode_pcm(R, ref, "stream_ref.wav")
    same_out = out.shape == full.shape and float(np.max(np.abs(out - full))) <= 1.0 / 2 ** 23
    res["streaming"] = {"file": src.name, "chunks": "random 1..5000 samples", "packets": len(pkts),
                        "packets_identical_to_file_encoder": same_packets,
                        "packet_decode_equals_file_decode": same_out, "pass": same_packets and same_out}
    return hdr, ref_pkts, full


def t_packet_loss(R, src, res):
    res["packet_loss"] = {}
    ok = True
    for keyint in (48, 8):
        f = R.p(f"loss_k{keyint}.ancl")
        R.run("encode", src, f, "-b", 128, "--entropy", "acm", "--keyint", keyint)
        hdr, pkts = ancle.read_ancl(f)
        full, _ = decode_pcm(R, f, f"loss_k{keyint}.wav")
        detail = _loss_runs(hdr, pkts, full)
        ok &= all(v["length_kept"] and v["finite"] for v in detail.values())
        res["packet_loss"][f"keyint_{keyint}"] = {"kbit_s": round(f.stat().st_size * 8 / (len(full) / 44100) / 1000, 2),
                                                  "detail": detail}
    res["packet_loss"]["note"] = ("a lost packet is faded out and the decoder stays silent until the next keyframe, "
                                  "because the entropy-coder state carries from frame to frame")
    res["packet_loss"]["pass"] = ok


def _loss_runs(hdr, pkts, full):
    out = {}
    for rate in (0.01, 0.05, 0.20):
        rng = random.Random(int(rate * 1000))
        dec = ancle.Decoder(hdr)
        chunks, concealed, lost = [], 0, 0
        for p in pkts:
            if rng.random() < rate:
                p, lost = b"", lost + 1
            y, st = dec.decode(p)
            concealed += st != 0
            chunks.append(y)
        y = np.concatenate(chunks)
        out[f"{int(rate * 100)}%"] = {"dropped": lost, "packets_concealed_or_skipped": concealed,
                                      "length_kept": y.shape == full.shape, "finite": bool(np.isfinite(y).all()),
                                      "peak": round(float(np.max(np.abs(y))), 3),
                                      "snr_vs_clean_decode_db": round(snr(full, y), 1),
                                      "audio_lost_pct": round(100 * concealed / len(pkts), 1)}
    return out


def t_corruption(R, ancl, res):
    data = bytearray(ancl.read_bytes())
    rows = []
    for flips in (1, 10, 100, 1000):
        for seed in range(3):
            rng = random.Random(flips * 10 + seed)
            d = bytearray(data)
            for _ in range(flips):
                i = rng.randrange(64, len(d))  # keep the stream header readable; header damage is tested below
                d[i] ^= 1 << rng.randrange(8)
            f = R.p(f"corrupt_{flips}_{seed}.ancl")
            f.write_bytes(bytes(d))
            y, rc = decode_pcm(R, f, f"corrupt_{flips}_{seed}.wav")
            rows.append({"flips": flips, "seed": seed, "crash": y is None,
                         "finite": y is not None and bool(np.isfinite(y).all()),
                         "peak": None if y is None or not len(y) else round(float(np.max(np.abs(y))), 3),
                         "samples": None if y is None else len(y), "exit": rc})
    # A whole page missing from the middle (e.g. a lost network chunk): later pages must not be
    # decoded with the wrong entropy state.
    pages = [i for i in range(len(data) - 4) if data[i:i + 4] == b"AnPg"]
    mid = len(pages) // 2
    cut = data[:pages[mid]] + data[pages[mid + 1]:]
    f = R.p("page_removed.ancl")
    f.write_bytes(cut)
    y, rc = decode_pcm(R, f, "page_removed.wav")
    full, _ = decode_pcm(R, ancl, "corrupt_ref.wav")
    page_removed = {"length_kept": y is not None and len(y) == len(full),
                    "peak": None if y is None else round(float(np.max(np.abs(y))), 3),
                    "peak_clean": round(float(np.max(np.abs(full))), 3)}
    hdr_bad = bytearray(data)
    hdr_bad[10] ^= 0xFF
    f = R.p("corrupt_header.ancl")
    f.write_bytes(bytes(hdr_bad))
    r = R.run("decode", f, R.p("corrupt_header.wav"), check=False)
    res["corruption"] = {"runs": rows, "page_removed": page_removed, "damaged_header_rejected": r.returncode > 0,
                         "damaged_header_message": r.stderr.strip().splitlines()[-1] if r.stderr.strip() else "",
                         "pass": not any(x["crash"] or not x["finite"] for x in rows) and r.returncode > 0
                         and page_removed["length_kept"] and page_removed["peak"] <= 1.5 * page_removed["peak_clean"]}


def t_truncation(R, ancl, full, res):
    data = ancl.read_bytes()
    rows = []
    for frac in (0.01, 0.05, 0.1, 0.25, 0.4, 0.5, 0.66, 0.8, 0.95, 0.999):
        cut = int(len(data) * frac)
        f = R.p(f"trunc_{frac}.ancl")
        f.write_bytes(data[:cut])
        y, rc = decode_pcm(R, f, f"trunc_{frac}.wav")
        n = 0 if y is None else len(y)
        match = None
        if y is not None and n > 0:
            match = bool(np.max(np.abs(y[: n - 2048] - full[: max(0, n - 2048)])) < 1e-6) if n > 2048 else True
        rows.append({"cut_at": f"{frac:.1%}", "bytes": cut, "crash": y is None, "samples": n,
                     "fraction_of_audio": round(n / len(full), 3), "prefix_matches_full_decode": match, "exit": rc})
    res["truncation"] = {"runs": rows, "pass": not any(r["crash"] for r in rows) and
                         all(r["prefix_matches_full_decode"] in (True, None) for r in rows)}


def t_seeking(R, ancl, full, sr, res):
    rows = []
    rng = random.Random(5)
    dur = len(full) / sr
    for _ in range(8):
        s = round(rng.uniform(0, dur - 2.5), 3)
        y, _ = decode_pcm(R, ancl, "seek.wav", "--start", s, "--duration", 2)
        a = int(np.floor(s * sr + 0.5))  # the CLI rounds half away from zero (llround)
        ref = full[a:a + len(y)]
        rows.append({"start_s": s, "samples": len(y), "max_abs_diff": float(np.max(np.abs(y - ref))) if len(y) else None})
    res["seeking"] = {"runs": rows, "pass": all(r["samples"] == 2 * sr and r["max_abs_diff"] == 0.0 for r in rows)}


def t_layers(R, src, res):
    x, _ = read_wav(src)
    f3 = R.p("layers3.ancl")
    R.run("encode", src, f3, "-b", 96, "--layers", 3)
    snrs = {}
    outs = {}
    for n in (1, 2, 3):
        y, _ = decode_pcm(R, f3, f"layers_dec{n}.wav", "--layers", n)
        outs[n] = y
        snrs[n] = round(snr(x, y), 2)
    f1 = R.p("layers_stripped.ancl")
    R.run("strip", f3, f1, "--layers", 1)
    ys, _ = decode_pcm(R, f1, "layers_stripped.wav")
    same = np.array_equal(ys, outs[1])
    sizes = {"3_layers_bytes": f3.stat().st_size, "stripped_bytes": f1.stat().st_size}
    res["layers"] = {"file": src.name, "snr_db_by_layers": snrs, **sizes,
                     "stripped_equals_decode_layers_1": same,
                     "pass": same and snrs[1] < snrs[2] < snrs[3]}


def t_cbr(R, src, res):
    x, sr = read_wav(src)
    rows = {}
    for kbps in (64, 128):
        enc = ancle.Encoder(sample_rate=sr, channels=x.shape[1], bitrate=kbps * 1000, mode=ancle.CBR, entropy=ancle.ACM)
        enc.set_total_samples(len(x))
        enc.push(x)
        enc.flush()
        sizes = [len(p) for _, _, p in enc.packets()]
        body = sizes[1:-1]
        rows[f"{kbps}k"] = {"packets": len(sizes), "min": min(body), "max": max(body),
                            "kbit_s": round(sum(sizes) * 8 * sr / 1024 / len(sizes) / 1000, 2)}
    res["cbr"] = {"file": src.name, "detail": rows, "pass": all(v["min"] == v["max"] for v in rows.values())}


def t_formats(R, data_dir, res):
    rows = []
    rng = np.random.default_rng(3)

    def case(name, x, sr, args=("-q", 6)):
        f = R.p(f"fmt_{name}.wav")
        write_wav(f, x, sr)
        a = R.p(f"fmt_{name}.ancl")
        r = R.run("encode", f, a, *args, check=False)
        if r.returncode != 0:
            rows.append({"case": name, "encode_ok": False, "error": r.stderr.strip()[-200:]})
            return
        y, _ = decode_pcm(R, a, f"fmt_{name}_dec.wav")
        xr, _ = read_wav(f)
        rows.append({"case": name, "encode_ok": True, "in_samples": len(xr),
                     "out_samples": None if y is None else len(y),
                     "length_exact": y is not None and len(y) == len(xr) and y.shape[1] == xr.shape[1],
                     "finite": y is not None and bool(np.isfinite(y).all()),
                     "snr_db": None if y is None else round(snr(xr, y), 1),
                     "kbit_s": round(a.stat().st_size * 8 / max(len(xr) / sr, 1e-9) / 1000, 1)})

    music, msr = read_wav(next(Path(data_dir).glob("instrumental_strings.wav")))
    for sr in (8000, 16000, 22050, 32000, 44100, 48000, 96000):
        t = np.arange(int(sr * 4)) / sr
        sig = 0.3 * np.sin(2 * np.pi * 440 * t) + 0.1 * np.sin(2 * np.pi * 3000 * t * (1 + t / 8))
        sig += 0.02 * rng.standard_normal(len(t))
        case(f"{sr}hz_stereo", np.stack([sig, np.roll(sig, 100)], 1), sr)
    case("44100hz_mono_music", music[:, :1], msr)
    for name in ("drese_midi_hq_ogg.wav",):
        p = Path(data_dir).parent / "wav" / name
        if p.exists():
            x, sr = read_wav(p)
            case(f"{x.shape[1]}ch_{p.stem}", x, sr)
    case("silence_10s", np.zeros((480000, 2)), 48000)
    case("one_sample", np.full((1, 2), 0.5), 48000)
    case("100_samples", 0.5 * rng.standard_normal((100, 2)), 48000)
    case("1023_samples", 0.3 * rng.standard_normal((1023, 1)), 48000)
    t = np.arange(48000 * 3) / 48000
    case("clipped_square", np.stack([np.sign(np.sin(2 * np.pi * 100 * t))] * 2, 1) * 0.99997, 48000)
    case("dc_offset", np.full((48000 * 3, 2), 0.5) + 0.01 * rng.standard_normal((48000 * 3, 2)), 48000)
    case("impulses", np.pad(np.zeros((48000 * 3 - 1, 2)), ((1, 0), (0, 0)), constant_values=0.9), 48000)
    res["formats"] = {"runs": rows, "pass": all(r.get("encode_ok") and r.get("length_exact") and r.get("finite")
                                                 for r in rows)}


def t_long(R, data_dir, minutes, res):
    parts = []
    for f in sorted(Path(data_dir).glob("*.wav")):
        x, sr = read_wav(f)
        if sr == 44100 and x.shape[1] == 2:
            parts.append(x)
    block = np.concatenate(parts)
    need = int(minutes * 60 * 44100)
    long = R.p("long.wav")
    with wave.open(str(long), "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(44100)
        done = 0
        while done < need:
            n = min(len(block), need - done)
            w.writeframes((np.clip(block[:n], -1, 1 - 1 / 32768) * 32768).astype("<i2").tobytes())
            done += n
    a = R.p("long.ancl")
    et, em, erc, eerr = R.timed("encode", long, a, "-b", 128)
    out = R.p("long_dec.wav")
    dt, dm, drc, derr = R.timed("decode", a, out)
    with wave.open(str(out)) as w:
        dn = w.getnframes()
    # Seek near the end of the long file
    st0 = time.time()
    R.run("decode", a, R.p("long_seek.wav"), "--start", minutes * 60 - 5, "--duration", 2)
    seek_s = time.time() - st0
    audio_s = need / 44100
    res["long_duration"] = {
        "minutes": minutes, "ancl_bytes": a.stat().st_size,
        "kbit_s": round(a.stat().st_size * 8 / audio_s / 1000, 2),
        "encode_s": round(et, 1), "encode_x_realtime": round(audio_s / et, 1), "encode_peak_rss_mb": round(em, 1),
        "decode_s": round(dt, 1), "decode_x_realtime": round(audio_s / dt, 1), "decode_peak_rss_mb": round(dm, 1),
        "decoded_samples_exact": dn == need, "seek_to_end_s": round(seek_s, 2),
        "note": "the CLI streams the WAV in and out; the .ancl file itself is held in memory while decoding",
        "pass": erc == 0 and drc == 0 and dn == need}
    for f in (long, out):
        f.unlink(missing_ok=True)


def _jsonable(o):
    if isinstance(o, np.generic):
        return o.item()
    raise TypeError(type(o).__name__)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ancle", default=str(Path(__file__).resolve().parents[2] / "ancle/build/ancle"))
    ap.add_argument("--data", default=os.path.expanduser("~/data/bench"))
    ap.add_argument("--out", default="results/robustness")
    ap.add_argument("--long-minutes", type=float, default=60)
    ap.add_argument("--skip", nargs="*", default=[])
    a = ap.parse_args()
    out = Path(a.out)
    R = Runner(a.ancle, out / "work")
    data = Path(a.data)
    music = data / "vocal_music.wav"
    res = {}
    t0 = time.time()

    def step(name, fn, *args):
        if name in a.skip:
            return None
        print(f"[robustness] {name} ...", flush=True)
        try:
            return fn(*args)
        except Exception as e:  # report, keep going
            res[name] = {"pass": False, "error": f"{type(e).__name__}: {e}"}
            print(f"[robustness] {name} FAILED: {e}", flush=True)
            return None

    step("determinism", t_determinism, R, music, res)
    st = step("streaming", t_streaming, R, music, res)
    ref = R.p("stream_ref.ancl")
    if st:
        hdr, pkts, full = st
        step("truncation", t_truncation, R, ref, full, res)
        step("seeking", t_seeking, R, ref, full, 44100, res)
    step("packet_loss", t_packet_loss, R, music, res)
    step("corruption", t_corruption, R, ref, res)
    step("layers", t_layers, R, music, res)
    step("cbr", t_cbr, R, music, res)
    step("formats", t_formats, R, data, res)
    step("long_duration", t_long, R, data, a.long_minutes, res)
    res["_meta"] = {"total_s": round(time.time() - t0, 1), "ancle": (subprocess.run([a.ancle], capture_output=True, text=True).stdout
                                                                         + subprocess.run([a.ancle], capture_output=True, text=True).stderr).splitlines()[0]}
    (out / "robustness.json").write_text(json.dumps(res, indent=2, default=_jsonable))
    print(json.dumps({k: v.get("pass") for k, v in res.items() if k != "_meta"}, indent=1, default=_jsonable))


if __name__ == "__main__":
    main()
