"""VMF1 container: reader and writer.

Layout (all integers little-endian; see docs/VMF1_FORMAT.md for the full specification):

    FileHeader   "VMF1" u16 version u16 flags u32 header_size, then
                 u8 track_count, Track[track_count], u32 meta_count, (str key, str value)*,
                 u32 crc32 (of everything before it)
    Cluster*     "VMCL" u32 payload_size u32 crc32(payload) payload
                 payload = varint packet_count, Packet*
                 Packet  = u8 track_id, u8 flags, zigzag varint pts_delta, zigzag varint (pts - dts),
                           varint duration, varint size, bytes[size]
                 pts_delta is relative to the previous packet of the same track in this cluster
                 (absolute for the first one).
    Index        "VMIX" u32 count, (u8 track, u8 flags, i64 pts, u64 cluster_offset)*
    Trailer      "VMED" u64 index_offset u32 crc32(index)
"""
from __future__ import annotations

import io
import struct
import zlib
from dataclasses import dataclass, field

MAGIC = b"VMF1"
VERSION = 1

TRACK_VIDEO = 1
TRACK_AUDIO = 2

# Codec identifiers (four bytes in the file).
CODEC_AV1 = b"av01"
CODEC_AV2 = b"av02"
CODEC_HEVC = b"hvc1"
CODEC_ANCLE = b"ancl"

FLAG_KEY = 1
FLAG_DISCARDABLE = 2


def crc32(b: bytes, c: int = 0) -> int:
    return zlib.crc32(b, c) & 0xFFFFFFFF


def put_varint(b: bytearray, v: int):
    if v < 0:
        raise ValueError("varint must be >= 0")
    while v >= 0x80:
        b.append((v & 0x7F) | 0x80)
        v >>= 7
    b.append(v)


def get_varint(buf, pos):
    v, shift = 0, 0
    while True:
        if pos >= len(buf) or shift > 63:
            raise ValueError("bad varint")
        c = buf[pos]
        pos += 1
        v |= (c & 0x7F) << shift
        shift += 7
        if not c & 0x80:
            return v, pos


def zz(v):
    return (v << 1) ^ (v >> 63)


def unzz(v):
    return (v >> 1) ^ -(v & 1)


def _put_str(b: bytearray, s: str):
    e = s.encode("utf-8")
    b += struct.pack("<H", len(e))
    b += e


def _get_str(buf, pos):
    (n,) = struct.unpack_from("<H", buf, pos)
    pos += 2
    return bytes(buf[pos:pos + n]).decode("utf-8"), pos + n


@dataclass
class Track:
    track_id: int
    kind: int                      # TRACK_VIDEO / TRACK_AUDIO
    codec: bytes                   # CODEC_*
    timebase: tuple[int, int]      # (num, den): one tick = num/den seconds
    codec_private: bytes = b""
    # video
    width: int = 0
    height: int = 0
    fps: tuple[int, int] = (0, 1)
    bit_depth: int = 8
    chroma: int = 0                # 0 = 4:2:0, 1 = 4:2:2, 2 = 4:4:4, 3 = mono
    color: tuple[int, int, int, int] = (2, 2, 2, 0)  # primaries, transfer, matrix, full_range (ITU-T H.273)
    # audio
    sample_rate: int = 0
    channels: int = 0
    pre_skip: int = 0
    # common
    language: str = "und"
    name: str = ""
    default: bool = True
    encoder: str = ""              # which encoder/backend produced it (informational)

    def pack(self) -> bytes:
        b = bytearray()
        b += struct.pack("<BB4sII", self.track_id, self.kind, self.codec, self.timebase[0], self.timebase[1])
        b += struct.pack("<I", len(self.codec_private)) + self.codec_private
        b += struct.pack("<HHIIBB4B", self.width, self.height, self.fps[0], self.fps[1], self.bit_depth, self.chroma,
                         *self.color)
        b += struct.pack("<IBI", self.sample_rate, self.channels, self.pre_skip)
        b += self.language.encode("ascii")[:3].ljust(3, b" ")
        _put_str(b, self.name)
        _put_str(b, self.encoder)
        b += struct.pack("<B", 1 if self.default else 0)
        return struct.pack("<I", len(b)) + bytes(b)

    @staticmethod
    def unpack(buf, pos):
        (n,) = struct.unpack_from("<I", buf, pos)
        pos += 4
        end = pos + n
        tid, kind, codec, tn, td = struct.unpack_from("<BB4sII", buf, pos)
        pos += 14
        (cpl,) = struct.unpack_from("<I", buf, pos)
        pos += 4
        cp = bytes(buf[pos:pos + cpl])
        pos += cpl
        w, h, fn, fd, bd, ch, c0, c1, c2, c3 = struct.unpack_from("<HHIIBB4B", buf, pos)
        pos += 18
        sr, chans, ps = struct.unpack_from("<IBI", buf, pos)
        pos += 9
        lang = bytes(buf[pos:pos + 3]).decode("ascii").strip() or "und"
        pos += 3
        name, pos = _get_str(buf, pos)
        enc, pos = _get_str(buf, pos)
        default = buf[pos] != 0
        t = Track(tid, kind, codec, (tn, td), cp, w, h, (fn, fd), bd, ch, (c0, c1, c2, c3), sr, chans, ps, lang, name,
                  default, enc)
        return t, end


