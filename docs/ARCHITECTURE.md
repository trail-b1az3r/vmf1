# VMF1 and ANCLE — architecture

This document is Stage 1 of the project: what was researched, what was decided and why, and how
every stage of the codec works. `VMF1_FORMAT.md` and `ANCLE_BITSTREAM.md` are the exact format
specifications; `BENCHMARKS.md` has the measured results.

## 1. What the project is

* **VMF1** — a video file format. A VMF1 file holds one video track (AV1, AV2 or HEVC, from a
  software or hardware encoder) and one or more ANCLE audio tracks, with timestamps, checksums
  and a keyframe index for seeking.
* **ANCLE** (Advanced Neural Compression Lossy Encoder) — a new lossy audio codec. It is a
  perceptual transform codec whose entropy coder is driven by a small, purpose-trained token
  model (ANCLE-LM), with an HD-AAC/SLS-style layered structure: a base layer plus optional
  enhancement layers that can be stripped without re-encoding.
* **Amplitude plugin** — ANCLE as a custom codec for the Amplitude Audio SDK.

Code layout:

| path | what |
|---|---|
| `ancle/src/mdct.*` | MDCT/IMDCT (FFT based) |
| `ancle/src/encoder.*` | analysis, transient detection, psychoacoustic model, quantisation, stereo, rate control |
| `ancle/src/syntax.h` | the frame syntax, shared by encoder and decoder (one template, two directions) |
| `ancle/src/rangecoder.h` | range coder and adaptive models |
| `ancle/src/tokenmodel.cpp` | ANCLE-LM integer inference |
| `ancle/src/decoder.*` | decoding, reconstruction, concealment, seeking |
| `ancle/src/common.cpp`, `anclfile.*` | stream header, packets, `.ancl` files, CRCs, SHA-256 |
| `ancle/include/ancle/ancle.h`, `src/api.cpp` | public C API |
| `ancle/tools/ancle_cli.cpp` | `ancle` command-line tool |
| `python/ancle` | Python bindings (ctypes) |
| `python/ancle_lm` | ANCLE-LM model, data pipeline, training, evaluation |
| `python/vmf1` | VMF1 container, video back ends, `vmf1` tool |
| `python/bench` | benchmark against Opus, AAC and FLAC |
| `amplitude/` | Amplitude SDK codec plugin and its test |

## 2. Research summary

**Lossy audio compression.** Every efficient general-purpose codec (MP3, AAC, Vorbis, Opus/CELT)
is a transform codec: an MDCT turns overlapping windows of samples into frequency coefficients
with perfect reconstruction (time-domain aliasing cancellation), a psychoacoustic model estimates
how much noise each frequency band can hide under the signal (simultaneous masking: energy
spreads to neighbouring critical bands, more towards higher frequencies; tonal maskers hide less
noise than noise-like ones; nothing below the absolute threshold of hearing matters), and a
quantiser spends bits only where the noise would be audible. Pre-echo — quantisation noise smeared
in front of a sharp attack — is handled by switching to short windows around transients. Stereo
redundancy is removed with mid/side coding. Entropy coding (Huffman in AAC, range coding with
Laplace models in CELT) removes the remaining statistical redundancy of the quantised values.
"Dynamic range compression" is a different, unrelated operation (changing loudness); ANCLE never
applies it to the audio.

**HD-AAC / MPEG-4 SLS.** SLS adds a scalable enhancement layer on top of an AAC core: the residual
between the signal (in an integer MDCT domain) and the AAC reconstruction is coded bit-plane by
bit-plane, so a stream can be truncated anywhere between the lossy core and lossless. ANCLE takes
the *structure* — a perceptual base layer and refinement layers that are separate, removable parts
of each packet — but stays lossy: it uses a floating-point MDCT and its refinement layers refine
only the coded bands.

**Neural audio codecs.** SoundStream, EnCodec, DAC and similar codecs encode audio into discrete
tokens with residual vector quantisation (RVQ) of a learned latent, and some (EnCodec) add a small
transformer over the tokens to shrink them further with arithmetic coding. They are excellent at
very low bitrates (1.5–12 kbit/s) but need a large neural decoder (tens of millions of parameters,
usually a GPU for real time), their quality saturates below transparency, and their floating-point
decoders are not bit-reproducible across devices.

**Language models as compressors.** A model that predicts the next token with probability p lets
an arithmetic or range coder spend −log2(p) bits on it, so a better predictor is a better
compressor ("Language Modeling Is Compression", Delétang et al. 2023). The catch for a codec is
determinism: the decoder must compute *exactly* the same probabilities as the encoder, on any
machine, or the range decoder falls out of step and the rest of the stream is garbage.

## 3. The choices, and why

### 3.1 The model-readable representation (Stage A)

ANCLE's "audio tokens" are the quantised MDCT coefficients themselves, after perceptual
quantisation: an integer per coefficient, with the band's scale factor attached. That
representation

* keeps everything needed to reconstruct the waveform at any quality (music, timing, stereo
  image — nothing like a transcription),
* makes the psychoacoustic model, not a learned latent, decide what is discarded, which is what
  makes high, near-transparent quality reachable on a CPU, and
