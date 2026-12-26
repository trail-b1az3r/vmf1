"""Minimal Matroska (EBML) reader and writer, used to take encoded video packets out of ffmpeg
and to export VMF1 files for ordinary players. Only what VMF1 needs is implemented."""
from __future__ import annotations

import struct

ID_EBML = 0x1A45DFA3
ID_SEGMENT = 0x18538067
ID_INFO = 0x1549A966
ID_TIMECODESCALE = 0x2AD7B1
ID_TRACKS = 0x1654AE6B
ID_TRACKENTRY = 0xAE
ID_TRACKNUMBER = 0xD7
ID_TRACKUID = 0x73C5
ID_TRACKTYPE = 0x83
ID_CODECID = 0x86
ID_CODECPRIVATE = 0x63A2
ID_VIDEO = 0xE0
ID_PIXELWIDTH = 0xB0
ID_PIXELHEIGHT = 0xBA
ID_AUDIO = 0xE1
ID_SAMPLINGFREQ = 0xB5
ID_CHANNELS = 0x9F
ID_BITDEPTH = 0x6264
ID_DEFAULTDURATION = 0x23E383
ID_CLUSTER = 0x1F43B675
ID_TIMECODE = 0xE7
ID_SIMPLEBLOCK = 0xA3
ID_BLOCKGROUP = 0xA0
ID_BLOCK = 0xA1
ID_BLOCKDURATION = 0x9B
ID_REFERENCEBLOCK = 0xFB

MASTERS = {ID_SEGMENT, ID_INFO, ID_TRACKS, ID_TRACKENTRY, ID_VIDEO, ID_AUDIO, ID_CLUSTER, ID_BLOCKGROUP}


def _read_id(b, p):
    c = b[p]
    n = 1
    mask = 0x80
    while n <= 4 and not c & mask:
        mask >>= 1
        n += 1
    return int.from_bytes(b[p:p + n], "big"), p + n


def _read_size(b, p):
    c = b[p]
    n = 1
    mask = 0x80
    while n <= 8 and not c & mask:
        mask >>= 1
        n += 1
    v = c & (mask - 1)
    for i in range(1, n):
        v = (v << 8) | b[p + i]
    unknown = v == (1 << (7 * n)) - 1
    return (None if unknown else v), p + n


def _uint(b):
    return int.from_bytes(b, "big") if b else 0


def read(path):
    """Returns (tracks: {number: dict}, timecode_scale_ns, packets: [(track, pts_ticks, keyframe, data)])."""
    with open(path, "rb") as f:
        b = f.read()
    tracks, packets = {}, []
    scale = 1_000_000

    def walk(p, end, ctx):
        nonlocal scale
        while p < end:
            eid, p2 = _read_id(b, p)
            size, p3 = _read_size(b, p2)
            e_end = end if size is None else p3 + size
            if eid in MASTERS:
                if eid == ID_TRACKENTRY:
                    t = {}
                    walk(p3, e_end, {"track": t})
                    tracks[t.get("number")] = t
                elif eid == ID_CLUSTER:
                    walk(p3, e_end, {"cluster": {"tc": 0}})
                elif eid == ID_BLOCKGROUP:
                    g = {"ref": False}
                    walk(p3, e_end, {**ctx, "group": g})
                    if "block" in g:
                        tn, rel, data = g["block"]
                        packets.append((tn, ctx["cluster"]["tc"] + rel, not g["ref"], data))
                else:
                    walk(p3, e_end, ctx)
            else:
                data = b[p3:e_end]
                t = ctx.get("track")
                if eid == ID_TIMECODESCALE:
                    scale = _uint(data)
                elif t is not None:
                    if eid == ID_TRACKNUMBER: t["number"] = _uint(data)
                    elif eid == ID_CODECID: t["codec"] = data.decode("ascii", "replace")
                    elif eid == ID_CODECPRIVATE: t["private"] = bytes(data)
                    elif eid == ID_PIXELWIDTH: t["width"] = _uint(data)
                    elif eid == ID_PIXELHEIGHT: t["height"] = _uint(data)
                    elif eid == ID_TRACKTYPE: t["type"] = _uint(data)
                    elif eid == ID_DEFAULTDURATION: t["default_duration"] = _uint(data)
                elif eid == ID_TIMECODE and "cluster" in ctx:
                    ctx["cluster"]["tc"] = _uint(data)
                elif eid in (ID_SIMPLEBLOCK, ID_BLOCK):
                    tn, q = _read_size(b, p3)
                    rel = struct.unpack(">h", b[q:q + 2])[0]
                    flags = b[q + 2]
                    if flags & 0x06:
                        raise ValueError("laced Matroska blocks are not supported")
                    payload = bytes(b[q + 3:e_end])
                    if eid == ID_SIMPLEBLOCK:
                        packets.append((tn, ctx["cluster"]["tc"] + rel, bool(flags & 0x80), payload))
                    else:
                        ctx["group"]["block"] = (tn, rel, payload)
                elif eid == ID_REFERENCEBLOCK and "group" in ctx:
                    ctx["group"]["ref"] = True
            p = e_end

    walk(0, len(b), {})
    return tracks, scale, packets


