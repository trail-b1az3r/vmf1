"""vmf1 — create, inspect, verify and play VMF1 files.

  vmf1 backends                                   list video back ends and whether they work here
  vmf1 encode IN OUT.vmf1 --video av1-sw ...      encode a video file to VMF1
  vmf1 info FILE.vmf1                             show tracks, sizes and bitrates
  vmf1 verify FILE.vmf1                           check checksums, timestamps and decodability
  vmf1 export FILE.vmf1 OUT.mkv                   video stream copy + decoded audio, for any player
  vmf1 demux FILE.vmf1 --video OUT --audio OUT.ancl
  vmf1 play FILE.vmf1                             play with ffplay (AV2 through avmdec)
"""
from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import ancle  # noqa: E402

from . import audio, mkv, video  # noqa: E402
from .container import (CODEC_ANCLE, CODEC_AV1, CODEC_AV2, CODEC_HEVC, TRACK_AUDIO, TRACK_VIDEO, Header, Reader,  # noqa: E402
                        Track, Writer)

CODEC_NAMES = {CODEC_AV1: "AV1", CODEC_AV2: "AV2", CODEC_HEVC: "HEVC", CODEC_ANCLE: "ANCLE"}


def cmd_backends(a):
    for fam in video.BACKENDS:
        print(fam)
        for name, kind, ok, why in video.available(fam):
            print(f"  {'yes' if ok else 'no ':3s}  {name:12s} {why}")
        if fam == "av2-hw" and not any(x[2] for x in video.available(fam)):
            print("       " + video.AV2_HW_NOTE)
    print("ancle audio decoding")
    print(f"  CPU kernel   {ancle.cpu_kernel()} (all threads)")
    print("  Vulkan GPUs  (inverse MDCT with --gpu)")
    for line in ancle.list_gpus().splitlines():
        print("  " + line)


def cmd_encode(a):
    t0 = time.time()
    log = (lambda m: print("[vmf1] " + m, file=sys.stderr)) if a.verbose else (lambda m: None)
    v = video.encode(a.input, a.video, a.encoder, a.crf, a.video_bitrate, a.preset, a.gop, a.scale, log=log)
    info = video.probe_input(a.input)
    au = None
    if not a.no_audio:
        entropy = {"acm": ancle.ACM, "lm": ancle.LM, "mix": ancle.MIX}[a.audio_entropy]
        au = audio.encode(a.input, info, a.audio_quality, a.audio_bitrate * 1000 if a.audio_bitrate else None,
                          a.audio_layers, entropy, a.audio_model, a.audio_channels, a.audio_rate, log=log,
                          denoise=getattr(a, "audio_denoise", 0.0))
    tracks = [Track(0, TRACK_VIDEO, v.codec, v.timebase, v.private, v.width, v.height, v.fps, v.bit_depth,
                    encoder=v.encoder)]
    if au:
        tracks.append(Track(1, TRACK_AUDIO, CODEC_ANCLE, (1, au["sample_rate"]), au["header"],
                            sample_rate=au["sample_rate"], channels=au["channels"], pre_skip=au["pre_skip"],
                            encoder="ancle " + ancle.lib.ancle_version().decode()))
    meta = {}
    # Carry the source's tags (title, artist, album, ...) into the VMF1 header.
    skip = {"major_brand", "minor_version", "compatible_brands", "handler_name", "vendor_id", "encoder",
            "duration", "creation_time"}
    for k, val in ((info.get("format") or {}).get("tags") or {}).items():
        if k.lower() not in skip and isinstance(val, str) and len(val.encode()) < 65535:
            meta[k.lower()] = val
    meta.update({"writing_app": "vmf1 0.1.0", "source": os.path.basename(a.input)})
    if a.title:
        meta["title"] = a.title
    with open(a.output, "wb") as f:
        w = Writer(f, Header(tracks, meta))
        for p in v.packets:
            w.add(p)
        w.end_track(0)
        if au:
            for p in au["packets"]:
                w.add(p)
            w.end_track(1)
        w.close()
    size = os.path.getsize(a.output)
    vb = sum(len(p.data) for p in v.packets)
    ab = sum(len(p.data) for p in au["packets"]) if au else 0
    dur = float(info["format"].get("duration", 0) or 0)
    print(f"{a.output}: {size:,} bytes, {dur:.2f} s; video {CODEC_NAMES[v.codec]} via {v.encoder} "
          f"{vb * 8 / max(dur, 1e-9) / 1000:.0f} kbit/s" +
          (f", audio ANCLE {ab * 8 / max(dur, 1e-9) / 1000:.1f} kbit/s" if au else "") +
          f", container overhead {size - vb - ab:,} bytes; {time.time() - t0:.1f} s")



