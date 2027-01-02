"""Python bindings (ctypes) for libancle, the ANCLE audio codec.

The shared library is looked up in $ANCLE_LIB, next to this package, in the repository build
directory (ancle/build) and finally on the system library path.
"""
from __future__ import annotations

import ctypes
import ctypes.util
import os
from pathlib import Path

import numpy as np

__all__ = ["lib", "Encoder", "Decoder", "Extractor", "encode_wav", "decode_to_wav", "model_predict",
           "FRAME", "VBR", "ABR", "CBR", "ACM", "LM", "MIX"]

FRAME = 1024
VBR, ABR, CBR = 0, 1, 2
ACM, LM, MIX = 0, 1, 2
NUM_FEATURES = 12
ALPHABET = 16


def _find_lib():
    cands = []
    if os.environ.get("ANCLE_LIB"):
        cands.append(os.environ["ANCLE_LIB"])
    here = Path(__file__).resolve().parent
    for d in (here, here.parent.parent / "ancle" / "build", here.parent.parent / "build" / "ancle"):
        cands += [str(d / "libancle.so"), str(d / "libancle.dylib"), str(d / "ancle.dll")]
    sysname = ctypes.util.find_library("ancle")
    if sysname:
        cands.append(sysname)
    for c in cands:
        if c and (os.path.exists(c) or c == sysname):
            try:
                return ctypes.CDLL(c)
            except OSError:
                pass
    raise OSError("libancle not found: build it with cmake (see README) or set ANCLE_LIB")


lib = _find_lib()


class EncoderConfig(ctypes.Structure):
    _fields_ = [
        ("sample_rate", ctypes.c_uint32), ("channels", ctypes.c_int), ("channel_mask", ctypes.c_uint32),
        ("bitrate_mode", ctypes.c_int), ("quality", ctypes.c_float), ("bitrate", ctypes.c_uint32),
        ("entropy_mode", ctypes.c_int), ("model_path", ctypes.c_char_p), ("layers", ctypes.c_int),
        ("keyframe_interval", ctypes.c_int), ("complexity", ctypes.c_int), ("lowpass_hz", ctypes.c_float),
        ("allow_short_blocks", ctypes.c_int), ("allow_mid_side", ctypes.c_int),
        ("denoise", ctypes.c_float),
        ("studio", ctypes.c_int), ("studio_from_hz", ctypes.c_float), ("studio_err", ctypes.c_float),
        ("studio_err_high", ctypes.c_float),
    ]


class StreamInfo(ctypes.Structure):
    _fields_ = [
        ("sample_rate", ctypes.c_uint32), ("channels", ctypes.c_int), ("channel_mask", ctypes.c_uint32),
        ("pre_skip", ctypes.c_int), ("total_samples", ctypes.c_uint64), ("entropy_mode", ctypes.c_int),
        ("layers", ctypes.c_int), ("keyframe_interval", ctypes.c_int), ("bitrate_mode", ctypes.c_int),
        ("nominal_bitrate", ctypes.c_uint32), ("model_id", ctypes.c_char * 64),
    ]


