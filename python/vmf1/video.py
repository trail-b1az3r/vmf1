"""VMF1 video back ends: software AV1, hardware AV1, software AV2, hardware AV2, software HEVC
and hardware HEVC. Every back end produces a list of packets in decode order plus the codec
configuration record; the container does not care which encoder made them."""
from __future__ import annotations

import json
import os
import shutil
import struct
import subprocess
import tempfile
from dataclasses import dataclass

from . import mkv
from .container import CODEC_AV1, CODEC_AV2, CODEC_HEVC, FLAG_KEY, Packet

# family -> ordered list of (name, kind, how) ; kind: "ffmpeg" encoder name or an external CLI
BACKENDS = {
    "av1-sw": [("libsvtav1", "ffmpeg"), ("libaom-av1", "ffmpeg"), ("librav1e", "ffmpeg")],
    "av1-hw": [("av1_nvenc", "ffmpeg"), ("av1_qsv", "ffmpeg"), ("av1_vaapi", "ffmpeg"), ("av1_amf", "ffmpeg")],
    "av2-sw": [("svtav2", "cli"), ("avmenc", "cli")],
    "av2-hw": [("av2_nvenc", "ffmpeg"), ("av2_qsv", "ffmpeg"), ("av2_vaapi", "ffmpeg")],
    "hevc-sw": [("libx265", "ffmpeg")],
    "hevc-hw": [("hevc_nvenc", "ffmpeg"), ("hevc_qsv", "ffmpeg"), ("hevc_vaapi", "ffmpeg"), ("hevc_amf", "ffmpeg")],
}
CODEC_OF = {"av1": CODEC_AV1, "av2": CODEC_AV2, "hevc": CODEC_HEVC}

AV2_HW_NOTE = ("No AV2 hardware encoder was found: this FFmpeg build has no av2_nvenc, av2_qsv or av2_vaapi "
               "encoder. The back end is wired up and will use one as soon as FFmpeg exposes it under one of "
               "those names; until then use --video av2-sw.")


@dataclass
class VideoResult:
    codec: bytes
    encoder: str
    packets: list
    private: bytes
    width: int
    height: int
    timebase: tuple
    fps: tuple
    bit_depth: int = 8


def _tool(name):
    env = {"avmenc": "VMF1_AVMENC", "avmdec": "VMF1_AVMDEC", "svtav2": "VMF1_SVTAV2", "ffmpeg": "VMF1_FFMPEG"}
    if env.get(name) and os.environ.get(env[name]):
        return os.environ[env[name]]
    return shutil.which(name)


def ffmpeg():
    f = _tool("ffmpeg")
    if not f:
        raise RuntimeError("ffmpeg is required (install it with your package manager)")
    return f


_enc_cache = {}


def ffmpeg_has_encoder(name):
    if "list" not in _enc_cache:
        out = subprocess.run([ffmpeg(), "-hide_banner", "-encoders"], capture_output=True, text=True).stdout
        _enc_cache["list"] = {l.split()[1] for l in out.splitlines() if len(l.split()) > 1 and l.startswith(" ")}
    return name in _enc_cache["list"]


def hw_args(encoder):
    """Extra ffmpeg arguments needed to drive a hardware encoder."""
    if encoder.endswith("_vaapi"):
        dev = os.environ.get("VMF1_VAAPI_DEVICE", "/dev/dri/renderD128")
        return ["-vaapi_device", dev], ["-vf", "format=nv12,hwupload"]
    if encoder.endswith("_qsv"):
        return ["-init_hw_device", "qsv=hw", "-filter_hw_device", "hw"], ["-vf", "format=nv12,hwupload=extra_hw_frames=64"]
    return [], []


def probe_encoder(name, kind):
    """Checks that an encoder really works here (a hardware encoder also needs the GPU and driver)."""
    if kind == "cli":
        return _tool(name) is not None, ("found" if _tool(name) else "not installed")
    if not ffmpeg_has_encoder(name):
        return False, "not in this ffmpeg build"
    pre, vf = hw_args(name)
    cmd = [ffmpeg(), "-hide_banner", "-v", "error", *pre, "-f", "lavfi", "-i", "testsrc2=size=256x144:rate=30",
           "-frames:v", "3", *vf, "-c:v", name, "-f", "null", "-"]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    if p.returncode == 0:
        return True, "works"
    msg = (p.stderr.strip().splitlines() or ["failed"])[-1]
    return False, msg[:160]


def available(family):
    out = []
    for name, kind in BACKENDS[family]:
        ok, why = probe_encoder(name, kind)
        out.append((name, kind, ok, why))
    return out


def probe_input(path):
    p = subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-show_format", "-of", "json", path],
                       capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"cannot read {path}: {p.stderr.strip()}")
    return json.loads(p.stdout)


