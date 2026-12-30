"""ANCLE audio track for VMF1 (through the libancle Python bindings)."""
from __future__ import annotations

import subprocess

import numpy as np

import ancle

from .container import CODEC_ANCLE, FLAG_KEY, Packet


def probe_audio(info):
    return next((s for s in info["streams"] if s["codec_type"] == "audio"), None)


def encode(src, info, quality=6.0, bitrate=None, layers=1, entropy=ancle.MIX, model=None, channels=None,
           sample_rate=None, log=print, denoise=0.0):
    st = probe_audio(info)
    if st is None:
        return None
    ch = int(channels or st.get("channels", 2))
    ch = max(1, min(8, ch))
    sr = int(sample_rate or st.get("sample_rate", 48000))
    cmd = ["ffmpeg", "-v", "error", "-i", src, "-map", "0:a:0", "-ac", str(ch), "-ar", str(sr), "-f", "f32le", "-"]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE)
    kw = dict(sample_rate=sr, channels=ch, quality=quality, layers=layers, entropy=entropy, model_path=model,
              denoise=denoise)
    if bitrate:
        kw.update(bitrate=int(bitrate), mode=ancle.ABR)
    enc = ancle.Encoder(**kw)
    if enc.warning:
        log("ANCLE: " + enc.warning)
    total = 0
    packets = []
    block = 4096 * ch * 4
    while True:
        b = p.stdout.read(block)
        if not b:
            break
        x = np.frombuffer(b[: len(b) // (4 * ch) * 4 * ch], dtype=np.float32).reshape(-1, ch)
        total += len(x)
        enc.push(x)
        packets += list(enc.packets())
    p.wait()
    enc.set_total_samples(total)
    enc.flush()
    packets += list(enc.packets())
    hdr = enc.header()  # header after flush carries the total sample count
    out = []
    for idx, key, data in packets:
        pts = idx * ancle.FRAME - ancle.FRAME  # timeline in samples; packet 0 is pre-skip
        out.append(Packet(1, pts, pts, ancle.FRAME, data, FLAG_KEY if key else 0))
    return {"header": hdr, "packets": out, "sample_rate": sr, "channels": ch, "pre_skip": ancle.FRAME,
            "total": total}


def decode(track, packets, max_layers=0, model=None, start_seconds=None):
    """Decode ANCLE packets (from Reader.packets) into float32 (n, channels)."""
    dec = ancle.Decoder(track.codec_private, model)
    out = []
    first = True
    expect = None  # stream frame of the next packet; a jump means packets were lost (bad cluster)
    for p in packets:
        frame = (p.pts + ancle.FRAME) // ancle.FRAME
        if expect is not None and frame > expect:
            for _ in range(min(frame - expect, 1 << 16)):
                pcm, _ = dec.decode(b"", max_layers)  # concealment: fade out, silence until a keyframe
                if len(pcm):
                    out.append(pcm)
        elif expect is not None and frame < expect:
            continue
        expect = frame + 1
        if first and start_seconds is not None:
            # p is a keyframe chosen by the caller; drop output before the requested time
            frame = (p.pts + ancle.FRAME) // ancle.FRAME
            want = int(start_seconds * track.sample_rate)
            dec.seek_reset(frame, max(0, want - frame * ancle.FRAME))
        first = False
        pcm, status = dec.decode(p.data, max_layers)
        if len(pcm):
            out.append(pcm)
    if not out:
        return np.zeros((0, track.channels), np.float32)
    return np.concatenate(out)
