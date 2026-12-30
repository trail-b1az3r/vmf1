# ANLE — Advanced Next Lossless Encoder

ANLE is ANCLE's lossless sibling. It codes integer PCM (8, 16, 24 or 32-bit, 1–8 channels, any
sample rate) into `.anne` files. By default it is **lossless**: decoding gives back every sample
bit for bit, and the file stores a SHA-256 hash of the PCM so `anle test` can prove it.

Levels 1–9 are **nearly lossless**: in blocks where the masking threshold allows it, the lowest
bits are rounded away before lossless coding. The file can then be at most `6.35 % × level / 9`
smaller than the lossless file (so at most 6.35 % at level 9), and the encoder enforces that cap
over the whole file. A nearly lossless file decodes exactly to the rounded PCM, and its hash covers
that PCM.

There is no bitrate ceiling: a file takes whatever its audio needs. 24-bit 96 kHz stereo music
measured 1.94 Mbit/s losslessly, 24-bit 192 kHz stereo 2.60 Mbit/s.

## Usage

```bash
cmake -S anle -B anle/build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C anle/build
./anle/build/anle_tests

./anle/build/anle encode song.wav song.anne                 # lossless
./anle/build/anle encode song.wav song.anne --level 9       # nearly lossless, at most 6.35 % smaller
./anle/build/anle test song.anne                            # decode and check the PCM hash
./anle/build/anle decode song.anne out.wav
./anle/build/anle decode song.anne - --start 60 | ffplay -nodisp -autoexit -
ffmpeg -i song.flac -f wav - | ./anle/build/anle encode - song.anne
./anle/build/anle encode movie.mp4 movie.anne               # audio of an H.264/x264 or H.265/x265 video
./anle/build/anle encode album.m4a album.anne               # .m4a (AAC or ALAC), or anything FFmpeg reads
PYTHONPATH=python python3 -m vmf1 convert movie.mkv movie.anne   # the same through the vmf1 tool
```

Input that isn't WAV goes through FFmpeg (`ffmpeg` and `ffprobe` must be on `PATH`): ANLE codes the
first audio stream at the source's own bit depth, for example 24-bit for a 24-bit ALAC file. Lossy
sources such as AAC are decoded to 16-bit by default, which is what they are normally played at;
`--bits 24` keeps more of the decoder's output. The result is a lossless copy of what FFmpeg
decodes, sample for sample, but it can't bring back what the lossy encoder removed, and it is
usually several times bigger than the AAC it came from (about 700 kbit/s against 128–256 kbit/s
for CD-rate stereo).

Options: `--block N` (frames per block, default 8192; every block is a seek point) and
`--effort N` (0–9, how many predictor orders are measured; default 5). Floating-point WAV is
refused, because ANLE codes integers; convert it to 24-bit first.

## How it works

Each block (8192 frames by default) is coded on its own, with one range coder:

1. **Near-lossless rounding** (levels 1–9 only). For 2048-sample Hann segments of each channel,
   the energy in half-Bark bands gives a masking threshold (spreading of −27 dB/Bark towards lower
   and −12 dB/Bark towards higher frequencies, an offset of 26 − 1.2 × level dB, floored by the
   absolute threshold of hearing with full scale at 100 dB SPL). Rounding to multiples of 2^k adds
   white noise of power 4^k/12; k is the largest value whose noise stays under the threshold in
   every band of every segment. The encoder then tries that k (and one less), and keeps a rounded
   block only if the running saving stays within the cap.
2. **Wasted bits.** If every sample of a channel is a multiple of 2^k, the channel is shifted down
   by k.
3. **Stereo.** For two channels, L/R, L/S, R/S or M/S (S = L − R, M = (L + R) >> 1), chosen per
   block by a cheap second-order cost estimate.
4. **LPC.** Autocorrelation of a Tukey-windowed copy, Levinson–Durbin up to order 32,
   15-bit quantised coefficients with error feedback. Candidate orders are ranked by the
   Levinson error, and the best few are measured on the real residual.
5. **LMS.** A cascade of normalised sign-data LMS stages on the LPC residual: 16 taps, or 16 then
   256 taps, kept only when it lowers the cost. All integer, so encoder and decoder agree on every
   platform. The long stage is what makes high-resolution audio compress well. Its step sizes
   (1/12 and 1/6) were picked by measuring a handful of values on three of the benchmark files
   (`vocal_music`, `ambient_rain` and the 96 kHz version of `vocal_music`), so those three files
   are not independent of the tuning.