def _anle_tool():
    """The `anle` encoder: $VMF1_ANLE, this checkout's anle/build/anle, or `anle` on PATH."""
    import shutil
    cand = [os.environ.get("VMF1_ANLE"), str(Path(__file__).resolve().parents[2] / "anle" / "build" / "anle"),
            shutil.which("anle")]
    for c in cand:
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    return None


def cmd_convert(a):
    """Convert any FFmpeg-decodable media (including H.264/x264 and HEVC/x265) to ANCLE, ANLE or VMF1."""
    suffix = Path(a.output).suffix.lower()
    if suffix == ".anne":
        # ANLE (lossless). The anle tool decodes the first audio stream through FFmpeg itself and
        # writes the canonical .anne file (header, CRC'd blocks, index, PCM hash).
        tool = _anle_tool()
        if not tool:
            raise RuntimeError("the anle tool is not built; build it with: cmake -S anle -B anle/build && "
                               "cmake --build anle/build (or set VMF1_ANLE)")
        cmd = [tool, "encode", a.input, a.output, "--level", str(a.anle_level)]
        if a.audio_bits:
            cmd += ["--bits", str(a.audio_bits)]
        if a.verbose:
            print("[vmf1] " + " ".join(cmd), file=sys.stderr)
        p = subprocess.run(cmd, capture_output=True, text=True)
        if p.returncode:
            raise RuntimeError("ANLE encode failed: " + (p.stderr.strip()[-1200:] or "unknown error"))
        print(p.stderr.strip().splitlines()[-1])
        return 0
    if suffix == ".vmf1":
        # video.encode() decodes the source through FFmpeg, so H.264/x264 and
        # HEVC/x265 inputs are supported without relying on the source encoder.
        args = argparse.Namespace(
            input=a.input, output=a.output, video=a.video, encoder=a.encoder, crf=a.crf,
            video_bitrate=a.video_bitrate, preset=a.preset, gop=a.gop, scale=a.scale,
            no_audio=a.no_audio, audio_quality=a.audio_quality, audio_bitrate=a.audio_bitrate,
            audio_layers=a.audio_layers, audio_entropy=a.audio_entropy, audio_model=a.audio_model,
            audio_channels=a.audio_channels, audio_rate=a.audio_rate, title=a.title, verbose=a.verbose,
            audio_denoise=a.audio_denoise)
        return cmd_encode(args)
    if suffix not in (".ancl", ".ancls"):
        raise ValueError("output extension must be .ancl (ANCLE audio), .ancls (ANCLS, studio ANCLE audio), "
                         ".anne (ANLE lossless audio) or .vmf1 (video + ANCLE audio)")
    studio = suffix == ".ancls"  # ANCLS: error-bounded from 20.6 kHz up, see `ancle encode --help`

    # ANCLE is the audio codec/container. Decode the input audio to a temporary
    # PCM WAV, then let libancle write the canonical .ancl header, CRC pages,
    # keyframe seek index and trailer. Do not hand-roll the .ancl file layout.
    info = video.probe_input(a.input)
    audio_stream = audio.probe_audio(info)
    if audio_stream is None:
        raise RuntimeError("input has no audio stream; .ancl is an audio-only format")
    channels = int(a.audio_channels or audio_stream.get("channels") or 2)
    channels = max(1, min(8, channels))
    sample_rate = int(a.audio_rate or audio_stream.get("sample_rate") or 48000)
    if not 8000 <= sample_rate <= 384000:
        raise ValueError("ANCLE sample rate must be between 8000 and 384000 Hz")
    ffmpeg = video.ffmpeg()
    with tempfile.TemporaryDirectory(prefix="vmf1-ancl-") as tmp:
        wav = os.path.join(tmp, "decoded-audio.wav")
        cmd = [ffmpeg, "-hide_banner", "-v", "error", "-y", "-i", a.input,
               "-map", "0:a:0", "-vn", "-sn", "-dn", "-ac", str(channels),
               "-ar", str(sample_rate), "-c:a", "pcm_f32le" if studio else "pcm_s16le", wav]
        if a.verbose:
            print("[vmf1] " + " ".join(cmd), file=sys.stderr)
        p = subprocess.run(cmd, capture_output=True, text=True)
        if p.returncode:
            raise RuntimeError("FFmpeg audio decode failed: " + (p.stderr.strip()[-1200:] or "unknown error"))
        entropy = {"acm": ancle.ACM, "lm": ancle.LM, "mix": ancle.MIX}[a.audio_entropy]
        ancle.encode_wav(
            wav, a.output, quality=max(a.audio_quality, 8.0) if studio else a.audio_quality,
            bitrate=int(a.audio_bitrate * 1000) if a.audio_bitrate else 0,
            mode=ancle.ABR if a.audio_bitrate else ancle.VBR,
            entropy=entropy, model_path=a.audio_model, layers=a.audio_layers,
            denoise=0.0 if studio else a.audio_denoise, studio=studio)
    try:
        ntags = ancle.copy_tags(a.output, a.input)  # title, artist, album, cover art, ...
    except RuntimeError as e:
        ntags = 0
        print(f"[vmf1] tags not copied: {e}", file=sys.stderr)
    print(f"{a.output}: ANCLE audio, {os.path.getsize(a.output):,} bytes" + (f", {ntags} tags" if ntags else ""))
    return 0


