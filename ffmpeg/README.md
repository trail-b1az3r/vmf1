# FFmpeg with VMF1, ANCLE and ANLE

`ffmpeg/` turns a stock FFmpeg 9.1 source tree into a fork that reads and writes this
repository's formats. Upstream FFmpeg is unchanged apart from the files listed here.

| part | FFmpeg name | file |
|---|---|---|
| ANCLE decoder and encoder (wrap libancle) | `libancle` | `libavcodec/libancledec.c`, `libancleenc.c` |
| ANLE decoder and encoder (wrap libanle) | `libanle` | `libavcodec/libanledec.c`, `libanleenc.c` |
| `.vmf1` demuxer and muxer | `vmf1` | `libavformat/vmf1dec.c`, `vmf1enc.c` |
| `.ancl` demuxer and muxer | `ancl` | `libavformat/ancldec.c`, `anclenc.c` |
| `.anne` demuxer and muxer | `anne` | `libavformat/annedec.c`, `anneenc.c` |
| codec ids `ancle`, `anle`, `av2` | | `codec_id.h`, `codec_desc.c` |

AV1 and HEVC tracks in VMF1 use FFmpeg's own decoders (dav1d, libaom, the native HEVC decoder).
FFmpeg has no AV2 decoder yet, so `av2` tracks are demuxed and can be stream-copied but not
decoded; the [mpv fork](https://github.com/trail-b1az3r/mpv-vmf1) plays them through libavm.

## Building

```bash
./ffmpeg/build.sh ~/ffmpeg-vmf1
```

That clones FFmpeg 9.1 into `~/ffmpeg-vmf1` (if it isn't there), builds libancle and libanle into
`~/ffmpeg-vmf1/deps`, patches the tree with `apply.py`, configures it with every external
library that pkg-config finds (dav1d, SVT-AV1, aom, x264, x265, opus, ...) and installs into
`~/ffmpeg-vmf1/install`. Nothing is installed system-wide, and the system `ffmpeg` is left alone.
The binaries find libancle and libanle through their rpath.

Needs git, gcc/g++, cmake, ninja, make, nasm and pkg-config. On Arch these are in `base-devel`,
`cmake`, `ninja` and `nasm`. Vulkan is turned off because FFmpeg 9.1's Vulkan code does not
build against some vulkan-headers releases; set `EXTRA_CONFIGURE` to change configure flags.

To patch a tree by hand: `python3 ffmpeg/apply.py /path/to/ffmpeg`, then configure with
`--enable-libancle --enable-libanle` (plus `--extra-cflags`/`--extra-ldflags` if the libraries
are not in the default paths).

## Using it

```bash
# H.264/H.265 video (or .m4a) to VMF1 with AV1 video and ANCLE audio
ffmpeg -i in.mp4 -c:v libsvtav1 -crf 32 -c:a libancle -q:a 6 out.vmf1
# HEVC video instead
ffmpeg -i in.mp4 -c:v libx265 -crf 26 -c:a libancle -b:a 128k out.vmf1
# Audio only
ffmpeg -i in.m4a -c:a libancle -q:a 6 out.ancl
ffmpeg -i in.flac -c:a libanle out.anne                     # lossless
ffmpeg -i in.flac -c:a libanle -anle_level 9 out.anne       # nearly lossless, saves at most 6.35 %
# Back out again, or play
ffmpeg -i clip.vmf1 -c copy clip.mkv                        # AV1/HEVC + ANCLE stream copy
ffmpeg -i song.anne song.flac
ffplay clip.vmf1
```

Options (`ffmpeg -h encoder=libancle`, `-h encoder=libanle`, `-h muxer=vmf1`):

* `libancle`: `-q:a 0..10` (VBR), `-b:a` (ABR, or CBR with `-mode cbr`), `-layers 1..3`,
  `-entropy acm|lm|mix`, `-keyint`, `-complexity`, `-lowpass`, `-model file.anlm`,
  `-denoise 1..10` (noise reduction before coding, off by default; see below).
  Decoder: `-layers` (0 = all), `-model`.
* `libanle`: `-anle_level 0..9`, `-anle_block` (frames per block, default 8192),
  `-anle_effort 0..9` (or `-compression_level`), `-anle_bits`. 24-bit sources stay 24-bit.
  Audio from a lossy decoder (AAC, MP3, Opus) reaches the encoder as 32-bit samples; add
  `-sample_fmt s16` for a file about a quarter of the size, the same choice the `anle` tool makes.
* `vmf1` muxer: `-cluster_seconds` (default 1), `-cluster_bytes` (default 1 MiB).

Tags and cover art: the `.ancl` and `.anne` muxers write the file's metadata (`-metadata`, or what
FFmpeg copies from the input) and one cover picture (JPEG, PNG, WebP, GIF or BMP) into the file's
tags chunk, and the demuxers read them back, with the cover as an attached picture:

```bash
ffmpeg -i song.m4a -map 0 -c:a libancle -c:v copy song.ancl   # keeps title, artist, ... and the cover
ffmpeg -i song.flac -map 0 -c:a libanle -c:v copy song.anne
ffprobe song.ancl                                               # shows the tags
```

Without `-c:v copy` FFmpeg re-encodes the cover as PNG. For the audio of a video file, add
`-vn`; video frames that are not cover art are left out with a warning.

ANCLE is lossy. ANLE level 0 is lossless; levels 1 to 9 round low bits that sit under the
masking threshold and are never more than 6.35 % smaller than lossless. Neither applies any
dynamic range compression.

## How the formats map to FFmpeg

* ANCLE: extradata is the ANCLE stream header; one packet per 1024-sample frame, packet `k` at
  `pts = k*1024 - pre_skip` in `1/sample_rate`. The decoder conceals packets that are missing
  (by timestamp) or flagged corrupt by the demuxer, like `ancle decode` does.
* ANLE: extradata is the 51-byte ANLE header; a packet is a `u32le` frame count followed by one
  ANLE block. Every packet is a keyframe. The encoder sends the final header (total length,
  PCM hash, whether it is exact) with its last packet, and the `.anne` muxer writes it back.
* VMF1: AV1 tracks carry `av1C` and OBUs without temporal delimiters, HEVC tracks `hvcC` and
  length-prefixed NAL units, as in Matroska; the muxer converts Annex B input. ANLE tracks
  (`anle`) use the packet layout above; see `docs/VMF1_FORMAT.md`.

## Tested

`ffmpeg/test_fork.sh` runs its checks against the `anle`, `ancle` and `vmf1` tools:

```bash
FF=~/ffmpeg-vmf1/ffmpeg TOOLS=~/ffmpeg-vmf1/deps/bin ./ffmpeg/test_fork.sh
```

All 34 passed on Arch Linux (FFmpeg 9.1, SVT-AV1 4.3, x265) on 2026-12-29:

* ANLE: `.anne` from the `anle` tool decodes in FFmpeg bit for bit; FFmpeg's `.anne` passes
  `anle test`, decodes bit for bit in the `anle` tool and is the same size as the tool's, at
  16-bit/44.1 kHz and 24-bit/96 kHz. Level 9 saved 6.24 % and passes `anle test`. Seeking gives
  the same samples. Audio from an H.264 video and from an `.m4a` round-trips exactly
  (with `-sample_fmt s16`).
* ANCLE: `.ancl` from the `ancle` tool decodes in FFmpeg exactly like `ancle decode`, also after
  a seek; FFmpeg's `.ancl` decodes to the same samples as the tool's own `.ancl`, with the same
  length and timing.
* VMF1: files from the `vmf1` tool decode to the same video frames as its MKV export, with the
  same ANCLE audio as `ancle decode`, also after a seek. FFmpeg's `.vmf1` with SVT-AV1 or x265
  video passes `vmf1 verify`, has every frame and decodes like the tool's MKV export; stream copy
  keeps every frame. With one cluster damaged, video goes on from the next keyframe and the lost
  audio is concealed, so the length stays.

Not tested: hardware encoders through this fork, AV2 tracks (FFmpeg has no AV2 decoder), and
playback in other programs that link this FFmpeg.
