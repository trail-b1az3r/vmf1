# Building and running

Nothing in this repository installs packages or changes your system. The commands below list what
to install yourself; on Arch use `pacman`/`yay` as you prefer.

## Dependencies

| what | needed for | Arch package(s) |
|---|---|---|
| C++17 compiler, CMake ≥ 3.16, Ninja (optional) | libancle, `ancle` CLI, tests | `base-devel cmake ninja` |
| Python ≥ 3.10, NumPy, soundfile | Python bindings, `vmf1` tool, benchmarks | `python python-numpy python-soundfile` |
| FFmpeg with libsvtav1 / libaom / librav1e / libx265 | VMF1 video encode, export, benchmarks | `ffmpeg` (Arch's build has all four) |
| AVM (AV2 reference software) | `--video av2-sw`, AV2 playback | build from source, see below |
| SVT-AV2 0.1 (optional) | faster AV2 encoding | build from source when you want it |
| PyTorch, (tensorboard) | training ANCLE-LM | `python-pytorch-cuda` or `pip install torch` in a venv |
| `datasets` (optional) | streaming Hugging Face datasets for training | `pip install datasets` in a venv |
| GStreamer + GstPEAQ (optional) | PEAQ scores in the benchmark | `gstreamer gst-plugins-base`, GstPEAQ from source |
| pystoi (optional) | STOI for speech in the benchmark | `pip install pystoi` |

## libancle and the `ancle` tool

```bash
cmake -S ancle -B ancle/build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C ancle/build
./ancle/build/ancle_tests          # round trip, layers, seeking, corruption
```

Results: `ancle/build/ancle` (CLI), `libancle.a`, `libancle.so` (used by the Python bindings).
With the Vulkan headers installed (Arch: `vulkan-headers`, Debian/Ubuntu: `libvulkan-dev`) the GPU
back end is built in; at run time it needs a Vulkan driver and `libvulkan.so.1`, and without them
decoding stays on the CPU. `-DANCLE_VULKAN=OFF` leaves it out. Only editing
`src/gpu/synth.comp` needs `glslangValidator` (the command is at the top of that file).

```bash
ffmpeg -i song.flac -f wav - | ./ancle/build/ancle encode - song.ancl -q 6
./ancle/build/ancle encode song.wav song.ancl -b 128 --layers 2      # 128 kbit/s ABR, base + 1 layer
./ancle/build/ancle info song.ancl
./ancle/build/ancle decode song.ancl out.wav --bits 24
./ancle/build/ancle decode song.ancl part.wav --start 60 --duration 10   # seek
./ancle/build/ancle strip song.ancl song-base.ancl --layers 1          # drop the enhancement layer
./ancle/build/ancle encode song.m4a song.ancl --denoise 4              # optional noise reduction, smaller file
./ancle/build/ancle tags song.ancl --cover-out cover.jpg              # list tags, save the cover
./ancle/build/ancle tag song.ancl --tag title="New title" --cover cover.png
```

`encode` copies the source's tags (title, artist, album, ...) and cover art when it can read the
source with `ffprobe`; `--no-tags`, `--tag KEY=VALUE`, `--cover FILE` and `--no-cover` change
that. `decode` writes the text tags into the WAV file's INFO chunk. `anle` takes the same options.

To install the token model system-wide (only needed for streams made with an external model):

```bash
mkdir -p ~/.local/share/ancle/models && cp ancle/models/*.anlm ~/.local/share/ancle/models/
```

## ANLE and the `anle` tool

```bash
cmake -S anle -B anle/build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C anle/build
./anle/build/anle_tests
./anle/build/anle encode song.wav song.anne        # lossless; --level 1..9 for nearly lossless
./anle/build/anle test song.anne
./anle/build/anle decode song.anne song-out.wav
```

ANLE needs only a C++17 compiler and CMake. Details in `docs/ANLE.md`.

## The VMF1 tool

```bash
export PYTHONPATH=$PWD/python
python3 -m vmf1 backends                                   # which encoders work on this machine
python3 -m vmf1 encode clip.mkv clip.vmf1 --video av1-sw --crf 32
python3 -m vmf1 convert legacy-h264-or-h265.mp4 converted.vmf1 --video av1-sw  # H.264/x264 or HEVC/x265 -> VMF1 + ANCLE audio
python3 -m vmf1 convert legacy-h264-or-h265.mp4 audio.ancl --audio-bitrate 128  # first audio stream -> standalone ANCLE file
python3 -m vmf1 encode clip.mkv clip.vmf1 --video hevc-hw --audio-bitrate 128
python3 -m vmf1 encode clip.mkv clip.vmf1 --video av2-sw --preset 6 --audio-layers 2
python3 -m vmf1 info clip.vmf1
python3 -m vmf1 verify clip.vmf1
python3 -m vmf1 export clip.vmf1 clip.mkv                  # AV1/HEVC stream copy + decoded audio
python3 -m vmf1 demux clip.vmf1 --video v.ivf --audio a.ancl
python3 -m vmf1 play clip.vmf1                             # needs ffplay (and avmdec for AV2)
```

Hardware back ends: VAAPI uses `/dev/dri/renderD128` (override with `VMF1_VAAPI_DEVICE`), QSV
initialises its own device, NVENC needs the NVIDIA driver. NVENC AV1 needs an RTX 40-series or
newer GPU; the GTX 1080 can use `hevc-hw` (hevc_nvenc).

## AVM (AV2 reference encoder and decoder)

```bash
git clone --depth 1 https://github.com/AOMediaCodec/avm.git
cmake -S avm -B avm/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_TESTS=0 -DENABLE_DOCS=0
ninja -C avm/build avmenc avmdec
export PATH=$PWD/avm/build:$PATH      # or VMF1_AVMENC=/path/avmenc VMF1_AVMDEC=/path/avmdec
```

AVM is a reference encoder and is slow (about 30 s for 6 s of 320×180 at `--preset 8` on 4 cores
here). SVT-AV2, once installed as `svtav2` (or `VMF1_SVTAV2=...`), is tried first.

## Amplitude SDK plugin

```bash
AMPLITUDE_SDK=/path/to/AmplitudeAudioSDK ./amplitude/build_test.sh
```

builds `build/amplitude/libAmplitudeAncleCodec.so` (for `Engine::LoadPlugin()`) and
`build/amplitude/test_ancle_amplitude`, then runs the test. Details, dependencies and how to use the
codec in a game: `amplitude/README.md`.


`convert` accepts any input that the installed FFmpeg/ffprobe can demux and decode. The source video is decoded and re-encoded to the selected VMF1 video codec; it is not stream-copied or relabelled. Audio is decoded to PCM before ANCLE encoding. `.ancl` is audio-only, while `.vmf1` carries video and ANCLE audio. The standalone `.ancl` output uses libancle's native file writer so it includes valid checksums, page boundaries, seek index, and trailer.