def _bitrates(r):
    per = {}
    span = {}
    for p in r.packets():
        per[p.track_id] = per.get(p.track_id, 0) + len(p.data)
        tr = r.track(p.track_id)
        t = p.pts * tr.timebase[0] / tr.timebase[1]
        lo, hi = span.get(p.track_id, (t, t))
        span[p.track_id] = (min(lo, t), max(hi, t))
    return per, span


def cmd_info(a):
    r = Reader(a.file)
    print(f"VMF1 v1, {len(r.header.tracks)} track(s), {os.path.getsize(a.file):,} bytes")
    for k, v in r.header.meta.items():
        print(f"  {k}: {v}")
    per, span = _bitrates(r)
    for t in r.header.tracks:
        lo, hi = span.get(t.track_id, (0, 0))
        dur = max(hi - lo, 1e-9)
        line = f"  track {t.track_id}: {CODEC_NAMES.get(t.codec, t.codec)}"
        if t.kind == TRACK_VIDEO:
            fps = t.fps[0] / t.fps[1] if t.fps[1] else 0
            line += f" {t.width}x{t.height} {fps:.3f} fps"
        else:
            line += f" {t.sample_rate} Hz {t.channels} ch"
        line += f", encoder {t.encoder}, {per.get(t.track_id, 0) * 8 / dur / 1000:.1f} kbit/s, timebase {t.timebase[0]}/{t.timebase[1]}"
        print(line)
    print(f"  keyframe index: {len(r.index)} entries")


