# ANCL and ANNE versions

| version | git tag | library | bitstream |
|---|---|---|---|
| ANCL 1.0, ANNE 1.0 | `v1.0` | ancle 0.1.0, anle 0.1.0 | ANCLE v1, ANLE 1 |
| ANCL 1.1, ANNE 1.1 | `v1.1` | ancle 1.1.0, anle 1.1.0 | ANCLE v1 (v2 for > 8 channels or ambisonics), ANLE 1 |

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

## ANNE 1.1

Same coding and the same `.anne` files as 1.0, with up to 16 channels (1.0: 8). Checked on a
12-channel 7.1.4 test file: bit-identical after decoding, and `anle_tests` pass.