# ------------------------------------------------------------------------------ writer

def _id_bytes(eid):
    n = (eid.bit_length() + 7) // 8
    return eid.to_bytes(n, "big")


def _size_bytes(n):
    for length in range(1, 9):
        if n < (1 << (7 * length)) - 1:
            return (n | (1 << (7 * length))).to_bytes(length, "big")
    raise ValueError("element too large")


def el(eid, payload: bytes):
    return _id_bytes(eid) + _size_bytes(len(payload)) + payload


def el_uint(eid, v):
    n = max(1, (v.bit_length() + 7) // 8)
    return el(eid, v.to_bytes(n, "big"))


def el_float(eid, v):
    return el(eid, struct.pack(">d", v))


def el_str(eid, s):
    return el(eid, s.encode("utf-8"))


class Writer:
    """Writes a Matroska file with a video track and/or a PCM float audio track.
    Timestamps are in milliseconds."""

    def __init__(self, path, tracks):
        self.f = open(path, "wb")
        self.f.write(el(ID_EBML, el_uint(0x4286, 1) + el_uint(0x42F7, 1) + el_uint(0x42F2, 4) + el_uint(0x42F3, 8) +
                        el_str(0x4282, "matroska") + el_uint(0x4287, 4) + el_uint(0x4285, 2)))
        # Segment with unknown size: players handle it, and we can stream clusters out.
        self.f.write(_id_bytes(ID_SEGMENT) + b"\x01\xff\xff\xff\xff\xff\xff\xff")
        self.f.write(el(ID_INFO, el_uint(ID_TIMECODESCALE, 1_000_000) + el_str(0x4D80, "vmf1") + el_str(0x5741, "vmf1")))
        entries = b""
        for t in tracks:
            body = el_uint(ID_TRACKNUMBER, t["number"]) + el_uint(ID_TRACKUID, t["number"]) + \
                el_uint(ID_TRACKTYPE, 1 if t["kind"] == "video" else 2) + el_str(ID_CODECID, t["codec"])
            if t.get("private"):
                body += el(ID_CODECPRIVATE, t["private"])
            if t["kind"] == "video":
                body += el(ID_VIDEO, el_uint(ID_PIXELWIDTH, t["width"]) + el_uint(ID_PIXELHEIGHT, t["height"]))
            else:
                body += el(ID_AUDIO, el_float(ID_SAMPLINGFREQ, float(t["sample_rate"])) +
                           el_uint(ID_CHANNELS, t["channels"]) + el_uint(ID_BITDEPTH, t.get("bit_depth", 32)))
            entries += el(ID_TRACKENTRY, body)
        self.f.write(el(ID_TRACKS, entries))
        self.blocks = []

    def add(self, track, pts_ms, keyframe, data, dts_ms=None):
        # Blocks are stored in decode order (DTS); the block timestamp is the PTS.
        self.blocks.append((pts_ms if dts_ms is None else dts_ms, len(self.blocks), pts_ms, track, keyframe, data))

    def close(self):
        self.blocks.sort(key=lambda x: (x[0], x[1]))
        self.blocks = [(b[2], b[3], b[4], b[5], b[0]) for b in self.blocks]
        i = 0
        while i < len(self.blocks):
            base = min(b[0] for b in self.blocks[i:i + 64])
            base = max(0, base)
            body = el_uint(ID_TIMECODE, base)
            while i < len(self.blocks) and self.blocks[i][4] - base < 30000 and self.blocks[i][0] - base >= -32000:
                pts, tn, key, data, _dts = self.blocks[i]
                rel = pts - base
                body += el(ID_SIMPLEBLOCK, _size_bytes(tn) + struct.pack(">hB", rel, 0x80 if key else 0) + data)
                i += 1
            self.f.write(el(ID_CLUSTER, body))
        self.f.close()