def cmd_verify(a):
    r = Reader(a.file)
    ok = True
    last = {}
    n = {}
    for p in r.packets():
        n[p.track_id] = n.get(p.track_id, 0) + 1
        if p.track_id in last and p.dts < last[p.track_id]:
            print(f"  track {p.track_id}: DTS goes backwards at {p.dts}")
            ok = False
        last[p.track_id] = p.dts
    if r.corrupt_clusters:
        print(f"  {r.corrupt_clusters} cluster(s) failed their checksum")
        ok = False
    for t in r.header.tracks:
        if t.codec == CODEC_ANCLE:
            pcm = audio.decode(t, [p for p in r.packets(tracks={t.track_id})])
            print(f"  audio track {t.track_id}: decoded {len(pcm) / t.sample_rate:.2f} s, peak {np.abs(pcm).max() if len(pcm) else 0:.3f}")
    print(f"  packets: {n}")
    print("OK" if ok else "PROBLEMS FOUND")
    return 0 if ok else 1


def _av1c_from_private(t):
    return t.codec_private


def _write_ivf(path, t, packets, fourcc):
    w, h = t.width, t.height
    tb_num, tb_den = t.timebase
    with open(path, "wb") as f:
        f.write(b"DKIF" + struct.pack("<HH4sHHIIII", 0, 32, fourcc, w, h, tb_den, tb_num, len(packets), 0))
        for p in packets:
            f.write(struct.pack("<IQ", len(p.data), p.pts) + p.data)


def _hevc_annexb(t, packets):
    """Convert length-prefixed HEVC samples + hvcC into an Annex B byte stream."""
    hv = t.codec_private
    out = bytearray()
    if len(hv) > 23:
        nls = (hv[21] & 3) + 1
        p = 23
        for _ in range(hv[22]):
            p += 1
            (cnt,) = struct.unpack_from(">H", hv, p)
            p += 2
            for _ in range(cnt):
                (ln,) = struct.unpack_from(">H", hv, p)
                p += 2
                out += b"\x00\x00\x00\x01" + hv[p:p + ln]
                p += ln
    else:
        nls = 4
    for pk in packets:
        d = pk.data
        q = 0
        while q + nls <= len(d):
            ln = int.from_bytes(d[q:q + nls], "big")
            q += nls
            out += b"\x00\x00\x00\x01" + d[q:q + ln]
            q += ln
    return bytes(out)


def cmd_demux(a):
    r = Reader(a.file)
    for t in r.header.tracks:
        pk = list(r.packets(tracks={t.track_id}))
        if t.kind == TRACK_VIDEO and a.video:
            if t.codec in (CODEC_AV1, CODEC_AV2):
                _write_ivf(a.video, t, pk, b"AV01" if t.codec == CODEC_AV1 else b"AV02")
            else:
                Path(a.video).write_bytes(_hevc_annexb(t, pk))
            print(f"video -> {a.video} ({len(pk)} packets)")
        if t.kind == TRACK_AUDIO and a.audio:
            # Rewrap the existing ANCLE packets as a standalone .ancl stream.
            _write_ancl(a.audio, t, pk)
            print(f"audio -> {a.audio} ({len(pk)} packets)")


def _write_ancl(path, t, packets):
    """Write canonical .ancl framing around already-encoded ANCLE packets.

    This mirrors AnclWriter in ancle/src/anclfile.cpp, including the seek
    index and trailer; packet payloads are copied without re-encoding.
    """
    import zlib

    def varint(value):
        out = bytearray()
        while value >= 0x80:
            out.append((value & 0x7F) | 0x80)
            value >>= 7
        out.append(value)
        return out

    with open(path, "wb") as f:
        f.write(t.codec_private)
        index = []
        i = 0
        while i < len(packets):
            j = i + 1
            # A page starts at a keyframe and ends before the next keyframe,
            # or after 255 packets (the on-disk count is one byte).
            while j < len(packets) and not packets[j].keyframe and j - i < 255:
                j += 1
            group = packets[i:j]
            first_frame = (group[0].pts + ancle.FRAME) // ancle.FRAME
            body = bytearray(struct.pack("<IBB", first_frame, len(group),
                                         1 if group[0].keyframe else 0))
            payload = bytearray()
            for packet in group:
                body += varint(len(packet.data))
                payload += packet.data
            crc = zlib.crc32(payload, zlib.crc32(body)) & 0xFFFFFFFF
            page_offset = f.tell()
            if group[0].keyframe:
                index.append((first_frame, page_offset))
            f.write(b"AnPg")
            f.write(body)
            f.write(struct.pack("<I", crc))
            f.write(payload)
            i = j

        # AnIx contains (frame index, byte offset) pairs for every keyframe page.
        index_offset = f.tell()
        f.write(b"AnIx")
        f.write(struct.pack("<I", len(index)))
        for frame, offset in index:
            f.write(struct.pack("<QQ", frame, offset))
        f.write(struct.pack("<Q", index_offset))
        f.write(b"AnEd")