_P = ctypes.POINTER
_u8p = _P(ctypes.c_uint8)
_f32p = _P(ctypes.c_float)
lib.ancle_version.restype = ctypes.c_char_p
lib.ancle_encoder_config_default.argtypes = [_P(EncoderConfig)]
lib.ancle_encoder_create.argtypes = [_P(EncoderConfig), ctypes.c_char_p, ctypes.c_size_t]
lib.ancle_encoder_create.restype = ctypes.c_void_p
lib.ancle_encoder_destroy.argtypes = [ctypes.c_void_p]
lib.ancle_encoder_header.argtypes = [ctypes.c_void_p, _u8p, ctypes.c_size_t]
lib.ancle_encoder_header.restype = ctypes.c_size_t
lib.ancle_encoder_set_total_samples.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
lib.ancle_encoder_push.argtypes = [ctypes.c_void_p, _f32p, ctypes.c_size_t]
lib.ancle_encoder_flush.argtypes = [ctypes.c_void_p]
lib.ancle_encoder_pop.argtypes = [ctypes.c_void_p, _u8p, ctypes.c_size_t, _P(ctypes.c_int64), _P(ctypes.c_int)]
lib.ancle_encoder_pop.restype = ctypes.c_size_t
lib.ancle_decoder_create.argtypes = [_u8p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
lib.ancle_decoder_create.restype = ctypes.c_void_p
lib.ancle_decoder_destroy.argtypes = [ctypes.c_void_p]
lib.ancle_decoder_info.argtypes = [ctypes.c_void_p, _P(StreamInfo)]
lib.ancle_decoder_decode.argtypes = [ctypes.c_void_p, _u8p, ctypes.c_size_t, _f32p, ctypes.c_int, _P(ctypes.c_int)]
lib.ancle_decoder_seek_reset.argtypes = [ctypes.c_void_p, ctypes.c_int64, ctypes.c_int64]
lib.ancle_encode_wav_file.argtypes = [ctypes.c_char_p, ctypes.c_char_p, _P(EncoderConfig), ctypes.c_char_p, ctypes.c_size_t]
lib.ancle_decode_file_to_wav.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.c_size_t]
if hasattr(lib, "ancle_decode_file_to_wav_ex"):
    lib.ancle_decode_file_to_wav_ex.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                                ctypes.c_int, ctypes.c_char_p, ctypes.c_size_t]
    lib.ancle_cpu_kernel.restype = ctypes.c_char_p
    lib.ancle_list_gpus.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
    lib.ancle_list_gpus.restype = ctypes.c_size_t
lib.ancle_extractor_create.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_float]
lib.ancle_extractor_create.restype = ctypes.c_void_p
lib.ancle_extractor_push.argtypes = [ctypes.c_void_p, _f32p, ctypes.c_size_t]
lib.ancle_extractor_flush.argtypes = [ctypes.c_void_p]
lib.ancle_extractor_count.argtypes = [ctypes.c_void_p]
lib.ancle_extractor_count.restype = ctypes.c_size_t
lib.ancle_extractor_take.argtypes = [ctypes.c_void_p, _u8p, _P(ctypes.c_int32), _u8p]
lib.ancle_extractor_destroy.argtypes = [ctypes.c_void_p]
lib.ancle_model_predict.argtypes = [ctypes.c_char_p, _u8p, ctypes.c_size_t, _P(ctypes.c_uint16)]


def _ptr(a, t):
    return a.ctypes.data_as(_P(t))


def make_config(sample_rate=48000, channels=2, quality=5.0, bitrate=0, mode=VBR, entropy=MIX, model_path=None,
                layers=1, keyframe_interval=48, complexity=5, lowpass_hz=0.0, short_blocks=True, mid_side=True,
                denoise=0.0, studio=False):
    c = EncoderConfig()
    lib.ancle_encoder_config_default(ctypes.byref(c))
    c.sample_rate, c.channels, c.quality, c.bitrate = sample_rate, channels, quality, bitrate
    c.bitrate_mode, c.entropy_mode, c.layers = mode, entropy, layers
    c.model_path = model_path.encode() if model_path else None
    c.keyframe_interval, c.complexity, c.lowpass_hz = keyframe_interval, complexity, lowpass_hz
    c.allow_short_blocks, c.allow_mid_side = int(short_blocks), int(mid_side)
    c.denoise = float(denoise or 0.0)
    c.studio = int(bool(studio))  # ANCLS: error-bounded from 20.6 kHz up (see `ancle encode --help`)
    return c


