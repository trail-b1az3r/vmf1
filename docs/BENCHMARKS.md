# Benchmarks

Every number here was measured on the build machine (4 vCPU Intel Xeon at 2.1 GHz, no GPU,
Ubuntu, FFmpeg 6.1.1 with libopus 1.4) on 26 Dec 2026, with the code in this repository. None are
estimates. Rerun them with the commands at the end.

## Read this first

* **PEAQ is the only quality measure.** PEAQ (ITU-R BS.1387, GstPEAQ "advanced" mode) gives an
  Objective Difference Grade from 0 (no audible difference) to −4 (very annoying). It is a model,
  not a listening test, and it is known to misjudge some codec artefacts. No listening or ABX test
  has been done. ViSQOL could not be used: its Python package needs a download host that is
  blocked from the build machine, and building it from source needs Bazel and TensorFlow
  downloads that were also unreachable.
* **The music is already lossy.** The openly licensed music reachable from the build machine is
  librosa's example set, stored as high-bitrate Ogg Vorbis. Results on lossless studio masters may
  differ.
* **Tuning overlap.** ANCLE's psychoacoustic defaults were tuned with PEAQ on 12 s excerpts of five
  songs; three of them (strings, trumpet, vocal) overlap the benchmark's music files. Those rows
  favour ANCLE. The three `heldout_*` files and all sound effects, ambience and speech were not
  used for tuning.
* **Competitors.** Opus is libopus 1.4 through FFmpeg (`-b:a`, its default VBR). AAC is FFmpeg's
  built-in `aac` encoder, which is weaker than Apple's or Fraunhofer's: libfdk-aac, HE-AAC and the
  Apple encoder are not available here, so there is no HE-AAC comparison. FLAC is level 8, for
  reference sizes. Neural codecs (EnCodec, DAC) were not compared: their weights are hosted on
  Hugging Face, which the build machine cannot reach.
* **Bitrates differ.** Codecs miss the requested bitrate by different amounts (Opus overshoots on
  music, everything undershoots on sparse sound effects), so the comparison table interpolates
  each codec's PEAQ at ANCLE's actual bitrate, in log bitrate, only between measured points. "n/a"
  means that codec has no measurements around that bitrate.

## Quality at equal bitrate

ANCLE in its default mode (MIX entropy coding with the built-in ANCLE-LM model, ABR). PEAQ ODG,
higher is better.

| group | files | ANCLE minus Opus | ANCLE minus FFmpeg AAC |
|---|---|---:|---:|
| music, not used for tuning | 3 | +0.17 (6 points, ANCLE higher at 4) | +1.09 (6 of 6) |
| music, overlaps tuning | 5 | −0.23 (10 points, ANCLE higher at 3) | +1.11 (10 of 10) |
| ambience (rain, sea) | 2 | +0.66 (4 of 4) | +0.50 (4 of 4) |
| high frequency (birdsong, crickets) | 2 | +0.25 (2 of 4) | +0.85 (4 of 4) |
| sound effects | 4 | −0.06 (2 of 7) | +0.53 (8 of 8) |
| speech (16 kHz) | 1 | +0.17 (2 of 2) | +0.07 (2 of 2) |
| **all** | 17 | **+0.07** (17 of 33) | **+0.81** (34 of 34) |

So, by PEAQ on these files, ANCLE is about level with Opus overall (ahead on held-out music,
ambience and speech, behind on the songs it was tuned on and on clicks such as the clock tick)
and clearly ahead of FFmpeg's AAC encoder. PEAQ around −0.5 to −1 at 96–128 kbit/s stereo is
"perceptible but not annoying", not transparent.

Per file:

| file | kbit/s | ancle ODG | opus ODG | aac ODG |
|---|---:|---:|---:|---:|
| ambient_rain | 33 | -2.90 | -3.25 | n/a |
| ambient_rain | 49 | -1.80 | -2.50 | -2.39 |
| ambient_rain | 65 | -0.92 | n/a | -1.71 |
| ambient_sea_waves | 33 | -2.34 | -3.07 | n/a |
| ambient_sea_waves | 49 | -1.40 | -2.27 | -1.66 |
| ambient_sea_waves | 65 | -0.77 | n/a | -1.14 |
| bass_heavy_drum_bass | 64 | -2.40 | -1.48 | n/a |
| bass_heavy_drum_bass | 96 | -1.41 | -0.78 | -2.16 |
| bass_heavy_drum_bass | 128 | -0.81 | n/a | -1.39 |
| dense_electronic | 64 | -2.37 | n/a | n/a |
| dense_electronic | 96 | -1.16 | -0.72 | -2.12 |
| dense_electronic | 128 | -0.56 | -0.34 | -1.45 |
| heldout_ragtime | 65 | -1.93 | n/a | n/a |
| heldout_ragtime | 97 | -0.89 | -1.02 | -1.66 |
| heldout_ragtime | 129 | -0.40 | -0.49 | -1.11 |
| heldout_tchaikovsky | 65 | -2.09 | n/a | n/a |
| heldout_tchaikovsky | 97 | -0.92 | -0.91 | -1.63 |
| heldout_tchaikovsky | 129 | -0.48 | -0.46 | -1.08 |
| heldout_waltz | 64 | -2.15 | n/a | n/a |
| heldout_waltz | 96 | -0.86 | -1.44 | -2.93 |
| heldout_waltz | 128 | -0.30 | -0.54 | -1.95 |
| high_freq_birdsong | 65 | -2.92 | n/a | n/a |
| high_freq_birdsong | 97 | -1.96 | -1.81 | -2.44 |
| high_freq_birdsong | 129 | -1.25 | -1.11 | -1.84 |
| high_freq_crickets | 33 | -1.37 | n/a | n/a |
| high_freq_crickets | 50 | -0.52 | -1.24 | -1.78 |
| high_freq_crickets | 66 | -0.26 | -0.85 | -1.34 |
| instrumental_strings | 65 | -1.91 | n/a | n/a |
| instrumental_strings | 97 | -0.90 | -0.95 | -1.33 |
| instrumental_strings | 128 | -0.46 | -0.46 | -0.59 |
| instrumental_trumpet | 64 | -1.70 | n/a | n/a |
| instrumental_trumpet | 90 | -0.76 | -0.43 | -3.76 |
| instrumental_trumpet | 115 | -0.31 | -0.21 | -3.17 |
| sfx_clock_tick | 33 | -2.29 | n/a | n/a |
| sfx_clock_tick | 49 | -1.17 | -0.61 | -1.72 |
| sfx_clock_tick | 65 | -0.41 | -0.28 | -1.12 |
| sfx_door_knock | 12 | -2.03 | n/a | n/a |
| sfx_door_knock | 17 | -1.30 | n/a | -1.66 |
| sfx_door_knock | 22 | -0.58 | -1.56 | -0.73 |
| sfx_fireworks | 32 | -2.98 | -2.76 | n/a |
| sfx_fireworks | 48 | -1.52 | -1.78 | -1.79 |
| sfx_fireworks | 64 | -0.69 | n/a | -1.16 |
| sfx_glass_breaking | 13 | -2.29 | -1.73 | n/a |
| sfx_glass_breaking | 18 | -1.04 | -0.88 | -2.28 |
| sfx_glass_breaking | 23 | -0.60 | n/a | -1.08 |
| speech_librispeech16k | 32 | -0.16 | n/a | n/a |
| speech_librispeech16k | 48 | -0.14 | -0.32 | -0.19 |
| speech_librispeech16k | 64 | -0.00 | -0.17 | -0.10 |
| vocal_music | 65 | -2.55 | n/a | n/a |
| vocal_music | 97 | -1.27 | -1.40 | -2.12 |
| vocal_music | 129 | -0.55 | -0.67 | -1.20 |

The raw rows behind these tables (actual bitrate, PEAQ, SI-SDR, log-spectral distance, STOI,
encode and decode speed, memory, length error) are in `results/bench_results.json`,
`results/heldout_results.json` and `results/robustness.json`. Two notes on the other metrics there: ANCLE's log-spectral distance is high because it
low-passes (by default 18 kHz at 128 kbit/s stereo, 16.5 kHz at 96 and 14.5 kHz at 64) and LSD counts the
empty top band; SI-SDR is a waveform measure and does not track audibility. STOI on the speech
file: ANCLE 0.991 / 0.998 / 0.999 at 32 / 48 / 64 kbit/s, Opus 0.997 / 0.999 / 1.000, AAC 0.989 /
0.996 / 0.999.