def _rate_args(encoder, quality, bitrate, preset):
    a = []
    if bitrate:
        a += ["-b:v", str(bitrate)]
        if encoder == "libaom-av1":
            a += ["-cpu-used", str(preset if preset is not None else 6), "-row-mt", "1"]
        elif encoder == "libsvtav1":
            a += ["-preset", str(preset if preset is not None else 8)]
        return a
    q = quality
    if encoder == "libsvtav1":
        a += ["-crf", str(q if q is not None else 35), "-preset", str(preset if preset is not None else 8)]
    elif encoder == "libaom-av1":
        a += ["-crf", str(q if q is not None else 32), "-b:v", "0", "-cpu-used", str(preset if preset is not None else 6),
              "-row-mt", "1"]
    elif encoder == "librav1e":
        a += ["-qp", str(int((q if q is not None else 32) * 255 / 63)), "-speed", str(preset if preset is not None else 8)]
    elif encoder == "libx265":
        a += ["-crf", str(q if q is not None else 26), "-preset", ["ultrafast", "superfast", "veryfast", "faster", "fast",
              "medium", "slow", "slower", "veryslow"][min(8, preset if preset is not None else 5)], "-x265-params", "log-level=error"]
    elif encoder.endswith("_nvenc"):
        a += ["-rc", "vbr", "-cq", str(q if q is not None else 30), "-b:v", "0"]
    elif encoder.endswith("_qsv"):
        a += ["-global_quality", str(q if q is not None else 28)]
    elif encoder.endswith("_vaapi"):
        a += ["-rc_mode", "CQP", "-qp", str(q if q is not None else 28)]
    elif encoder.endswith("_amf"):
        a += ["-rc", "cqp", "-qp_i", str(q if q is not None else 28), "-qp_p", str(q if q is not None else 28)]
    return a


def _dts_from_pts(pts_list):
    """Matroska stores PTS only. Rebuild a valid monotonic DTS sequence (decode order is file order)."""
    s = sorted(pts_list)
    shift = max(0, max(sp - p for sp, p in zip(s, pts_list))) if pts_list else 0
    return [sp - shift for sp in s]


def _encode_ffmpeg(src, encoder, family, quality, bitrate, preset, gop, scale, extra, tmp, log):
    out = os.path.join(tmp, "v.mkv")
    pre, vf = hw_args(encoder)
    vf_chain = []
    if scale:
        vf_chain.append(f"scale={scale}")
    if vf:
        vf_chain.append(vf[1])
    cmd = [ffmpeg(), "-hide_banner", "-v", "error", "-stats", "-y", *pre, "-i", src, "-map", "0:v:0", "-an", "-sn", "-dn"]
    if vf_chain:
        cmd += ["-vf", ",".join(vf_chain)]
    cmd += ["-c:v", encoder, *_rate_args(encoder, quality, bitrate, preset)]
    if gop:
        cmd += ["-g", str(gop)]
    cmd += list(extra or [])
    cmd += ["-f", "matroska", out]
    log(" ".join(cmd))
    p = subprocess.run(cmd, stderr=subprocess.PIPE, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"{encoder} failed: {p.stderr.strip()[-500:]}")
    tracks, scale_ns, pk = mkv.read(out)
    vt = next(t for t in tracks.values() if t.get("type") == 1)
    num = vt["number"]
    pk = [x for x in pk if x[0] == num]
    pts = [x[1] for x in pk]
    dts = _dts_from_pts(pts)
    packets = []
    for i, (tn, t, key, data) in enumerate(pk):
        dur = (pts[i + 1] - pts[i]) if i + 1 < len(pk) and pts[i + 1] > pts[i] else 0
        packets.append(Packet(0, t, dts[i], max(0, dur), data, FLAG_KEY if key else 0))
    return packets, vt.get("private", b""), vt.get("width", 0), vt.get("height", 0), (scale_ns, 1_000_000_000)


def _read_ivf(path):
    with open(path, "rb") as f:
        b = f.read()
    if b[:4] != b"DKIF":
        raise RuntimeError("encoder output is not IVF")
    hl = struct.unpack_from("<H", b, 6)[0]
    w, h, rate, scale = struct.unpack_from("<HHII", b, 12)
    p = hl
    frames = []
    while p + 12 <= len(b):
        size, pts = struct.unpack_from("<IQ", b, p)
        frames.append((pts, bytes(b[p + 12:p + 12 + size])))
        p += 12 + size
    return frames, w, h, (scale, rate)


