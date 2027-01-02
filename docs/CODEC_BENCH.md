# Codec benchmark

`python/bench/codec_bench.py` compares every ANCL (ANCLE) and ANNE (ANLE) version with FLAC, ALAC,
MP3, AAC, M4A, Ogg Vorbis and Opus on your own music, and writes a table, a JSON file and an HTML
report with charts.

```bash
python3 python/bench/codec_bench.py "song.flac" --out bench-out/
python3 python/bench/codec_bench.py "song.flac" --out quick/ --start 60 --duration 30 --bitrates 128
python3 python/bench/codec_bench.py "song.flac" --out spatial/ --spatial          # adds 7.1.4 and ambisonics
python3 python/bench/codec_bench.py a.flac b.flac --out two/ --codecs ancl,opus,mp3 --versions "ancl=1.0,1.1"
xdg-open bench-out/report.html
```

It needs Python ≥ 3.11, NumPy, SciPy (only for `--spatial`), soundfile, FFmpeg with libmp3lame,
libvorbis and libopus (Arch's `ffmpeg` has all three), CMake and a C++ compiler for the ANCL and
ANNE builds. PEAQ scores are added when GstPEAQ's `peaq` is on `PATH` (or `--peaq PATH`); without
it the PEAQ column says n/a. Nothing is installed by the script.

## ANCL and ANNE versions

`python/bench/codecs.toml` lists the versions. Each line is a version name and where it comes from:

```toml
[ancl]
"1.0" = { ref = "v1.0" }            # git tag, branch or commit of this repository
"1.1" = { ref = "v1.1" }
"dev" = { ref = "worktree" }        # the files on disk now, uncommitted changes included
"mine" = { bin = "~/bin/ancle" }    # a ready-built binary
"1.1-acm" = { ref = "v1.1", args = ["--entropy", "acm"] }
```

ANCLS, the studio version, has its own table (`[ancls]`, `"1.1" = { ref = "ancls-1.1" }`). It is
VBR with an error bound, so each ANCLS version runs once, at the size it comes out, not at every
bitrate (`--codecs ancls`, `--versions "ancls=1.1"`). `--merge` adds such runs to the results
already in `--out` instead of starting over:

```fish
python3 python/bench/codec_bench.py song.flac --out results/codec_bench --codecs ancls --merge
```

A `ref` is exported with `git archive` and built once into `~/.cache/vmf1-bench/builds/`, so old
versions keep working after the code moves on. To add a future version, tag it (`git tag v1.2`)
and add `"1.2" = { ref = "v1.2" }`. `--versions "ancl=1.1,dev;anne=1.0"` picks some of them.

## What is measured

Lossless codecs (FLAC level 8, ALAC, ANNE) run on the source at its own rate and depth and are
checked sample for sample; the table gives size as a share of raw PCM and speed.

Lossy codecs (ANCL, MP3, AAC, M4A, Ogg Vorbis, Opus) all get the same reference: the source
resampled to 48 kHz with SoX's resampler (Opus and MP3 work at 48 kHz at most). Each decoded file
is lined up with the reference by cross-correlation, then measured:

| column | what it is |
|---|---|
| kbit/s | file size over duration (the codecs miss the target by different amounts) |
| NMR dB | noise-to-mask ratio, mean over frames: how far the coding noise is under an estimated masking threshold (lower is better) |
| audible-level % | share of frames where the noise in some half-Bark band is 1.5 dB or more over the mask |
| SNR, seg SNR | waveform SNR over the whole file, and the median over 50 ms blocks with sound in them |
| max err, 99.9 % err | largest and 99.9th-percentile sample error, dBFS |
| top end kHz | per frame, the highest frequency up to which the coded level stays within 20 dB of the original (median) |
| 16–20k SNR | SNR between 16 and 20 kHz |
| 20.6–24k err % | relative RMS error from 20.6 to 24 kHz, whole file (`band_error.py`; ANCLS keeps it under 1.01 %) |
| LSD | log-spectral distance |
| PEAQ | ODG from GstPEAQ, when installed |
| delay, length Δ | samples of delay found, and samples gained or lost at the ends |

NMR and the audible-level share come from a Johnston-style masking model written for this script
(Schroeder spreading, tonality from spectral flatness, Terhardt's threshold of hearing), separate
from ANCL's own psychoacoustic model. Both are models of hearing and can be wrong; they are not a
listening test. The SNR columns measure waveform error, which a perceptual codec is free to spend
where it is not heard, so a codec can have worse SNR and sound better.

"aac" is FFmpeg's built-in AAC encoder in a raw ADTS `.aac` stream and "m4a" the same encoder in
an MP4 file, so they differ only in container overhead. Apple's and Fraunhofer's encoders are not
used.

## Spatial audio

`--spatial` builds two test signals from the first input (the first minute, or `--duration`):

* a **7.1.4** bed (12 channels: FL FR FC LFE BL BR SL SR TFL TFR TBL TBR), written as
  WAVE_FORMAT_EXTENSIBLE with that channel mask;
* **first-order ambisonics** (4 channels, AmbiX: ACN order, SN3D).

They are delays and filters of the stereo mix, not real recordings, so they test that multichannel
coding works and what it costs, not how a real immersive mix sounds. Codecs that cannot take the
channel count are listed as skipped: MP3 takes 2 channels; FFmpeg's AAC, Vorbis, FLAC and ALAC
encoders take 8; Opus takes them all (mapping family 2 for ambisonics, 255 for 7.1.4); ANCL and
ANNE take 16 from version 1.1 (1.0 takes 8). ANCL 1.1 is given `--ambisonic` for the ambisonic file;
ANCL 1.0 has no such mode and codes it as four speaker channels, which the report notes.

Results from Rayla's PC are in `results/codec_bench/` and summarised in `ANCLE_VERSIONS.md`.
