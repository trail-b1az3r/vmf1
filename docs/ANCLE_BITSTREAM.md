# ANCLE bitstream, versions 1 and 2

This document defines the ANCLE stream header, packets, the frame syntax inside packets and the
standalone `.ancl` file. The normative reference is the C++ code: `ancle/src/syntax.h` holds the
frame syntax (the encoder and decoder run the same template code), `ancle/src/common.cpp` the
header and packet framing, and `ancle/src/anclfile.cpp` the `.ancl` file.

All multi-byte integers are little-endian unless they are inside the range-coded data.

## Stream header

| field | type | notes |
|---|---|---|
| magic | 4 bytes | `ANCL` |
| version | u8 | 1, or 2 for a stream that uses a v1.1 feature (see below) |
| header_size | u16 | whole header including CRC |
| sample_rate | u32 | 8000..384000 |
| channels | u8 | 1..8 in version 1; 1..16 in version 2 |
| channel_mask | u32 | WAVE_FORMAT_EXTENSIBLE speaker mask, 0 = default for the count |
| frame_size | u16 | 1024 |
| pre_skip | u16 | encoder delay: 1024 samples to drop at the start |
| total_samples | u64 | samples per channel in the source, 0 = unknown (streaming) |
| entropy_mode | u8 | 0 ACM (adaptive context model), 1 LM (ANCLE-LM only), 2 MIX |
| model_id | u8 length + chars | name of the token model, e.g. `ancle-lm-v1` |
| model_hash | 16 bytes | first 16 bytes of SHA-256 of the `.anlm` model file |
| profile | u8 | bit 0 (version 2 only): ambisonic channels, ACN order, SN3D; bit 1: ANCLS (studio) encode, informational (any version); other bits 0 |
| bitrate_mode | u8 | 0 VBR, 1 ABR, 2 CBR (informational) |
| nominal_bitrate | u32 | bit/s, 0 for VBR (informational) |
| num_layers | u8 | 1..3, the most layers any packet carries |
| keyframe_interval | u16 | frames between keyframes |
| crc32 | u32 | CRC-32 of every header byte before it |

### Version 2 (ANCLE 1.1)

ANCLE 1.1 writes version 1 for every stream that ANCLE 1.0 can play, and version 2 only when the
stream uses one of these, because a 1.0 decoder would misread it:

* **More than 8 channels** (up to 16: 7.1.4, 9.1.6, 3rd-order ambisonics). Elements follow the
  channel mask exactly as in version 1 (speaker pairs in mask order become channel pairs), so a
  7.1.4 mask (FL FR FC LFE BL BR SL SR TFL TFR TBL TBR) gives FL/FR, FC, LFE, BL/BR, SL/SR,
  TFL/TFR and TBL/TBR.
* **Ambisonic channels** (profile bit 0): 4, 9 or 16 channels in ACN order with SN3D
  normalisation (AmbiX). channel_mask is 0 and every channel is a single-channel element (no
  pairs, no mid/side), because the components are not left/right speaker feeds.

Nothing else differs: packets and frame syntax are the same as in version 1. ANCLE 1.0 stops on a
version 2 stream with "unsupported ANCLE bitstream version" instead of playing it wrongly.

What ANCLE 1.1 changes inside version 1 streams is encoder-side only (see `ANCLE_VERSIONS.md`):
for example, it sends noise bands (the existing band type 1) above the coded bandwidth, which every
1.0 decoder already plays. ANCLS (profile bit 1) is encoder-side only too: ordinary coded bands up
to Nyquist with an error bound from 20.6 kHz up; decoders ignore the bit.

A decoder for entropy modes 1 and 2 must have the token model whose SHA-256 prefix equals
`model_hash`. It looks in the path the application gives, `$ANCLE_MODEL_PATH`,
`~/.local/share/ancle/models`, `/usr/local/share/ancle/models`, `/usr/share/ancle/models`, then the
model compiled into libancle. It never downloads anything. If the model is missing, decoding stops
with an error that names the model and its hash.

## Packet

One packet per frame of 1024 samples per channel.