class Encoder:
    """Streaming encoder. push() float32 arrays shaped (frames, channels); packets() yields
    (frame_index, keyframe, bytes)."""

    def __init__(self, **kw):
        self._cfg = make_config(**kw)
        err = ctypes.create_string_buffer(512)
        self._h = lib.ancle_encoder_create(ctypes.byref(self._cfg), err, 512)
        if not self._h:
            raise RuntimeError(err.value.decode())
        self.warning = err.value.decode()
        self.channels = kw.get("channels", 2)

    def header(self) -> bytes:
        n = lib.ancle_encoder_header(self._h, None, 0)
        b = (ctypes.c_uint8 * n)()
        lib.ancle_encoder_header(self._h, b, n)
        return bytes(b)

    def set_total_samples(self, n):
        lib.ancle_encoder_set_total_samples(self._h, n)

    def push(self, pcm):
        a = np.ascontiguousarray(pcm, dtype=np.float32).reshape(-1, self.channels)
        lib.ancle_encoder_push(self._h, _ptr(a, ctypes.c_float), a.shape[0])

    def flush(self):
        lib.ancle_encoder_flush(self._h)

    def packets(self):
        buf = (ctypes.c_uint8 * 65536)()
        idx, key = ctypes.c_int64(), ctypes.c_int()
        while True:
            n = lib.ancle_encoder_pop(self._h, buf, 65536, ctypes.byref(idx), ctypes.byref(key))
            if n == 0:
                return
            if n > 65536:
                buf = (ctypes.c_uint8 * n)()
                continue
            yield idx.value, bool(key.value), bytes(buf[:n])

    def __del__(self):
        if getattr(self, "_h", None):
            lib.ancle_encoder_destroy(self._h)
            self._h = None


class Decoder:
    def __init__(self, header: bytes, model_path: str | None = None):
        err = ctypes.create_string_buffer(1024)
        hb = (ctypes.c_uint8 * len(header)).from_buffer_copy(header)
        self._h = lib.ancle_decoder_create(hb, len(header), model_path.encode() if model_path else None, err, 1024)
        if not self._h:
            raise RuntimeError(err.value.decode())
        self.info = StreamInfo()
        lib.ancle_decoder_info(self._h, ctypes.byref(self.info))
        self._out = np.zeros(FRAME * self.info.channels, dtype=np.float32)

    def decode(self, packet: bytes, max_layers: int = 0):
        """Returns (samples float32 (n, channels), status)."""
        pb = (ctypes.c_uint8 * len(packet)).from_buffer_copy(packet)
        st = ctypes.c_int()
        n = lib.ancle_decoder_decode(self._h, pb, len(packet), _ptr(self._out, ctypes.c_float), max_layers, ctypes.byref(st))
        if n < 0:
            raise RuntimeError("decode error")
        return self._out[: n * self.info.channels].reshape(n, self.info.channels).copy(), st.value

    def seek_reset(self, keyframe_index: int, discard: int):
        lib.ancle_decoder_seek_reset(self._h, keyframe_index, discard)

    def __del__(self):
        if getattr(self, "_h", None):
            lib.ancle_decoder_destroy(self._h)
            self._h = None


class Extractor:
    """Runs the encoder's analysis/quantization and returns every coded coefficient token with
    its causal context: (features uint8 [n,12], acm_context int32 [n], symbol uint8 [n])."""

    def __init__(self, sample_rate, channels, quality):
        self._h = lib.ancle_extractor_create(sample_rate, channels, quality)
        if not self._h:
            raise RuntimeError("cannot create extractor (unsupported format?)")
        self.channels = channels

    def push(self, pcm):
        a = np.ascontiguousarray(pcm, dtype=np.float32).reshape(-1, self.channels)
        lib.ancle_extractor_push(self._h, _ptr(a, ctypes.c_float), a.shape[0])

    def flush(self):
        lib.ancle_extractor_flush(self._h)

    def take(self):
        n = lib.ancle_extractor_count(self._h)
        f = np.empty((n, NUM_FEATURES), np.uint8)
        a = np.empty(n, np.int32)
        s = np.empty(n, np.uint8)
        if n:
            lib.ancle_extractor_take(self._h, _ptr(f, ctypes.c_uint8), _ptr(a, ctypes.c_int32), _ptr(s, ctypes.c_uint8))
        return f, a, s

    def __del__(self):
        if getattr(self, "_h", None):
            lib.ancle_extractor_destroy(self._h)
            self._h = None


if hasattr(lib, "ancle_copy_tags"):
    lib.ancle_copy_tags.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.ancle_copy_tags.restype = ctypes.c_int