6. **Entropy coding.** Each residual is zigzag-mapped. Its bit length is coded with an adaptive
   model chosen by the bit length of a running mean of recent magnitudes (26 contexts). The bit
   below the leading one gets an adaptive model per bit length, and the rest are raw bits.
   Constant channels and channels that would not compress are stored directly.

## `.anne` file layout

All integers are little-endian.

| field | size | notes |
|---|---|---|
| magic | 4 | `ANLE` |
| version | 1 | 1 |
| header size | 2 | 51 |
| sample rate | 4 | |
| channels | 1 | 1–8 |
| bits | 1 | 8, 16, 24 or 32 |
| channel mask | 4 | WAVE_FORMAT_EXTENSIBLE mask, 0 = default |
| total frames | 8 | 0 if unknown (written to a pipe) |
| block size | 4 | frames per block |
| level | 1 | 0 lossless, 1–9 nearly lossless |
| exact | 1 | 1 if the decoded PCM equals the input bit for bit |
| PCM hash | 16 | first 16 bytes of SHA-256 over the decoded samples, each as a little-endian int32 |
| CRC-32 | 4 | of the header bytes before it |

Then the blocks: `ANLB`, u64 first frame, u32 frames, u32 payload size, u32 CRC-32 (of first
frame through payload size, then the payload), payload. Then the index: `ANIX`, u32 count, and for
each block u64 first frame and u64 file offset. Then, optionally, the tags chunk: `ANMD`, u32 size,
u32 CRC-32 of the payload, payload (title, artist, album, cover art and so on; the same payload as
the `.ancl` tags chunk in `docs/ANCLE_BITSTREAM.md`). Then the trailer: u64 index offset, `ANED`.
Tags are never part of the PCM hash, so editing them leaves `anle test` passing.

A decoder that meets a block with a bad CRC, or a gap in the frame numbers, outputs silence of the
right length, keeps going, and reports it. `anle test` and a full `anle decode` exit with status 3
when the PCM hash does not match.

## C API and FFmpeg

`anle/include/anle/anle.h` is a small C API over the codec (header parsing, block decode, block
encode with the 6.35 % cap, final header with the PCM hash), built as `libanle.so` and installed
with `cmake --install`. The FFmpeg fork in `ffmpeg/` uses it for its `libanle` decoder and encoder
and its `.anne` demuxer and muxer:

```bash
ffmpeg -i song.flac -c:a libanle song.anne
ffmpeg -i song.anne song.wav
```

In FFmpeg a packet is a `u32le` frame count followed by one block payload, and the extradata is
the 51-byte header.

`anle_read_tags(path, callback, user)` lists a file's tags and cover art (one callback per item),
for players that want to show them. `ancle_read_tags` does the same for `.ancl`.

## Measured results

Measured on 29 Dec 2026 on the build machine (4 vCPU Intel Xeon at 2.1 GHz) with
`python3 bench/anle_bench.py`, on the 17 benchmark files of `BENCHMARKS.md` (16-bit, 16–44.1 kHz)
plus the vocal track resampled to 24-bit 96 kHz and 192 kHz with FFmpeg's soxr resampler. The
other codecs are FFmpeg 6.1.1's encoders: FLAC at levels 8 and 12, WavPack at its highest level
(`-compression_level 8`), TTA and ALAC. Raw rows: `results/anle_results.json`.

| codec | total size, % of WAV | every file bit-exact | encode × real time | decode × real time |
|---|---:|---|---:|---:|
| **ANLE (lossless)** | **31.36** | yes | 15 | 35 |
| ANLE level 3 | 30.71 | no (nearly lossless) | 8 | 38 |
| ANLE level 6 | 30.05 | no (nearly lossless) | 8 | 39 |
| ANLE level 9 | 29.38 | no (nearly lossless) | 8 | 39 |
| WavPack, highest level | 32.26 | yes | under 1 | 120 |
| FLAC -12 | 34.64 | yes | 40 | 256 |
| FLAC -8 | 35.93 | yes | 90 | 306 |
| TTA | 40.66 | yes | 103 | 205 |
| ALAC | 49.85 | yes | 100 | 135 |

Speeds are medians over all files on one core; FFmpeg's include its start-up time.

Per file, lossless size as % of WAV, and what level 9 did:

| file | ANLE | FLAC -8 | FLAC -12 | WavPack | level 9 saving vs ANLE lossless | level 9 largest change | level 9 SNR |
|---|---:|---:|---:|---:|---:|---:|---:|
| ambient_rain | 62.9 | 68.2 | 64.8 | 63.0 | 6.22 % | 1 LSB | 69 dB |
| ambient_sea_waves | 53.9 | 59.7 | 56.3 | 55.4 | 6.31 % | 1 LSB | 71 dB |
| bass_heavy_drum_bass | 40.7 | 42.1 | 42.0 | 40.7 | 6.33 % | 1 LSB | 70 dB |
| dense_electronic | 36.1 | 38.8 | 38.3 | 37.1 | 6.29 % | 1 LSB | 78 dB |
| heldout_ragtime | 32.7 | 35.8 | 35.4 | 35.1 | 6.30 % | 1 LSB | 78 dB |
| heldout_tchaikovsky | 36.5 | 38.6 | 38.1 | 37.5 | 6.30 % | 1 LSB | 74 dB |
| heldout_waltz | 28.7 | 33.1 | 31.8 | 30.8 | 6.30 % | 1 LSB | 71 dB |
| high_freq_birdsong | 36.3 | 44.2 | 40.7 | 41.7 | 6.20 % | 1 LSB | 75 dB |
| high_freq_crickets | 46.3 | 51.9 | 48.9 | 52.4 | 6.11 % | 1 LSB | 76 dB |
| instrumental_strings | 42.6 | 46.5 | 45.4 | 45.4 | 6.30 % | 1 LSB | 74 dB |
| instrumental_trumpet | 22.6 | 25.7 | 25.4 | 24.0 | 6.06 % | 1 LSB | 74 dB |
| sfx_clock_tick | 29.9 | 32.0 | 31.8 | 27.7 | 6.10 % | 1 LSB | 59 dB |
| sfx_door_knock | 9.2 | 11.4 | 11.3 | 9.0 | 5.60 % | 1 LSB | 66 dB |
| sfx_fireworks | 39.4 | 42.3 | 42.0 | 40.0 | 6.29 % | 1 LSB | 64 dB |
| sfx_glass_breaking | 11.7 | 14.2 | 14.1 | 11.7 | 5.88 % | 1 LSB | 74 dB |
| speech_librispeech16k | 55.2 | 57.9 | 57.6 | 54.8 | 6.22 % | 1 LSB | 77 dB |
| vocal_music | 49.3 | 54.0 | 51.8 | 52.0 | 6.31 % | 1 LSB | 79 dB |
| vocal_music_24bit_192k | 21.6 | 27.1 | 25.4 | 21.8 | 6.31 % | 1 LSB | 127 dB |
| vocal_music_24bit_96k | 35.9 | 41.5 | 40.1 | 36.2 | 6.33 % | 1 LSB | 126 dB |

* ANLE is the smallest on 16 of the 19 files. WavPack is smaller on the clock tick, the door knock
  and the speech file, and within 0.1 % of ANLE on the drum and bass and glass breaking files.
* ANLE is much slower than FLAC (about 5× slower to decode), mostly because of the 256-tap
  adaptive stage. It still decodes 24-bit 192 kHz stereo faster than real time.
* Level 9 rounded away exactly one least significant bit where it rounded anything, and saved
  5.6–6.3 % against lossless, never more than 6.35 %. No listening test has been done; the
  "inaudible" part rests on the masking model.
* The music sources are decoded Ogg Vorbis, and the high-resolution files are resampled from a
  44.1 kHz file, so their empty top octave makes them easier to compress than real 96 or 192 kHz
  recordings.

Robustness (same script): seeking to 4 positions gave output identical to a full decode; files cut
at 10 %, 50 % and 90 % decoded their intact prefix without a crash; 1, 10 and 100 flipped bits gave
the full length with the damaged blocks muted and a failed PCM hash reported; encoding from stdin
gave a byte-identical file. The unit tests (`anle_tests`) round-trip 600 synthetic cases: 8, 16,
24 and 32-bit, 1, 2, 3, 6 and 8 channels, silence, noise, full-scale square waves, impulses, and
lengths from 1 to 4,097 samples.


## Limits

* The masking analysis covers each block with 2048-sample segments at a 1024-sample hop, so the
  first and last ~512 samples of a block weigh less in it. A sharp attack right at a block edge
  could get slightly more rounding than a centred analysis would allow.
* "Inaudible" for levels 1–9 rests on the masking model, not on a listening test.
* `.anne` files are read into memory when decoding (about 5 MB per minute of CD-quality stereo).
* Players: none supports `.anne` yet; decode to WAV or pipe into ffplay as above.