* is small: tokens are 0..14 plus an escape, with a few-dozen-entry context.

RVQ tokens from a learned encoder were considered and rejected for the core because they need a
large neural decoder (no real-time CPU decoding, no hardware-independent bit-exact output) and do
not reach the quality target at 96–160 kbit/s. RVQ is still the natural fit for an optional
ultra-low-bitrate mode later.

### 3.2 The small language model (Stage B)

**hyperNix.4.0.2-nano was inspected first.** It is a 3.48 M-parameter text model
(HyperNix0xV3 architecture: 4 layers, d_model 192, 4 heads with 2 KV heads, sliding-window
attention of 512, 8192-token BPE text vocabulary, fp32 weights; licence "other / mitnc-1.0", see
its card). It is not used inside the codec, for four reasons:

1. Its vocabulary and training are text. Audio tokens would need new embeddings and output
   heads, and what it knows about English does not transfer to MDCT statistics, so "adapting"
   it amounts to training a new 3.5 M-parameter model.
2. Cost: a coded stereo signal at 128 kbit/s has about 40,000–60,000 tokens per second. At
   roughly 3.5 M multiply-adds per token that is about 0.2 T multiply-adds per second of audio
   just to decode, far beyond real time on a CPU and a poor fit for a game audio engine.
3. Determinism: the decoder must reproduce the encoder's probabilities bit for bit. fp32
   transformer inference on CUDA, on a CPU and on another GPU gives slightly different results;
   one flipped rounding desynchronises the range decoder.
4. Its weights could not be downloaded in this build environment (Hugging Face is not reachable
   from it), so it could not be run as a comparison here either.

**What ANCLE-LM is instead.** A purpose-built autoregressive token model: for every coefficient it
predicts the distribution of the next token (16 classes) from 12 causal features — the
step-normalised log-magnitudes of already-decoded neighbours in the current frame and in the two
previous frames (or short windows), the frequency position, the scale factor, the window type and
the mid/side role. It is a 2-hidden-layer integer network (the built-in `ancle-lm-v1-big` has 64 and 48 units,
4,736 parameters). Training is quantisation-aware so that the exported int16/int32 model, run with
integer-only arithmetic and a lookup-table softmax, gives the same probabilities in the trainer
(NumPy) and in libancle on every platform; export fails if they differ anywhere.
`python/ancle_lm/train.py` is the training script (streaming local and Hugging Face datasets,
checkpoints and resume, logs, validation, export); see `TRAINING.md`.

**Entropy coding.** A 32-bit range coder. Three modes, all decoding to identical audio:

* **ACM** — an adaptive context model (294 hand-designed contexts, adaptive frequency tables). This
  is the "conventional entropy coding without the SLM" baseline the spec asks for, and it is a
  strong one: it adapts to each file.
* **LM** — ANCLE-LM's probabilities only.
* **MIX** — the average of both. The neural model brings what it learnt across many recordings,
  the adaptive model what it learns about this one.

The SLM is kept only because it measurably helps: on the benchmark files MIX makes files about
4 % smaller than ACM at the same quality (`BENCHMARKS.md`), at the cost of slower decoding (still
many times real time). Streams made in ACM mode need no model at all.

### 3.3 The layered perceptual core (Stage C)

* **Transform.** MDCT with 2048-sample sine windows (1024 new samples per frame) and AAC-style
  window switching to 8 × 128-sample short windows around transients (START / SHORT / STOP
  transition windows, one frame of look-ahead). The transform was checked against the direct
  formula and reconstructs perfectly.
* **Transient detection.** High-pass energy in 128-sample blocks; a block more than 12 times the
  average of the previous eight (and above a floor) triggers short windows.
* **Psychoacoustic model.** Per band: energy and spectral flatness (tonality); masking threshold
  from Bark-domain spreading (−27 dB/Bark downwards, −12 dB/Bark upwards) with a
  tonality-dependent offset; the Terhardt absolute threshold of hearing; pre-echo control (the
  threshold may not jump more than 6 dB from one frame to the next); a frequency tilt of +1 dB per
  Bark. The offsets and the tilt were tuned against PEAQ on held-out music (section 5).
* **Bit allocation and quantisation.** AAC-style power-law quantiser (`|x|^0.75`, rounding offset
  0.4054) with one scale factor per band (1.5 dB steps). For each band the encoder searches the
  coarsest step whose actual noise stays under the allowed noise, so bits go where noise would be
  heard. Bands entirely under the threshold become ZERO or, above 3.5 kHz, NOISE bands (only
  their energy is sent and the decoder substitutes noise).
* **Stereo.** Per-band mid/side, chosen by perceptual entropy against conservative thresholds.
* **Rate control.** VBR by quality (0–10), ABR (a smooth feedback loop with a bit reservoir) and
  CBR (per-frame search plus padding to an exact packet size).
* **Layers.** Each enhancement layer splits every coded coefficient's quantisation interval into
  thirds (a ternary successive refinement), cutting the quantisation error in coded bands by about
  three each time. Layers are separate range-coded sections of a packet: `ancle strip` removes
  them losslessly from a file, and decoders can ignore them.