def _av2_key(data):
    """True if a temporal unit carries a sequence header (OBU type 1), which AV2 encoders emit with
    every key frame by default."""
    p = 0
    while p < len(data):
        hdr = data[p]
        t = (hdr >> 3) & 0xF
        has_ext = (hdr >> 2) & 1
        has_size = (hdr >> 1) & 1
        q = p + 1 + has_ext
        if not has_size:
            return t == 1
        size, sh = 0, 0
        while q < len(data):
            c = data[q]
            q += 1
            size |= (c & 0x7F) << sh
            sh += 7
            if not c & 0x80:
                break
        if t == 1:
            return True
        p = q + size
    return False


def _encode_av2(src, tool, quality, bitrate, preset, gop, scale, info, tmp, log):
    vs = next(s for s in info["streams"] if s["codec_type"] == "video")
    fr = vs.get("avg_frame_rate") or vs.get("r_frame_rate") or "30/1"
    num, den = (int(x) for x in fr.split("/"))
    if num == 0:
        num, den = 30, 1
    y4m = os.path.join(tmp, "in.y4m")
    vf = ["-vf", f"scale={scale}"] if scale else []
    subprocess.run([ffmpeg(), "-v", "error", "-y", "-i", src, "-map", "0:v:0", *vf, "-pix_fmt", "yuv420p", "-f",
                    "yuv4mpegpipe", "-strict", "-1", y4m], check=True)
    out = os.path.join(tmp, "v.ivf")
    exe = _tool(tool)
    if tool == "avmenc":
        cmd = [exe, "--good", f"--cpu-used={preset if preset is not None else 6}", "--ivf", f"--fps={num}/{den}",
               "--threads=4"]
        if bitrate:
            cmd += ["--end-usage=vbr", f"--target-bitrate={bitrate // 1000}"]
        else:
            cmd += ["--end-usage=q", f"--qp={quality if quality is not None else 160}"]
        if gop:
            cmd += [f"--kf-max-dist={gop}"]
        cmd += ["-o", out, y4m]
    else:  # svtav2 (SVT-AV2 0.1 release candidate CLI; options mirror SVT-AV1)
        cmd = [exe, "-i", y4m, "-b", out, "--preset", str(preset if preset is not None else 8)]
        if bitrate:
            cmd += ["--rc", "1", "--tbr", str(bitrate // 1000)]
        else:
            cmd += ["--crf", str(quality if quality is not None else 35)]
        if gop:
            cmd += ["--keyint", str(gop)]
    log(" ".join(cmd))
    p = subprocess.run(cmd, stderr=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"{tool} failed: {(p.stderr or p.stdout).strip()[-500:]}")
    frames, w, h, tb = _read_ivf(out)
    packets = []
    for i, (pts, data) in enumerate(frames):
        dur = frames[i + 1][0] - pts if i + 1 < len(frames) else 1
        packets.append(Packet(0, pts, pts, max(0, dur), data, FLAG_KEY if (i == 0 or _av2_key(data)) else 0))
    return packets, b"", w, h, tb, (num, den)


def encode(src, family, encoder=None, quality=None, bitrate=None, preset=None, gop=None, scale=None, extra=None,
           log=print) -> VideoResult:
    if family not in BACKENDS:
        raise ValueError(f"unknown video back end {family}; choose one of {', '.join(BACKENDS)}")
    info = probe_input(src)
    if not any(s["codec_type"] == "video" for s in info["streams"]):
        raise RuntimeError("the input has no video stream")
    cands = [(n, k) for n, k in BACKENDS[family] if encoder is None or n == encoder]
    if not cands:
        raise ValueError(f"{encoder} is not a {family} encoder")
    errors = []
    chosen = None
    for name, kind in cands:
        ok, why = probe_encoder(name, kind)
        if ok:
            chosen = (name, kind)
            break
        errors.append(f"{name}: {why}")
    if not chosen:
        msg = f"no working {family} encoder here ({'; '.join(errors)})"
        if family == "av2-hw":
            msg += ". " + AV2_HW_NOTE
        raise RuntimeError(msg)
    name, kind = chosen
    vs = next(s for s in info["streams"] if s["codec_type"] == "video")
    fr = vs.get("avg_frame_rate") or "0/1"
    fn, fd = (int(x) for x in fr.split("/"))
    with tempfile.TemporaryDirectory(prefix="vmf1-") as tmp:
        if family.startswith("av2"):
            if kind == "cli":
                packets, priv, w, h, tb, fps = _encode_av2(src, name, quality, bitrate, preset, gop, scale, info, tmp, log)
            else:
                packets, priv, w, h, tb = _encode_ffmpeg(src, name, family, quality, bitrate, preset, gop, scale, extra,
                                                         tmp, log)
                fps = (fn, fd)
        else:
            packets, priv, w, h, tb = _encode_ffmpeg(src, name, family, quality, bitrate, preset, gop, scale, extra, tmp, log)
            fps = (fn, fd)
    codec = CODEC_OF[family.split("-")[0]]
    return VideoResult(codec, name, packets, priv, w, h, tb, fps)