```
u8 flags            bit 0 keyframe, bit 1 last packet, bits 2-3 = layers - 1, bits 4-7 = 0
[u16 end_trim]      only in the last packet: samples to drop from the end of its output
varint size × (layers - 1)   sizes of layers 0 .. layers-2; the last layer takes the rest
layer 0 bytes  (base layer, range coded)
layer 1 bytes  (enhancement layer 1, range coded, optional)
layer 2 bytes  (enhancement layer 2, range coded, optional)
u8 crc8             CRC-8 (polynomial 0x07) of every packet byte before it
```

Enhancement layers can be removed from a packet without re-encoding (`ancle strip`), which lowers
the bitrate. A decoder can also ignore them. It must make that choice for a whole keyframe
interval, because the enhancement layers have their own adaptive models.

**Keyframes.** All adaptive models and the context memory are reset at a keyframe, so decoding can
start there. The MDCT overlap is not reset, so the first frame decoded after a seek produces no
valid output (one frame of pre-roll), exactly like the first frame of the stream (pre_skip).

**Timing.** Frame `t` (counting from 0) analyses input samples `[(t−1)·1024, (t+1)·1024)` and
its output, after overlap-add, completes samples `[(t−1)·1024, t·1024)`. With pre_skip = 1024
the decoder's output is aligned with the input sample for sample. To start at sample `s`, begin at
the last keyframe `k` with `k·1024 ≤ s`, drop the first frame's output and then `s − k·1024`
samples.

## Range coder

A 32-bit range coder with carry propagation (the LZMA design): `low` is 64 bits, `range` 32 bits,
renormalisation shifts out one byte when `range < 2^24`, the encoder flushes 5 bytes. A symbol with
cumulative frequency `start`, frequency `size` and total `T ≤ 2^16` updates
`r = range / T; low += start·r; range = size·r`. Raw bits are coded as symbols of total `2^n`
(at most 16 bits at a time).

Adaptive models start with every frequency at 1, add 24 to the coded symbol, and halve all
frequencies (rounding up) when the total exceeds the model's limit (2^13 for coefficients and
scale factors, 2^12 for the others).

## Frame syntax (base layer)

Elements follow the channel layout: pairs of channels (L/R, surround pairs) are coded together as a
channel pair element with optional mid/side; centre and LFE are single-channel elements.

```
element:
  bits(2)  window_sequence      0 LONG, 1 START, 2 SHORT (8 × 128), 3 STOP
  per channel: bits(8) global_gain, bits(6) max_band, bits(3) noise_fill_level
  if pair:
     bits(2) ms_mode            0 L/R, 1 M/S everywhere, 2 per-band flags
     if ms_mode == 2: per band < max(max_band): adaptive bit (context: previous flag)
  per channel: channel_data

channel_data, for each window (1 long window, or 8 short windows):
  for band b < max_band:
     band_type                  adaptive, 3 symbols ZERO / NOISE / CODED,
                                context = (previous band's type in this window, same band's type in
                                the previous frame or window)
     CODED: scale factor delta  adaptive, 61 symbols (−30..30) relative to the previous coded band
                                (first: global_gain); context = size of the previous delta
     NOISE: noise level delta   same, relative to the previous noise band (first: global_gain − 8)
  for every coefficient k of every CODED band, in increasing frequency:
     magnitude token m = min(|q|, 15)       entropy coded, see below
     if m == 15: Exp-Golomb(0) of |q| − 15 with an adaptive unary prefix (≤ 13 bits)
     if |q| > 0: one raw sign bit
```

Bands: long windows have 1024 bins, short windows 128; band widths are `max(4, 4·⌊(k+16)/32⌋)`
bins for a band starting at bin `k`, which gives 38 long bands and 20 short bands. Above the first
48 bins each band is about 12% of its centre frequency wide.

Quantisation: step `Δ = 2^((sf − 160)/4)`, `q = sign(x)·⌊(|x|/Δ)^0.75 + 0.4054⌋`, reconstruction
`sign(q)·|q|^(4/3)·Δ`. NOISE bands are filled with uniform noise of RMS `2^((level − 160)/4)`.
Zero coefficients inside coded bands above 2.5 kHz can be filled with noise of RMS
`Δ·noise_fill_level/16` (the encoder leaves this at 0 by default).