@dataclass
class Packet:
    track_id: int
    pts: int
    dts: int
    duration: int
    data: bytes
    flags: int = 0

    @property
    def keyframe(self):
        return bool(self.flags & FLAG_KEY)


@dataclass
class Header:
    tracks: list[Track] = field(default_factory=list)
    meta: dict[str, str] = field(default_factory=dict)
    flags: int = 0

    def pack(self) -> bytes:
        body = bytearray()
        body += struct.pack("<B", len(self.tracks))
        for t in self.tracks:
            body += t.pack()
        body += struct.pack("<I", len(self.meta))
        for k, v in self.meta.items():
            _put_str(body, k)
            _put_str(body, v)
        size = 4 + 2 + 2 + 4 + len(body) + 4
        b = bytearray(MAGIC + struct.pack("<HHI", VERSION, self.flags, size)) + body
        b += struct.pack("<I", crc32(bytes(b)))
        return bytes(b)


class Writer:
    """Muxes packets from several tracks into a VMF1 file. Packets must be added in decode
    order per track; the writer interleaves tracks by DTS (in seconds) within clusters."""

    def __init__(self, f, header: Header, cluster_seconds=1.0, cluster_bytes=1 << 20):
        self.f = f
        self.header = header
        self.tb = {t.track_id: t.timebase for t in header.tracks}
        hb = header.pack()
        f.write(hb)
        self.offset = len(hb)
        self.cluster: list[Packet] = []
        self.cluster_bytes = 0
        self.cluster_start = None
        self.cluster_seconds = cluster_seconds
        self.max_cluster_bytes = cluster_bytes
        self.index: list[tuple[int, int, int, int]] = []
        self.pending: dict[int, list[Packet]] = {t.track_id: [] for t in header.tracks}
        self.finished: set[int] = set()

    def seconds(self, track_id, ticks):
        n, d = self.tb[track_id]
        return ticks * n / d

    def add(self, pkt: Packet):
        self.pending[pkt.track_id].append(pkt)
        self._drain(final=False)

    def end_track(self, track_id):
        self.finished.add(track_id)
        self._drain(final=False)

    def _drain(self, final):
        # Emit the packet with the smallest DTS once every unfinished track has something queued.
        while True:
            ready = [t for t, q in self.pending.items() if q]
            waiting = [t for t, q in self.pending.items() if not q and t not in self.finished]
            if not ready or (waiting and not final):
                return
            tid = min(ready, key=lambda t: self.seconds(t, self.pending[t][0].dts))
            self._emit(self.pending[tid].pop(0))

    def _emit(self, p: Packet):
        t = self.seconds(p.track_id, p.dts)
        if self.cluster and (t - self.cluster_start >= self.cluster_seconds or
                             self.cluster_bytes + len(p.data) > self.max_cluster_bytes or
                             (p.keyframe and self._is_video(p.track_id) and t - self.cluster_start > 0.25)):
            self._flush_cluster()
        if not self.cluster:
            self.cluster_start = t
        self.cluster.append(p)
        self.cluster_bytes += len(p.data)

    def _is_video(self, tid):
        return any(tr.track_id == tid and tr.kind == TRACK_VIDEO for tr in self.header.tracks)

    def _flush_cluster(self):
        if not self.cluster:
            return
        body = bytearray()
        put_varint(body, len(self.cluster))
        last = {}
        for p in self.cluster:
            body += struct.pack("<BB", p.track_id, p.flags)
            prev = last.get(p.track_id, 0)
            put_varint(body, zz(p.pts - prev))
            put_varint(body, zz(p.pts - p.dts))
            put_varint(body, max(0, p.duration))
            put_varint(body, len(p.data))
            body += p.data
            last[p.track_id] = p.pts
            if p.keyframe:
                self.index.append((p.track_id, p.flags, p.pts, self.offset))
        out = b"VMCL" + struct.pack("<II", len(body), crc32(bytes(body))) + bytes(body)
        self.f.write(out)
        self.offset += len(out)
        self.cluster = []
        self.cluster_bytes = 0

    def close(self):
        self.finished.update(self.pending.keys())
        self._drain(final=True)
        self._flush_cluster()
        ix = bytearray(b"VMIX" + struct.pack("<I", len(self.index)))
        for tid, fl, pts, off in self.index:
            ix += struct.pack("<BBqQ", tid, fl, pts, off)
        off = self.offset
        self.f.write(bytes(ix))
        self.f.write(b"VMED" + struct.pack("<QI", off, crc32(bytes(ix))))


