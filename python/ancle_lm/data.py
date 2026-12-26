"""Audio sources and token streams for ANCLE-LM training.

Audio is turned into training tokens by libancle itself (ancle.Extractor), which runs the real
encoder analysis and quantization, so the features seen in training are exactly the ones the
codec computes at encode and decode time.

Source types (in the JSON config):
  {"type": "local", "paths": ["data/**/*.wav", "music/*.flac"]}
  {"type": "hf", "name": "user/dataset", "config": null, "split": "train",
   "audio_column": "audio", "max_examples": 5000}        # streamed with `datasets`
"""
from __future__ import annotations

import glob
import io
import random
import subprocess
from typing import Iterator

import numpy as np

import ancle


def _read_any(path):
    try:
        import soundfile as sf
        x, sr = sf.read(path, dtype="float32", always_2d=True)
        return x, sr
    except Exception:
        # Fall back to ffmpeg for formats libsndfile cannot read (m4a, opus, mp3 on old builds ...).
        p = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-f", "wav", "-acodec", "pcm_f32le", "-"],
                           capture_output=True, check=True)
        import soundfile as sf
        x, sr = sf.read(io.BytesIO(p.stdout), dtype="float32", always_2d=True)
        return x, sr


def local_source(cfg, rng: random.Random) -> Iterator[tuple[np.ndarray, int, str]]:
    files = []
    for pat in cfg["paths"]:
        files += glob.glob(pat, recursive=True)
    files = sorted(set(files))
    if cfg.get("shuffle", True):
        rng.shuffle(files)
    for f in files:
        try:
            x, sr = _read_any(f)
        except Exception as e:  # noqa: BLE001
            print(f"[data] skipping {f}: {e}")
            continue
        yield x, sr, f


def _hf_audio(a):
    if isinstance(a, dict) and "array" in a:
        return np.asarray(a["array"], dtype=np.float32), int(a["sampling_rate"])
    if hasattr(a, "get_all_samples"):  # torchcodec AudioDecoder (datasets >= 4)
        s = a.get_all_samples()
        return s.data.numpy().T.astype(np.float32), int(s.sample_rate)
    if isinstance(a, dict) and a.get("bytes"):
        import soundfile as sf
        x, sr = sf.read(io.BytesIO(a["bytes"]), dtype="float32", always_2d=True)
        return x, sr
    raise ValueError("unsupported audio field")


def hf_source(cfg, rng: random.Random):
    from datasets import load_dataset
    ds = load_dataset(cfg["name"], cfg.get("config"), split=cfg.get("split", "train"), streaming=True)
    if cfg.get("shuffle", True):
        ds = ds.shuffle(seed=rng.randint(0, 2**31 - 1), buffer_size=cfg.get("shuffle_buffer", 200))
    col = cfg.get("audio_column", "audio")
    n = 0
    for ex in ds:
        try:
            x, sr = _hf_audio(ex[col])
        except Exception as e:  # noqa: BLE001
            print(f"[data] skipping example: {e}")
            continue
        if x.ndim == 1:
            x = x[:, None]
        yield x, sr, f"{cfg['name']}#{n}"
        n += 1
        if cfg.get("max_examples") and n >= cfg["max_examples"]:
            break


def audio_stream(sources, seed, loop=True):
    rng = random.Random(seed)
    epoch = 0
    while True:
        for s in sources:
            gen = local_source(s, rng) if s["type"] == "local" else hf_source(s, rng)
            for item in gen:
                yield item
        epoch += 1
        if not loop:
            return


def tokens_from_audio(x, sr, quality, max_channels=2, chunk_seconds=30.0):
    """Run libancle's encoder analysis over x (frames, ch) and return token arrays."""
    if x.shape[1] > max_channels:
        x = x[:, :max_channels]
    if sr < 8000:
        return None
    x = np.clip(x, -1.0, 1.0).astype(np.float32)
    ex = ancle.Extractor(int(sr), int(x.shape[1]), float(quality))
    step = int(chunk_seconds * sr)
    for i in range(0, len(x), step):
        ex.push(x[i:i + step])
    ex.flush()
    return ex.take()


class TokenStream:
    """Yields shuffled training batches (features uint8 [B,12], symbols int64 [B])."""

    def __init__(self, sources, qualities, seed=0, buffer_tokens=2_000_000, max_channels=2, chunk_seconds=30.0,
                 max_seconds_per_file=600.0):
        self.audio = audio_stream(sources, seed)
        self.qualities = qualities
        self.rng = np.random.default_rng(seed)
        self.buffer_tokens = buffer_tokens
        self.max_channels = max_channels
        self.chunk_seconds = chunk_seconds
        self.max_seconds = max_seconds_per_file
        self.feats = np.zeros((0, 12), np.uint8)
        self.syms = np.zeros(0, np.uint8)
        self.seconds = 0.0

    def _fill(self):
        fs, ss = [self.feats], [self.syms]
        have = len(self.syms)
        while have < self.buffer_tokens:
            x, sr, name = next(self.audio)
            if len(x) > self.max_seconds * sr:  # random excerpt of very long files
                st = self.rng.integers(0, len(x) - int(self.max_seconds * sr))
                x = x[st:st + int(self.max_seconds * sr)]
            q = float(self.rng.choice(self.qualities))
            t = tokens_from_audio(x, sr, q, self.max_channels, self.chunk_seconds)
            if t is None:
                continue
            f, _, s = t
            fs.append(f)
            ss.append(s)
            have += len(s)
            self.seconds += len(x) / sr
        self.feats = np.concatenate(fs)
        self.syms = np.concatenate(ss)
        perm = self.rng.permutation(len(self.syms))
        self.feats, self.syms = self.feats[perm], self.syms[perm]

    def batch(self, n):
        if len(self.syms) < max(n, self.buffer_tokens // 2):
            self._fill()
        f, s = self.feats[:n], self.syms[:n]
        self.feats, self.syms = self.feats[n:], self.syms[n:]
        return f, s.astype(np.int64)


def load_validation(sources, qualities, max_channels=2, max_tokens=3_000_000, seed=999):
    feats, acms, syms = [], [], []
    rng = random.Random(seed)
    total = 0
    for x, sr, name in audio_stream(sources, seed, loop=False):
        for q in qualities:
            t = tokens_from_audio(x, sr, q, max_channels)
            if t is None:
                continue
            feats.append(t[0]); acms.append(t[1]); syms.append(t[2])
            total += len(t[2])
        if total >= max_tokens:
            break
    _ = rng
    return np.concatenate(feats), np.concatenate(acms), np.concatenate(syms)


def acm_bits(acm_ctx, syms, n_ctx=294, inc=24, limit=1 << 13, reset_every=None):
    """Cost in bits of the adaptive context model baseline (same update rule as libancle),
    run over tokens in coding order. Approximation: one shared model set (libancle keeps one per
    channel) and no keyframe resets unless reset_every is given."""
    freq = np.ones((n_ctx, 16), np.int64)
    tot = np.full(n_ctx, 16, np.int64)
    bits = np.empty(len(syms))
    for i, (c, s) in enumerate(zip(acm_ctx, syms)):
        if reset_every and i % reset_every == 0:
            freq[:] = 1
            tot[:] = 16
        bits[i] = -np.log2(freq[c, s] / tot[c])
        freq[c, s] += inc
        tot[c] += inc
        if tot[c] > limit:
            freq[c] = (freq[c] + 1) >> 1
            tot[c] = freq[c].sum()
    return bits
