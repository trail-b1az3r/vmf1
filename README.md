# VMF1 and ANCLE

**VMF1** is a video file format for AV1, AV2 and HEVC video (software or hardware encoders) with
**ANCLE** audio. **ANCLE** (Advanced Neural Compression Lossy Encoder) is a new lossy audio codec:
a perceptual MDCT transform codec with HD-AAC/SLS-style strippable enhancement layers, whose
entropy coder is helped by a small, purpose-trained, integer-only neural token model (ANCLE-LM).
ANCLE is lossy; it never claims to be lossless. **ANLE** (Advanced Next Lossless Encoder) is its
lossless sibling for `.anne` files, with optional nearly lossless levels that save at most 6.35 %.

Status: **tested software version with hardware back ends.** ANCLE decoding uses SIMD kernels
(AVX2, AVX-VNNI, AVX-512 VNNI) and all CPU threads, with identical output, and can run its inverse
MDCT on a Vulkan GPU; see `docs/HARDWARE.md` for what runs where and measured speeds.

## What's here

| part | where | state |
|---|---|---|
| libancle (C++17): encoder, decoder, `.ancl` files, C API | `ancle/` | implemented, tests pass |
| `ancle` command-line tool | `ancle/tools/ancle_cli.cpp` | encode, decode (with seeking), info, strip |
| ANCLE-LM: model, data pipeline, training script, export | `python/ancle_lm/` | trained model `ancle/models/ancle-lm-v1-big.anlm`, built into libancle |
| Python bindings | `python/ancle/` | ctypes over libancle |
| ANLE lossless codec and `anle` tool | `anle/` | bit-exact on every test file; see `docs/ANLE.md` |
| VMF1 container and `vmf1` tool | `python/vmf1/` | AV1 / HEVC / AV2 software tested; hardware back ends probed but untested (no GPU in the build machine) |
| FFmpeg fork: `libancle`/`libanle` codecs, `.vmf1`/`.ancl`/`.anne` demuxers and muxers | `ffmpeg/` | patches FFmpeg 9.1; see `ffmpeg/README.md` |
| Amplitude Audio SDK codec plugin | `amplitude/` | codec interface tested against SDK sources; not yet run inside a full engine |
| Benchmarks and robustness tests | `python/bench/` | results in `docs/BENCHMARKS.md` |
| `ancompare`: listen to a song as the original, ANNE and ANCL in the terminal, switching or cycling on one section | `scripts/ancompare.py` | makes the `.anne` and `.ancl` next to the song, or uses them if they are there |

## Quick start

```bash
cmake -S ancle -B ancle/build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C ancle/build
./ancle/build/ancle_tests

./ancle/build/ancle encode song.wav song.ancl -b 128          # 128 kbit/s
./ancle/build/ancle decode song.ancl song-decoded.wav
./ancle/build/ancle info song.ancl
./ancle/build/ancle encode song.wav song.ancls               # ANCLS (studio): within 1.01 % from 20.6 kHz up
```

```bash
export PYTHONPATH=$PWD/python
python3 -m vmf1 backends
python3 -m vmf1 encode clip.mkv clip.vmf1 --video av1-sw --audio-bitrate 128
python3 -m vmf1 convert legacy-h264-or-h265.mp4 converted.vmf1 --video av1-sw  # decode H.264/x264 or HEVC/x265, encode VMF1 + ANCLE audio
python3 -m vmf1 convert legacy-h264-or-h265.mp4 audio.ancl --audio-bitrate 128  # extract any FFmpeg-supported audio and encode ANCLE
python3 -m vmf1 convert song.m4a song.ancl --audio-denoise 4    # tags and cover art carry over; noise reduction is optional
./ancle/build/ancle backends                                   # CPU kernel and GPUs in use
./ancle/build/ancle decode song.ancl song.wav --gpu            # inverse MDCT on the GPU
python3 -m vmf1 verify clip.vmf1
python3 -m vmf1 play clip.vmf1
```

Nothing here installs packages or changes your system; `docs/BUILDING.md` lists the dependencies
to install yourself.

## Documentation

* `docs/ARCHITECTURE.md` — research, design decisions (including why hyperNix.4.0.2-nano is not
  used inside the codec), every compression stage
* `docs/ANCLE_BITSTREAM.md` — the ANCLE stream, packet and `.ancl` file format
* `docs/ANLE.md` — the ANLE lossless codec, its `.anne` format and its measured results
* `docs/HARDWARE.md` — CPU kernels, multi-threaded decoding and the Vulkan GPU back end, with measured speeds
* `docs/VMF1_FORMAT.md` — the VMF1 container
* `docs/BUILDING.md` — dependencies, build and usage commands
* `docs/TRAINING.md` — training, evaluating and exporting ANCLE-LM
* `docs/BENCHMARKS.md` — measured quality, size, speed and robustness, and how to rerun them
* `docs/CODEC_BENCH.md` — the codec benchmark: every ANCL and ANNE version against FLAC, ALAC, MP3, AAC, M4A, Ogg and Opus, with spatial tests
* `docs/ANCLE_VERSIONS.md` — what changed in each ANCL/ANNE version, with measurements
* `ffmpeg/README.md` — building and using the FFmpeg fork
* `amplitude/README.md` — the Amplitude plugin

## Licence

No licence has been chosen yet. Third-party code is not vendored: AVM, FFmpeg, GstPEAQ and the
Amplitude SDK are used from their own checkouts under their own licences. The trained model was
made from ESC-50 (CC BY-NC 3.0) and librosa's example recordings (CC BY 4.0, CC BY-NC 4.0,
CC BY-NC-SA 4.0 and public domain, per file); the non-commercial terms may matter for how the model
can be distributed.


`vmf1 convert` accepts media files that FFmpeg can demux and decode, including H.264 video made by x264 and HEVC/H.265 video made by x265, plus supported audio codecs. A `.vmf1` output re-encodes the video using the selected VMF1 backend and converts audio to ANCLE. A `.ancl` output extracts and converts the first audio stream only; `.ancl` is not a video container. The `.ancl` writer emits the standard CRC-protected pages, keyframe seek index, and trailer.