def cmd_export(a):
    r = Reader(a.file)
    vt = next((t for t in r.header.tracks if t.kind == TRACK_VIDEO), None)
    at = next((t for t in r.header.tracks if t.kind == TRACK_AUDIO), None)
    if vt and vt.codec == CODEC_AV2:
        sys.exit("AV2 has no Matroska mapping that players understand yet; use `vmf1 demux` (IVF) or `vmf1 play`.")
    tracks = []
    if vt:
        tracks.append({"number": 1, "kind": "video", "codec": "V_AV1" if vt.codec == CODEC_AV1 else "V_MPEGH/ISO/HEVC",
                       "private": vt.codec_private, "width": vt.width, "height": vt.height})
    if at:
        tracks.append({"number": 2, "kind": "audio", "codec": "A_PCM/FLOAT/IEEE", "sample_rate": at.sample_rate,
                       "channels": at.channels, "bit_depth": 32})
    w = mkv.Writer(a.output, tracks)
    if vt:
        n, d = vt.timebase
        for p in r.packets(tracks={vt.track_id}):
            w.add(1, round(p.pts * n * 1000 / d), p.keyframe, p.data, dts_ms=round(p.dts * n * 1000 / d))
    if at:
        pcm = audio.decode(at, list(r.packets(tracks={at.track_id})), a.audio_layers)
        blk = 1024
        for i in range(0, len(pcm), blk):
            w.add(2, round(i * 1000 / at.sample_rate), True, pcm[i:i + blk].astype("<f4").tobytes())
    w.close()
    print(f"{a.output}: written ({'video stream copy' if vt else 'no video'}{', decoded ANCLE audio' if at else ''})")


def cmd_play(a):
    r = Reader(a.file)
    vt = next((t for t in r.header.tracks if t.kind == TRACK_VIDEO), None)
    with tempfile.TemporaryDirectory(prefix="vmf1-play-") as tmp:
        if vt and vt.codec == CODEC_AV2:
            ivf = os.path.join(tmp, "v.ivf")
            _write_ivf(ivf, vt, list(r.packets(tracks={vt.track_id})), b"AV02")
            dec = video._tool("avmdec")
            if not dec:
                sys.exit("playing AV2 needs avmdec (AVM reference decoder); see docs/BUILDING.md")
            y4m = os.path.join(tmp, "v.y4m")
            subprocess.run([dec, "--y4m", "-o", y4m, ivf], check=True)
            at = next((t for t in r.header.tracks if t.kind == TRACK_AUDIO), None)
            cmd = ["ffplay", "-autoexit", y4m]
            if at:
                import soundfile as sf
                wav = os.path.join(tmp, "a.wav")
                sf.write(wav, audio.decode(at, list(r.packets(tracks={at.track_id}))), at.sample_rate, subtype="FLOAT")
                out = os.path.join(tmp, "p.mkv")
                subprocess.run(["ffmpeg", "-v", "error", "-i", y4m, "-i", wav, "-c:v", "ffv1", "-c:a", "copy", out], check=True)
                cmd = ["ffplay", "-autoexit", out]
            subprocess.run(cmd)
            return
        out = os.path.join(tmp, "p.mkv")
        cmd_export(argparse.Namespace(file=a.file, output=out, audio_layers=0))
        subprocess.run(["ffplay", "-autoexit", out])


