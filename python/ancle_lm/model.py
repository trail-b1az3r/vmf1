"""ANCLE-LM: the small token model used by ANCLE's entropy coder.

The model predicts the distribution of the next quantized-MDCT-coefficient token (16 classes:
magnitudes 0..14 and an escape) from 12 causal context features computed by libancle.

It is trained in floating point with quantization-aware training (QAT) that mirrors the integer
inference in ancle/src/tokenmodel.cpp exactly, so the exported int16/int32 model gives the same
probabilities in the C++ decoder on every platform.

Integer inference (per layer):   acc = b + sum(W_int * x_int)           (int32)
                                 h   = clamp((acc + 512) >> 10, 0, 255)  (hidden layers)
Scales: inputs and hidden units are real/16, weights real*1024, accumulators real*2^14.
"""
from __future__ import annotations

import hashlib
import struct

import numpy as np
import torch
import torch.nn as nn

NUM_FEATURES = 12
ALPHABET = 16
W_SCALE = 1024.0      # weight int = round(w * 1024), int16
ACC_SCALE = 16384.0   # accumulator scale (inputs /16 times weights *1024)


def _ste_round(x):
    return x + (torch.round(x) - x).detach()


def _ste_floor(x):
    return x + (torch.floor(x) - x).detach()


class TokenModel(nn.Module):
    def __init__(self, hidden1=32, hidden2=32):
        super().__init__()
        self.h1, self.h2 = hidden1, hidden2
        self.l1 = nn.Linear(NUM_FEATURES, hidden1)
        self.l2 = nn.Linear(hidden1, hidden2)
        self.l3 = nn.Linear(hidden2, ALPHABET)
        with torch.no_grad():
            for l in (self.l1, self.l2, self.l3):
                nn.init.kaiming_uniform_(l.weight, a=0.0, nonlinearity="relu")
                l.weight.mul_(0.5)
                l.bias.zero_()
            self.l1.weight.mul_(1 / 4.0)  # inputs are 0..4 in real units

    def _qlayer(self, x_int, lin, hidden=True):
        w = _ste_round(lin.weight.clamp(-31.99, 31.99) * W_SCALE)
        b = _ste_round(lin.bias.clamp(-6e4, 6e4) * ACC_SCALE)
        acc = x_int @ w.t() + b
        if not hidden:
            return acc
        h = _ste_floor((acc + 512.0) / 1024.0)
        return h.clamp(0.0, 255.0)

    def forward(self, feats_uint8):
        """feats: (N, 12) integer-valued tensor 0..63. Returns logits in nats (N, 16)."""
        x = feats_uint8.float()
        h1 = self._qlayer(x, self.l1)
        h2 = self._qlayer(h1, self.l2)
        acc3 = self._qlayer(h2, self.l3, hidden=False)
        return acc3 / ACC_SCALE

    # ---------------------------------------------------------------- integer export
    def int_params(self):
        def q(lin):
            w = np.clip(np.round(lin.weight.detach().cpu().numpy().astype(np.float64).clip(-31.99, 31.99) * W_SCALE),
                        -32767, 32767).astype(np.int16)
            b = np.clip(np.round(lin.bias.detach().cpu().numpy().astype(np.float64) * ACC_SCALE),
                        -2**30, 2**30).astype(np.int32)
            return w, b
        return [q(self.l1), q(self.l2), q(self.l3)]

    def export(self, path, name="ancle-lm"):
        (w1, b1), (w2, b2), (w3, b3) = self.int_params()
        nb = name.encode()[:255]
        out = bytearray(b"ANLM")
        out += struct.pack("<BBHHBB", 1, NUM_FEATURES, self.h1, self.h2, ALPHABET, len(nb))
        out += nb
        for w, b in ((w1, b1), (w2, b2), (w3, b3)):
            out += w.astype("<i2").tobytes()
            out += b.astype("<i4").tobytes()
        with open(path, "wb") as f:
            f.write(out)
        return hashlib.sha256(bytes(out)).hexdigest()[:32]


# Same table as ancle/src/tables.inc (kExpT).
EXPT = np.array([int(np.floor(65535.0 * np.exp(-d / 32.0) + 0.5)) for d in range(512)], dtype=np.uint64)


def int_predict(params, feats):
    """Bit-exact numpy reimplementation of TokenModel::predict (C++). Returns uint16 (N,16)."""
    (w1, b1), (w2, b2), (w3, b3) = params
    x = feats.astype(np.int64)
    a = x @ w1.astype(np.int64).T + b1.astype(np.int64) + 512
    h1 = np.clip(np.where(a < 0, 0, a >> 10), 0, 255)
    a = h1 @ w2.astype(np.int64).T + b2.astype(np.int64) + 512
    h2 = np.clip(np.where(a < 0, 0, a >> 10), 0, 255)
    acc = (h2 @ w3.astype(np.int64).T + b3.astype(np.int64)).astype(np.int64)
    mx = acc.max(axis=1, keepdims=True)
    d = (mx - acc) >> 9
    e = np.where(d < 512, EXPT[np.clip(d, 0, 511)], 0).astype(np.uint64)
    s = e.sum(axis=1, keepdims=True)
    avail = 32768 - ALPHABET
    f = (1 + (e * avail) // s).astype(np.int64)
    best = np.argmax(e, axis=1)  # first maximum, as in C++
    rem = 32768 - f.sum(axis=1)
    f[np.arange(len(f)), best] += rem
    return f.astype(np.uint16)


def bits_from_freqs(freqs, symbols):
    p = freqs[np.arange(len(symbols)), symbols].astype(np.float64) / 32768.0
    return -np.log2(p)