## What the neural model adds

ANCLE-LM `ancle-lm-v1-big` (12 features, 64 and 48 hidden units, 4,736 parameters, int16
weights, integer-only inference) was trained on CPU for 6,000 steps (about 1.6 hours of audio
seen) on ESC-50 folds 1–4 and ten librosa recordings. On held-out validation tokens it codes
1.4569 bit/token against 1.4717 for the adaptive context model (ACM), 1.0 % fewer bits.

The quantised audio is identical in all entropy modes, so file size is the whole difference
(`python3 -m ancle_lm.evaluate`, quality 6):

| | ACM | LM only | MIX (default) |
|---|---:|---:|---:|
| 14 benchmark files, not in the model's training data | 2,251,463 bytes | −3.7 % | **−4.0 %** |
| 3 `heldout_*` music files (in its training data) | 1,273,232 bytes | −4.3 % | −4.7 % |

In ABR mode the saved bits go back into quality: at the same bitrate MIX scored higher PEAQ than
ACM at all 42 benchmark points, by +0.09 ODG on average (largest +0.19, trumpet at 64 kbit/s).

The cost is speed. Decoding the 30 s vocal file at 128 kbit/s on one core: ACM 278× real time,
MIX 27× real time; encoding 93× and 22×. Across the benchmark, MIX decodes at 24–240× real time
(slowest on dense stereo music). For many simultaneous voices in a game, `--entropy acm` gives
~4 % larger files and ten times cheaper decoding.

A smaller model (32 and 32 units) gained less: −4.05 % in MIX on all 17 files against −4.26 % for
the larger one, so the larger one is built in.

## Robustness and stress tests

`python3 -m bench.robustness` (all checks passed in the final run):