def main(argv=None):
    ap = argparse.ArgumentParser(prog="vmf1", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("backends")
    e = sub.add_parser("encode")
    e.add_argument("input")
    e.add_argument("output")
    e.add_argument("--video", default="av1-sw", choices=list(video.BACKENDS))
    e.add_argument("--encoder", help="force one encoder of the back end, e.g. libaom-av1, av1_nvenc, avmenc")
    e.add_argument("--crf", type=int, help="quality (crf / cq / qp, encoder specific scale)")
    e.add_argument("--video-bitrate", type=int, help="target video bitrate in bit/s")
    e.add_argument("--preset", type=int, help="speed preset (encoder specific)")
    e.add_argument("--gop", type=int, help="maximum keyframe interval in frames")
    e.add_argument("--scale", help="scale filter argument, e.g. 1280:-2")
    e.add_argument("--no-audio", action="store_true")
    e.add_argument("--audio-quality", type=float, default=6.0)
    e.add_argument("--audio-bitrate", type=float, help="ANCLE ABR in kbit/s")
    e.add_argument("--audio-layers", type=int, default=1)
    e.add_argument("--audio-entropy", choices=["acm", "lm", "mix"], default="mix")
    e.add_argument("--audio-denoise", type=float, default=0.0,
                   help="ANCLE noise reduction 1..10 before coding (default off); saves size, changes the sound")
    e.add_argument("--audio-model", help="ANCLE-LM model file (.anlm)")
    e.add_argument("--audio-channels", type=int)
    e.add_argument("--audio-rate", type=int)
    e.add_argument("--title")
    e.add_argument("-v", "--verbose", action="store_true")

    c = sub.add_parser("convert", help="convert H.264/H.265 video or .m4a/other audio to .ancl, .ancls, .anne or .vmf1")
    c.add_argument("input")
    c.add_argument("output")
    c.add_argument("--video", default="av1-sw", choices=list(video.BACKENDS))
    c.add_argument("--encoder")
    c.add_argument("--crf", type=int)
    c.add_argument("--video-bitrate", type=int)
    c.add_argument("--preset", type=int)
    c.add_argument("--gop", type=int)
    c.add_argument("--scale")
    c.add_argument("--no-audio", action="store_true")
    c.add_argument("--audio-quality", type=float, default=6.0)
    c.add_argument("--audio-bitrate", type=float)
    c.add_argument("--audio-layers", type=int, default=1)
    c.add_argument("--audio-entropy", choices=["acm", "lm", "mix"], default="mix")
    c.add_argument("--audio-denoise", type=float, default=0.0,
                   help="ANCLE noise reduction 1..10 before coding (default off); saves size, changes the sound")
    c.add_argument("--audio-model")
    c.add_argument("--audio-channels", type=int)
    c.add_argument("--audio-rate", type=int)
    c.add_argument("--anle-level", type=int, default=0, help=".anne output: 0 lossless, 1..9 nearly lossless")
    c.add_argument("--audio-bits", type=int, choices=[16, 24, 32],
                   help=".anne output: bit depth to decode the source to (default: the source's; 16 for AAC)")
    c.add_argument("--title")
    c.add_argument("-v", "--verbose", action="store_true")

    i = sub.add_parser("info"); i.add_argument("file")
    v = sub.add_parser("verify"); v.add_argument("file")
    x = sub.add_parser("export"); x.add_argument("file"); x.add_argument("output"); x.add_argument("--audio-layers", type=int, default=0)
    d = sub.add_parser("demux"); d.add_argument("file"); d.add_argument("--video"); d.add_argument("--audio")
    p = sub.add_parser("play"); p.add_argument("file")
    a = ap.parse_args(argv)
    try:
        return {"backends": cmd_backends, "encode": cmd_encode, "convert": cmd_convert, "info": cmd_info, "verify": cmd_verify,
                "export": cmd_export, "demux": cmd_demux, "play": cmd_play}[a.cmd](a) or 0
    except (RuntimeError, ValueError) as ex:
        print(f"vmf1: error: {ex}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
