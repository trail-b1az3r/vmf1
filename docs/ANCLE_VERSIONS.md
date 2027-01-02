# ANCL and ANNE versions

| version | git tag | library | bitstream |
|---|---|---|---|
| ANCL 1.0, ANNE 1.0 | `v1.0` | ancle 0.1.0, anle 0.1.0 | ANCLE v1, ANLE 1 |
| ANCL 1.1, ANNE 1.1 | `v1.1` | ancle 1.1.0, anle 1.1.0 | ANCLE v1 (v2 for > 8 channels or ambisonics), ANLE 1 |
| ANCLS 1.1 (studio) | `ancls-1.1` | ancle 1.1.1 | ANCLE v1 (v2 for > 8 channels or ambisonics), profile bit 1 |

`python/bench/codecs.toml` builds each tag for the codec benchmark (`CODEC_BENCH.md`).

## ANCL 1.1

### What was wrong in 1.0

The Money For Nothing report (192 kHz/24-bit FLAC, ANCL 1.0 at 128 kbit/s) showed ANCL's error
about 21 dB under the music, the top end stopping near 17.7 kHz, and a largest sample error of
−9.4 dBFS. Measured against MP3, AAC, Ogg Vorbis and Opus at the same bitrate on the same song,
the waveform error itself is ordinary for a 128 kbit/s perceptual codec: on 150–240 s of the song,
SNR was 18.7 dB for ANCL 1.0, 17.7 for MP3, 19.3 for AAC, 18.3 for Ogg and 17.8 for Opus, and the
largest sample error −11 to −14 dBFS for all of them. Two things were ANCL's own:

1. **The top end was cut at about 17 kHz at any bitrate.** The threshold of hearing in the
   psychoacoustic model (Terhardt's formula, full scale = 96 dB SPL) rises by about 18 dB per kHz
   above 16 kHz, so every band above roughly 17 kHz counted as inaudible and was dropped, whatever
   `--lowpass` said. `--lowpass 20000` made no difference at all.
2. **Too many frames had noise above the mask.** With the independent masking model in the
   benchmark, 26 % of frames had a band whose noise was 1.5 dB or more over its mask, against 14 %
   for Opus and 16 % for AAC. The cause was the upward spread of masking: 12 dB/Bark is a low-level
   slope; at music levels masking spreads further up (PEAQ's level-dependent slope is about
   8 dB/Bark at 80 dB SPL), so 1.0 spent bits hiding noise that was already masked and ran short
   elsewhere.

Checked and found fine: no coefficient was ever clipped at the quantiser limit, and the scale
factor delta limit never forced a band to move. A rate-control change (steering ABR over several
seconds instead of a few frames) was tried and dropped: it did nothing on dense passages and made
the quiet intro worse.

### Changes

* **Threshold of hearing above 14 kHz** rises at most 6 dB per kHz (`athDb` in
  `ancle/src/encoder.cpp`).
* **Noise bands above the low-pass**: between the coded bandwidth and 20 kHz (`--hf-noise HZ`,
  `--no-hf-noise` for 1.0 behaviour), each band's level is sent with the existing noise band type
  and the decoder fills it with noise. It costs a few bits per band and keeps the top end.
* **Upward masking slope** 7 dB/Bark (was 12), tonality scale 30 (was 20).
* **Up to 16 channels** (7.1.4, 9.1.6, 3rd-order ambisonics) and **`--ambisonic`** input (ACN,
  SN3D; every channel coded on its own). These streams are bitstream version 2, which 1.0 refuses
  with "unsupported ANCLE bitstream version" rather than playing wrongly. `ancle info` shows
  "ambisonic".
* Everything else writes version 1 streams as before: **ANCL 1.0 decodes ANCL 1.1 stereo files
  sample for sample the same as 1.1 does** (checked: max difference 0).

The psychoacoustic constants can still be overridden for experiments with the `ANCLE_*`
environment variables in `encoder.cpp` (for example `ANCLE_SU=12 ANCLE_TB=20 ANCLE_ATHS=0
ANCLE_HFATH=0` gives 1.0's psychoacoustics back).

### Measured

Money For Nothing, 48 kHz (resampled from the 192 kHz FLAC with SoX), ABR 128 kbit/s, three
90-second parts. "v1.0" is the 1.1 encoder with 1.0's settings, which gives 1.0's numbers.

| part | version | audible-level frames | NMR dB | SNR dB | top end kHz | largest error dBFS |
|---|---|---:|---:|---:|---:|---:|
| 0:00–1:30 (intro) | 1.0 | 5.8 % | −11.9 | 22.6 | 13.7 | −18.6 |
| | 1.1 | 2.9 % | −12.2 | 23.4 | 13.7 | −18.5 |
| 2:30–4:00 | 1.0 | 25.8 % | −10.0 | 18.7 | 17.2 | −13.3 |
| | 1.1 | 16.7 % | −9.8 | 19.2 | 20.5 | −12.6 |
| 5:30–7:00 | 1.0 | 29.0 % | −9.6 | 18.2 | 17.2 | −12.4 |
| | 1.1 | 21.7 % | −9.5 | 18.6 | 20.5 | −12.4 |

For comparison on 2:30–4:00 at 128 kbit/s: Opus 14.2 % (−10.9 dB NMR, 20.5 kHz top end), AAC
16.1 %, MP3 22.2 %, Ogg 26.0 %.

Whole song (8:26), with the real 1.0 and 1.1 builds from their tags, from
`results/codec_bench/` (share of frames with audible-level noise / SNR):

| kbit/s | ANCL 1.0 | ANCL 1.1 |
|---:|---|---|
| 96 | 67.3 % / 15.8 dB | 67.4 % / 16.1 dB |
| 128 | 19.9 % / 18.7 dB | 13.0 % / 19.2 dB |
| 192 | 4.0 % / 23.3 dB | 0.1 % / 24.8 dB |
| 256 | 2.5 % / 25.7 dB | 0.0 % / 29.1 dB |
| 320 | 1.5 % / 26.8 dB | 0.0 % / 32.5 dB |

Top end: 1.0 stops at 17.2 kHz at every bitrate, 1.1 reaches 19.3–20.5 kHz. At 128 kbit/s the
others score MP3 17.1 %, AAC 11.4 %, Ogg 30.7 %, Opus 15.8 %. Spatial: on a 7.1.4 mix at
768 kbit/s ANCL 1.1 scores 8.5 % (Opus 10.5 %); on first-order ambisonics at 256 kbit/s 1.1 scores
1.2 % against 12.1 % for 1.0 (as plain 4 channels), AAC 5.4 % and Opus 12.5 %. ANCL 1.0 and
ANNE 1.0 cannot code 7.1.4 (8-channel limit).

Limits: the settings were chosen on this one song with the benchmark's masking model, which uses
the same kind of spreading function, so part of the gain may be agreement between two models
rather than audibility. Mean NMR got slightly worse on the louder parts (noise is spread more
evenly instead of peaking in a few frames). PEAQ was not available on the test machine and no
listening test was done; both are the next check, together with the older benchmark files in
`BENCHMARKS.md`.

## ANCLS 1.1 (studio)

ANCLS is ANCL 1.1 with an error bound on top of its perceptual coding. It is still lossy, but from
20.6 kHz up the coded sound stays close to the original waveform:

* **20.6 kHz to 24 kHz: at most 1.01 % off**, at any sample rate;
* **above 24 kHz (96 kHz and higher files): at most 8.1 % off.**

"% off" is the relative RMS error of the band: the error's energy over the original's, square
root. 1.01 % is 39.9 dB under the music, 8.1 % is 21.8 dB under it. Below 20.6 kHz ANCLS codes
exactly like ANCL 1.1 (at VBR quality 8 unless `-q` is given).

```fish
ancle encode song.wav song.ancls                 # the .ancls name turns the studio mode on
ancle encode song.wav song.ancl --studio         # the same in a .ancl file
ancle encode song.wav song.ancls --studio-from 0 # bound the whole band, not only 20.6 kHz up
python3 -m vmf1 convert song.flac song.ancls
python3 python/bench/band_error.py song.wav decoded.wav   # check the error per band
```

### How it works

1.1 stops coding near 20 kHz and sends only a level for the bands above, which the decoder fills
with noise, so its error there is about 100 %. ANCLS codes every band to Nyquist and, in every band
that reaches above 20.6 kHz (and a guard band of 1.5 kHz below it), lowers the step size until the
quantisation noise is under the bound. Details:

* **The quietest part of a band sets the step.** A band has one step size, so its noise is flat
  across it; the bound is taken from the quietest 200 Hz group in the band, so every part of the
  band keeps its own error, not just the band on average. Groups under -130 dBFS hold no sound
  (a resampler's stop band just under Nyquist) and do not count.
* **Never noise substitution** and no in-band noise filling in the bounded bands, no low-pass.
* **Mid/side** still works: each of mid and side gets half of the smaller channel bound, so left
  and right each stay within their own.
* **Scale factor limits only refine.** The bitstream limits the step change from one band to the
  next; ANCLS refines earlier bands rather than coarsening a bounded one to fit.
* **Margin:** the encoder aims at 80 % of the 1.01 % bound (MDCT-domain noise against a
  different measuring transform) and at the full 8.1 % (the group rule already leaves room).
* **Same bitstream.** Nothing new is sent; the header's profile bit 1 only says "ANCLS". ANCLE
  1.0 plays ANCLS stereo files sample for sample the same as 1.1 (checked: max difference 0 on
  the whole song).
* The bitrate follows from the bound, so VBR is the mode to use; `--denoise` is refused (it
  changes the sound on purpose).

### Measured

Money For Nothing (8:26, from the 192 kHz/24-bit FLAC, resampled with SoX), measured with
`python/bench/band_error.py` against the file that went into the encoder. "Worst second" is the
worst 1-second stretch of either channel.

| | 48 kHz ANCLS | 96 kHz ANCLS |
|---|---:|---:|
| size, bitrate | 26.6 MB, 420 kbit/s | 70.0 MB, 1106 kbit/s |
| 20.6–24 kHz, whole song | 0.21 % | 0.34 % |
| 20.6–24 kHz, worst second | **0.77 %** | **0.82 %** |
| 24–48 kHz, whole song | – | 2.35 % |
| 24–48 kHz, worst second | – | **3.47 %** (worst 4 kHz slice: 4.87 %) |
| below 20.6 kHz (as ANCL 1.1 q8), whole song | 6.3 % | 6.1 % |

For comparison, ANCL 1.1 is about 100 % off from 20.6 kHz up (noise instead of the waveform).

In 500 Hz slices of the 48 kHz file, every slice up to 23.1 kHz stays under 1.01 % in every
second (worst 0.95 %). The one exception is **23.1–23.6 kHz at 48 kHz**: the resampler's roll-off,
where the music is at -85 dBFS, 40 to 70 dB under the rest of its band. Its whole-song error is
0.34 %, but its worst 1 % of seconds are over 1.7 % (worst 4.6 %), because one band's quantiser spans
about 104 dB and cannot follow a drop that steep. 23.6–24 kHz is silent there (-132 dBFS). At
96 kHz the same frequencies are ordinary music and stay under the bound.

In the codec benchmark (`results/codec_bench/`, added with `--merge`) ANCLS 1.1 on the same song
comes out at 420 kbit/s with 0.2 % audible-level frames and 24.0 dB SNR (ANCL 1.1 at 320 kbit/s:
0.0 %, 32.5 dB; the bound spends its bits above 20.6 kHz, not below). On the made-up spatial
files it takes 2220 kbit/s for 7.1.4 and 818 kbit/s for first-order ambisonics, with 0.23 % error
from 20.6 to 24 kHz on both. The 20.6–24k column is empty for the older rows until the whole
benchmark is run again.

Cost: ANCLS at 48 kHz is about the bitrate of a high-quality lossy file plus the precise top
band; at 96 kHz the bound above 24 kHz roughly doubles the size again. Both are well under the
FLAC (about 5600 kbit/s for this 192 kHz/24-bit file). No listening test was done.

## ANNE 1.1

Same coding and the same `.anne` files as 1.0, with up to 16 channels (1.0: 8). Checked on a
12-channel 7.1.4 test file: bit-identical after decoding, and `anle_tests` pass.
