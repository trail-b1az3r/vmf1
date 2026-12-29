# VMF1 container format, version 1

VMF1 is a packet container for one or more video and audio tracks. It stores encoded packets
exactly as the encoders produce them, with timestamps, keyframe flags, checksums and a seek index.
It does not care which encoder made a packet: software and hardware AV1 produce the same AV1
bitstream, and both land in an `av01` track.

All integers are little-endian. `varint` is an unsigned LEB128 integer (7 bits per byte, high bit
set on every byte except the last). `zigzag(v)` maps signed to unsigned: `(v << 1) ^ (v >> 63)`.
`str` is `u16 length` followed by UTF-8 bytes.

## File layout

```
FileHeader
Cluster*
Index
Trailer
```

### FileHeader

| field | type | notes |
|---|---|---|
| magic | 4 bytes | `VMF1` |
| version | u16 | 1 |
| flags | u16 | 0 (reserved) |
| header_size | u32 | size of the whole header including the CRC |
| track_count | u8 | |
| tracks | Track × track_count | |
| meta_count | u32 | |
| meta | (str key, str value) × meta_count | `title`, `writing_app`, `source`, ... |
| crc32 | u32 | CRC-32 (IEEE) of every header byte before it |

### Track

| field | type | notes |
|---|---|---|
| size | u32 | bytes that follow in this track entry (lets readers skip unknown fields) |
| track_id | u8 | referenced by packets |
| kind | u8 | 1 video, 2 audio |
| codec | 4 bytes | `av01` AV1, `av02` AV2, `hvc1` HEVC, `ancl` ANCLE, `anle` ANLE |
| timebase | u32 num, u32 den | one timestamp tick = num/den seconds |
| codec_private | u32 length + bytes | see below |
| width, height | u16, u16 | video |
| fps | u32 num, u32 den | video, nominal (0/1 if unknown) |
| bit_depth, chroma | u8, u8 | chroma: 0 = 4:2:0, 1 = 4:2:2, 2 = 4:4:4, 3 = monochrome |
| color | 4 × u8 | colour primaries, transfer, matrix (ITU-T H.273 code points), full range flag |
| sample_rate | u32 | audio |
| channels | u8 | audio |
| pre_skip | u32 | audio: samples to drop at the start of decoding |
| language | 3 bytes | ISO 639-2, `und` if unknown |
| name | str | |
| encoder | str | informational: which encoder/back end produced the track |
| default | u8 | 1 = default track of its kind |

`codec_private`:

* `av01`: the AV1CodecConfigurationRecord (`av1C`, as in ISO-BMFF / Matroska), including the
  sequence header OBU. Packets are temporal units in low-overhead OBU format.
* `av02`: empty in version 1. Packets are AV2 temporal units exactly as the encoder wrote them to
  IVF; the sequence header travels in-band with every key frame. (No AV2 configuration record is
  standardised yet; a future VMF1 revision can add one without breaking readers, because the
  field is length-prefixed.)
* `hvc1`: the HEVCDecoderConfigurationRecord (`hvcC`) with VPS/SPS/PPS. Packets are
  length-prefixed NAL units (the length size is in the `hvcC`), one access unit per packet.
* `ancl`: the ANCLE stream header (see `ANCLE_BITSTREAM.md`). Packets are ANCLE packets.
* `anle`: the 51-byte ANLE header (see `ANLE.md`). A packet is a `u32` frame count followed by
  one ANLE block; every packet is a keyframe. Timebase `1/sample_rate`, packet pts = first frame.
  Written by the FFmpeg fork (`ffmpeg/`); the Python `vmf1` tool and the mpv fork do not read
  ANLE tracks yet.

### Cluster

```
"VMCL"  u32 payload_size  u32 crc32(payload)  payload
payload = varint packet_count, Packet × packet_count
Packet  = u8 track_id
          u8 flags              bit 0 keyframe (random access point), bit 1 discardable
          varint zigzag(pts - previous_pts_of_this_track_in_this_cluster)   (previous = 0 at cluster start)
          varint zigzag(pts - dts)
          varint duration       in track ticks (0 = unknown)
          varint size
          bytes[size]
```

Writers interleave packets of all tracks by DTS (converted to seconds). A new cluster starts after
about one second, after 1 MiB, or at a video keyframe. Packets of one track appear in decode
order. A cluster whose CRC fails is skipped as a whole; readers find the next `VMCL` marker and
continue (resynchronisation).

### Index

```
"VMIX"  u32 count  { u8 track_id, u8 flags, i64 pts, u64 cluster_offset } × count
```

One entry per keyframe packet: the file offset of the cluster that contains it. To seek a track to
time T, take the last entry of that track with `pts × num / den ≤ T`, read from that cluster,
decode from the keyframe and discard output before T.

### Trailer

```
"VMED"  u64 index_offset  u32 crc32(index)
```

The trailer lets a reader find the index from the end of the file. A file without a valid trailer
(for example a recording that was cut off) is still readable from the start; it just cannot seek
by index (readers then scan clusters).

## Timestamps and synchronisation

Each track has its own timebase. Video from the ffmpeg-based back ends uses the Matroska timebase
(1 ms); AV2 from `avmenc` uses the frame rate. ANCLE audio uses `1/sample_rate`, with packet `k`
at `pts = k × 1024 − 1024` and `pre_skip = 1024`, so audio sample 0 is at time 0 and lines up with
video PTS 0. Decoders map every timestamp to seconds with its track's timebase.

## Video back ends

| `--video` | encoders tried, in order | notes |
|---|---|---|
| `av1-sw` | libsvtav1, libaom-av1, librav1e (FFmpeg) | |
| `av1-hw` | av1_nvenc, av1_qsv, av1_vaapi, av1_amf | NVENC AV1 needs an RTX 40-series or newer GPU |
| `av2-sw` | svtav2, avmenc | SVT-AV2 0.1 RC or the AVM reference encoder |
| `av2-hw` | av2_nvenc, av2_qsv, av2_vaapi | wired up, but no FFmpeg build offers these encoders yet |
| `hevc-sw` | libx265 | |
| `hevc-hw` | hevc_nvenc, hevc_qsv, hevc_vaapi, hevc_amf | the GTX 1080 has HEVC NVENC |

`vmf1 backends` test-encodes three frames with each encoder and reports which ones really work on
the machine (a hardware encoder needs its GPU and driver, not just FFmpeg support).