| check | result |
|---|---|
| determinism | encoding the same file twice gives identical bytes; decoding twice gives identical samples |
| streaming | the encoder fed in random chunks of 1–5,000 samples produces exactly the packets of the file encoder; packet-by-packet decoding equals file decoding |
| seeking | 8 random `--start` positions: output identical, sample for sample, to the same slice of a full decode |
| truncation | file cut at 1 % … 99.9 %: no crash, the decodable prefix is identical to the full decode |
| bit errors | 1, 10, 100 and 1,000 flipped bits (3 runs each): no crash, output finite; a damaged page is muted, not played as noise |
| missing page | a page removed from the middle: length kept, no noise burst (peak equals the clean decode's) |
| damaged header | rejected with "ANCLE header checksum mismatch" |
| layers | 3-layer encode: SNR 12.8 / 15.8 / 17.0 dB with 1 / 2 / 3 layers; `strip --layers 1` gives byte-for-byte the same audio as decoding with `--layers 1` |
| CBR | every packet exactly 185 bytes at 64 kbit/s and 371 bytes at 128 kbit/s |
| formats | 8, 16, 22.05, 32, 44.1, 48 and 96 kHz; mono, stereo and 5 channels; 1-sample, 100-sample and 1,023-sample files; silence, full-scale square wave, DC offset, isolated impulses: exact output length and finite output in every case |
| long file | 60 minutes of stereo music at 128 kbit/s (57.8 MB): encode 23.5× real time with 28 MB peak memory, decode 26.9× real time with 68 MB, output length exact, seeking to 5 s before the end takes 0.25 s. (Before the CLI was changed to stream WAV in and out during this testing, the same run peaked at 1.8 and 2.1 GB.) |

Packet loss is the weak spot. Each frame's entropy coding depends on the frames before it back to
the last keyframe, so after a lost packet the decoder fades out and stays silent until the next
keyframe:

| packets lost at random | audio muted, keyframe every 48 frames (~1.1 s) | keyframe every 8 frames (~0.19 s) |
|---:|---:|---:|
| 1 % | 24.7 % | 4.6 % |
| 5 % | 58.2 % | 18.8 % |
| 20 % | 91.0 % | 61.5 % |

`--keyint 8` costs little at the same quality (the ABR encoder at 128 kbit/s landed at 129.6
instead of 128.5 kbit/s), so it is the setting for lossy networks. Files on disk and VMF1 files are
protected by CRCs and normally do not lose packets. Real packet-loss concealment (keyframe-free
recovery, or redundancy) is future work.

## Optional noise reduction (`--denoise`)

Off by default. With `--denoise N` (1 to 10) the encoder lowers each band towards zero where it
sits close to the measured noise floor (minimum statistics over about 5 s, Wiener-style gain,
tonal bands and bands under 300 Hz left alone) before quantising. Less noise to code means a
smaller file; it also changes the sound, so it is meant for noisy recordings. Measured on 15 s
clips at `-q 6`. Size is against the same encode without noise reduction; SNR is against the clean
source and was 26.2 dB for the clean vocal clip without noise reduction:

| clip | input | `--denoise 3` | `--denoise 6` | `--denoise 10` |
|---|---|---:|---:|---:|
| vocal music | clean | −5.3 % (SNR 23.5 dB) | −8.4 % (22.2 dB) | −12.3 % (21.1 dB) |
| vocal music | pink noise at −45 dBFS | −11.2 % | −17.6 % | −24.2 % |
| vocal music | pink noise at −35 dBFS | −19.6 % | −31.6 % | −42.5 % |
| strings | clean | −4.9 % | −8.9 % | −13.1 % |
| strings | pink noise at −45 dBFS | −22.6 % | −34.1 % | −40.4 % |
| strings | pink noise at −35 dBFS | −26.0 % | −40.7 % | −48.8 % |
| held-out waltz | clean | −2.9 % | −4.2 % | −5.3 % |
| held-out waltz | pink noise at −45 dBFS | −29.3 % | −45.7 % | −57.0 % |
| held-out waltz | pink noise at −35 dBFS | −30.1 % | −47.1 % | −58.9 % |

On the noisy inputs the SNR against the clean source stayed about the same as without noise
reduction, so the bits saved were mostly spent on noise. No listening test has been done yet.

## VMF1

Measured with a 6 s 640×360 test clip at 30 fps (and 320×180 for AV2), ANCLE audio:

| video | encoder | result |
|---|---|---|
| AV1 software | libsvtav1 | 664 kbit/s video, PSNR 44.97 dB after `vmf1 export`, `verify` OK |
| HEVC software | libx265 | PSNR 42.59 dB after export, export decodes cleanly in FFmpeg |
| AV2 software | AVM `avmenc` preset 8 | 38 kbit/s at 320×180, 180 frames decoded by `avmdec`, PSNR 29.5 dB |
| AV1 / HEVC / AV2 hardware | NVENC, QSV, VAAPI, AMF | not tested: no GPU in the build machine; `vmf1 backends` reports why each is unavailable |

A VMF1 file with one cluster damaged: `verify` reports the bad checksum, the audio keeps its
length and is muted for the missing part (before a fix found by this test, the frames after the
gap decoded as loud noise). A truncated VMF1 file: `info`, `verify` and `demux` read what is there.

## Rerunning

```bash
./scripts/prepare_bench_data.sh                  # rebuilds the audio from librosa-data and ESC-50
cd python
python3 bench/benchmark.py --input ../bench_audio --out results/bench --peaq /path/to/peaq
python3 bench/benchmark.py --input ../bench_audio/heldout --out results/heldout --peaq /path/to/peaq
python3 -m bench.summarize results/bench/results.json results/heldout/results.json
python3 -m ancle_lm.evaluate --model ../ancle/models/ancle-lm-v1-big.anlm -q 6 ../bench_audio/*.wav
python3 -m bench.robustness --data ../bench_audio --out results/robustness --long-minutes 60
```

`dense_electronic.wav` from the run above is not rebuilt by the script: its source was not
recorded. Timing numbers depend on the machine; the Opus and AAC timings include FFmpeg start-up
and so understate those codecs' speed on short files.