def copy_tags(ancl_path, source_path):
    """Copy the tags and cover art of any FFmpeg-readable file into an .ancl file (needs ffprobe).
    Returns how many tags and pictures were copied."""
    if not hasattr(lib, "ancle_copy_tags"):
        raise RuntimeError("this libancle is too old to copy tags; rebuild it")
    err = ctypes.create_string_buffer(512)
    n = lib.ancle_copy_tags(str(ancl_path).encode(), str(source_path).encode(), err, 512)
    if n < 0:
        raise RuntimeError(err.value.decode(errors="replace"))
    return n


def encode_wav(src, dst, **kw):
    err = ctypes.create_string_buffer(512)
    c = make_config(**kw)
    if lib.ancle_encode_wav_file(str(src).encode(), str(dst).encode(), ctypes.byref(c), err, 512) != 0:
        raise RuntimeError(err.value.decode())


def decode_to_wav(src, dst, max_layers=0, bits=16, threads=0, gpu=None):
    """Decode an .ancl file to WAV. threads: CPU threads (0 = all). gpu: Vulkan device index, or
    -1 for the first GPU, for the inverse MDCT; None decodes on the CPU only."""
    err = ctypes.create_string_buffer(512)
    if hasattr(lib, "ancle_decode_file_to_wav_ex"):
        r = lib.ancle_decode_file_to_wav_ex(str(src).encode(), str(dst).encode(), max_layers, bits, int(threads),
                                            -2 if gpu is None else int(gpu), err, 512)
    else:
        r = lib.ancle_decode_file_to_wav(str(src).encode(), str(dst).encode(), max_layers, bits, err, 512)
    if r != 0:
        raise RuntimeError(err.value.decode())


def cpu_kernel():
    """The CPU kernel the token model runs on: generic, avx2, avxvnni or avx512."""
    return lib.ancle_cpu_kernel().decode() if hasattr(lib, "ancle_cpu_kernel") else "generic"


def list_gpus():
    """Text list of the Vulkan GPUs libancle can use."""
    if not hasattr(lib, "ancle_list_gpus"):
        return "  none: this libancle has no GPU support\n"
    buf = ctypes.create_string_buffer(4096)
    lib.ancle_list_gpus(buf, 4096)
    return buf.value.decode()


def model_predict(model_path, feats):
    f = np.ascontiguousarray(feats, dtype=np.uint8).reshape(-1, NUM_FEATURES)
    out = np.empty((f.shape[0], ALPHABET), np.uint16)
    if lib.ancle_model_predict(str(model_path).encode(), _ptr(f, ctypes.c_uint8), f.shape[0], _ptr(out, ctypes.c_uint16)) != 0:
        raise RuntimeError("cannot load model " + str(model_path))
    return out


def read_ancl(path):
    """Parse a .ancl file in Python: returns (header_bytes, [packet_bytes, ...]).
    Layout: docs/ANCLE_BITSTREAM.md, section '.ancl file'. Pages with a bad CRC raise ValueError."""
    import struct
    import zlib
    data = open(path, "rb").read()
    if data[:4] != b"ANCL":
        raise ValueError(f"{path}: not an ANCLE stream")
    hsize = struct.unpack_from("<H", data, 5)[0]
    header, pos, packets = data[:hsize], hsize, []
    while pos + 4 <= len(data) and data[pos:pos + 4] == b"AnPg":
        start = pos + 4
        first, count, _flags = struct.unpack_from("<IBB", data, start)
        q, sizes = start + 6, []
        for _ in range(count):
            v = shift = 0
            while True:
                b = data[q]
                q += 1
                v |= (b & 0x7F) << shift
                shift += 7
                if b < 0x80:
                    break
            sizes.append(v)
        crc = struct.unpack_from("<I", data, q)[0]
        body = data[start:q]
        q += 4
        payload = data[q:q + sum(sizes)]
        if zlib.crc32(payload, zlib.crc32(body)) & 0xFFFFFFFF != crc:
            raise ValueError(f"{path}: page at byte {pos} fails its CRC")
        for s in sizes:
            packets.append(payload[:s])
            payload = payload[s:]
        pos = q + sum(sizes)
    return header, packets