### Coefficient token contexts

For each coefficient the codec builds, from already decoded data only, the log-magnitudes
`ℓ = sf + round(16/3·log2|q|)` (or `sf − 6` for a zero, the noise level for a NOISE band, −128
for nothing) of neighbours in the current window (k−1, k−2, max(k−3, k−4)) and in the previous
two frames or windows (k, max(k±1), max(k±2) and k, max(k±1)), each taken relative to the current
scale factor and clipped to 0..63, plus the frequency position, the scale factor, the window type
and the mid/side role. Those 12 features are the ANCLE-LM input; two of them, bucketed, also pick
one of 294 ACM contexts.

* **ACM** (mode 0): an adaptive 16-symbol model per context.
* **LM** (mode 1): the ANCLE-LM integer network gives a 16-entry frequency table (total 32768).
* **MIX** (mode 2): the average of the LM table and the ACM table (scaled to 32768), floor 1;
  the ACM model is updated after every token.

### ANCLE-LM inference (bit-exact)

```
x[12]            uint8 features
h1 = clamp((b1 + W1·x + 512) >> 10, 0, 255)       int16 weights, int32 accumulators
h2 = clamp((b2 + W2·h1 + 512) >> 10, 0, 255)      (negative sums give 0 before the shift)
z  = b3 + W3·h2                                  16 int32 logits
d_i = (max(z) − z_i) >> 9
e_i = EXPT[d_i] if d_i < 512 else 0               EXPT[d] = round(65535·exp(−d/32))
f_i = 1 + ⌊e_i · 32752 / Σe⌋, and the remainder up to 32768 goes to the first largest e_i
```

Model file (`.anlm`): `"ANLM" u8 1 u8 12 u16 h1 u16 h2 u8 16 u8 name_len name` then W1 (h1×12
int16), b1 (h1 int32), W2, b2, W3, b3. The model hash is SHA-256 of the whole file.

## Enhancement layers

Layer L (1 or 2) codes, for every coefficient of every CODED band in the same order as the base
layer, one ternary symbol r ∈ {−1, 0, +1} with an adaptive model chosen by layer, min(|q|, 2) and
frequency region. Each layer splits the coefficient's current quantisation interval into thirds and
keeps one: the base interval is `[(|q| − 0.4054)^(4/3)·Δ, (|q| + 0.5946)^(4/3)·Δ)` for `q ≠ 0`
(the sign is known) and `[−Δ/2, Δ/2)` for `q = 0`. With enhancement layers the decoder
reconstructs at the centre of the final interval. Each layer cuts the quantisation error in coded
bands by a factor of about three.

## `.ancl` file

```
stream header
pages:  "AnPg" u32 first_frame u8 count u8 flags(bit 0: first packet is a keyframe)
        varint size × count  u32 crc32(first_frame .. sizes, then payloads)  payloads
index:  "AnIx" u32 count { u64 frame, u64 file_offset } × count     (one per keyframe page)
tags:   "AnMd" u32 size u32 crc32(payload) payload                    (optional)
trailer: u64 index_offset "AnEd"
```

The tags chunk carries the source's metadata and cover art. It sits after the index, so packet
data and index offsets do not move when tags are added, changed or removed, and readers that do
not know it skip it. All integers are little-endian:

```
payload = u8 version (1)  u32 count  item × count
item    = u8 kind
  kind 1 (text):    u16 key_len  key (lower-case UTF-8)  u32 value_len  value (UTF-8)
  kind 2 (picture): u8 picture_type (ID3/FLAC numbering, 3 = front cover)
                    u16 mime_len mime  u16 desc_len description  u32 data_len data
```

Keys use FFmpeg's names (`title`, `artist`, `album`, `album_artist`, `date`, `genre`, `track`,
`disc`, `comment`, `composer`, `lyrics`, ...). A chunk with a bad CRC is ignored and the audio
still decodes.

A page holds the packets from one keyframe to the next (at most 255). A page whose CRC fails is
concealed as lost packets; the decoder resumes at the next keyframe.