* **No double compression.** The token model does not change the audio at all: it only codes the
  integers that the quantiser produced, losslessly. Quality is set in one place (the quantiser),
  and the neural part only removes redundancy.

### 3.4 Reconstruction (Stage D)

The decoder parses and checks the packet, range-decodes the base layer and any enhancement layers
it wants, dequantises (or refines), fills noise bands, undoes mid/side, runs the IMDCT with the
right window shapes and overlap-adds. It drops `pre_skip` samples at the start and `end_trim` at
the end, so output length and alignment match the input exactly.

Robustness: every packet has a CRC-8, every `.ancl` page and every VMF1 cluster a CRC-32, the
header a CRC-32, and every decoded value is range checked. A bad packet is concealed (fade out,
then silence) and decoding resumes at the next keyframe (default about every second). The same
noise seed is used after a seek as during linear decoding, so seeking gives sample-identical
output.

### 3.5 VMF1

VMF1 is deliberately simple: tracks with codec configuration records, CRC-protected clusters of
interleaved packets with compact varint headers, a keyframe index and a trailer. Video packets are
stored exactly as encoders produce them. Software and hardware encoders of the same codec produce
the same track type. AV2 support uses the AVM reference encoder/decoder (and SVT-AV2 when
installed); hardware AV2 is wired up but no hardware or FFmpeg encoder exists to drive yet, and
`vmf1 backends` says so instead of pretending. See `VMF1_FORMAT.md`.

### 3.6 Amplitude SDK integration

`AncleCodec` implements `Codec`, `Codec::Decoder` and `Codec::Encoder` from the SDK's
`Core/Codec.h` (checked against the SDK source of 10 Nov 2026):

* `CanHandleFile()` checks the `ANCL` magic and restores the file position.
* `Decoder::Open()` reads the file into memory (on the caller's thread) and sets the
  `SoundFormat` (float32, frame count from the header). `Load()` decodes everything.
  `Stream()` / `Seek()` only decode from memory, under a mutex: no file I/O on the streaming
  thread. `Stream()` with a different `seekOffset` seeks through the keyframe index.
* `Encoder::SetFormat()` + `Open()` start a worker thread; `Write()` only copies the samples into
  a queue under a short lock (thread-safe, no encoding on the caller's thread); `Close()` drains
  the queue, flushes, writes the index and patches the header.
* Codec objects are created with `ampoolshared(eMemoryPoolKind_Codec, ...)`. libancle's internal
  buffers use the standard allocator (it is a standalone library); routing them through the SDK's
  codec pool is possible later with a custom allocator.
* `AncleCodec::RegisterCodec()` registers it before `Engine::Initialize()`; the same code is
  exposed as an Amplitude plugin descriptor for `Engine::LoadPlugin()`.

## 4. Sample formats, rates and channels

Input: 8/16/24/32-bit PCM and 32/64-bit float WAV, anything else through ffmpeg. Sample rates
8–384 kHz (the band layout is defined in bins; the psychoacoustic model uses the actual rate).
1–8 channels (1–16 from ANCLE 1.1, for 7.1.4, 9.1.6 and ambisonics): channel pairs are coded
jointly, centre and LFE singly (LFE limited to 160 Hz), following the WAVE_FORMAT_EXTENSIBLE
channel mask. Ambisonic input (`--ambisonic`, ACN/SN3D, 4, 9 or 16 channels) codes every channel
singly. Streams with more than 8 channels or ambisonics use bitstream version 2, which ANCLE 1.0
refuses; see `ANCLE_BITSTREAM.md` and `ANCLE_VERSIONS.md`. Output: float internally, 16/24-bit PCM or
32-bit float WAV from the CLI.

## 5. Status and honest limits

* Software encoder, decoder, `.ancl` files, C API, Python bindings, VMF1 tool, Amplitude plugin and
  the training pipeline are implemented and tested (see `BENCHMARKS.md`).
* Quality: tuned and measured with PEAQ only. PEAQ is an objective model, not a listening test;
  no listening or ABX test has been done yet. By PEAQ on the benchmark files ANCLE is about level
  with Opus at equal bitrate and clearly ahead of FFmpeg's built-in AAC encoder (`BENCHMARKS.md`).
  Nothing here should be called transparent.
* The built-in model is `ancle-lm-v1-big` (64 and 48 hidden units). It was trained on a small
  corpus (ESC-50 sound effects and about ten librosa recordings; the Hugging Face datasets in the
  config could not be reached from the build machine). Training on more varied music, with the
  same script, is the obvious next step.
* Packet loss: entropy-coder state runs from keyframe to keyframe, so a lost packet mutes audio
  until the next keyframe (about 1.1 s by default, `--keyint 8` for lossy networks). Within a file,
  a page whose CRC fails is muted as a whole.
* The `ancle` CLI streams WAV in and out, but `.ancl` files are read into memory (about 58 MB for
  an hour at 128 kbit/s); the Amplitude decoder does the same.
* Hardware: SIMD token-model kernels, multi-threaded decoding and a Vulkan back end for the
  inverse MDCT are in `docs/HARDWARE.md`. The token model itself stays on the CPU.