class Reader:
    def __init__(self, f):
        if isinstance(f, (str, bytes)) or hasattr(f, "__fspath__"):
            with open(f, "rb") as fh:
                self.buf = fh.read()
        else:
            self.buf = f.read()
        b = self.buf
        if b[:4] != MAGIC:
            raise ValueError("not a VMF1 file")
        ver, flags, size = struct.unpack_from("<HHI", b, 4)
        if ver != VERSION:
            raise ValueError(f"unsupported VMF1 version {ver}")
        (crc,) = struct.unpack_from("<I", b, size - 4)
        if crc32(b[:size - 4]) != crc:
            raise ValueError("VMF1 header checksum mismatch")
        pos = 12
        n = b[pos]
        pos += 1
        tracks = []
        for _ in range(n):
            t, pos = Track.unpack(b, pos)
            tracks.append(t)
        (mc,) = struct.unpack_from("<I", b, pos)
        pos += 4
        meta = {}
        for _ in range(mc):
            k, pos = _get_str(b, pos)
            v, pos = _get_str(b, pos)
            meta[k] = v
        self.header = Header(tracks, meta, flags)
        self.data_start = size
        self.data_end = len(b)
        self.index = []
        self.corrupt_clusters = 0
        if len(b) >= size + 16 and b[-16:-12] == b"VMED":
            ixo, ixcrc = struct.unpack_from("<QI", b, len(b) - 12)
            if b[ixo:ixo + 4] == b"VMIX" and crc32(b[ixo:len(b) - 16]) == ixcrc:
                (cnt,) = struct.unpack_from("<I", b, ixo + 4)
                for i in range(cnt):
                    self.index.append(struct.unpack_from("<BBqQ", b, ixo + 8 + 18 * i))
                self.data_end = ixo

    def track(self, tid) -> Track:
        return next(t for t in self.header.tracks if t.track_id == tid)

    def clusters(self, start=None):
        b = self.buf
        pos = start if start is not None else self.data_start
        while pos + 12 <= self.data_end:
            if b[pos:pos + 4] != b"VMCL":
                pos = b.find(b"VMCL", pos + 1, self.data_end)  # resynchronise
                if pos < 0:
                    return
                continue
            size, crc = struct.unpack_from("<II", b, pos + 4)
            body = b[pos + 12:pos + 12 + size]
            ok = len(body) == size and crc32(body) == crc
            if not ok:
                self.corrupt_clusters += 1
                pos += 4
                continue
            yield pos, body
            pos += 12 + size

    def packets(self, start=None, tracks=None):
        for _, body in self.clusters(start):
            n, p = get_varint(body, 0)
            last = {}
            for _ in range(n):
                tid, fl = body[p], body[p + 1]
                p += 2
                d, p = get_varint(body, p)
                pts = last.get(tid, 0) + unzz(d)
                o, p = get_varint(body, p)
                dur, p = get_varint(body, p)
                sz, p = get_varint(body, p)
                data = bytes(body[p:p + sz])
                p += sz
                last[tid] = pts
                if tracks is None or tid in tracks:
                    yield Packet(tid, pts, pts - unzz(o), dur, data, fl)

    def seek_offset(self, seconds, track_id):
        """Offset of the cluster holding the last keyframe of track_id at or before `seconds`."""
        n, d = self.track(track_id).timebase
        best = None
        for tid, fl, pts, off in self.index:
            if tid == track_id and pts * n / d <= seconds:
                if best is None or off > best:
                    best = off
        return best if best is not None else self.data_start
