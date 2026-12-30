# ANCLE on hardware

ANCLE decoding has three parts, and they suit different hardware:

| part | share of decode time (default `mix` entropy) | runs on |
|---|---:|---|
| range decoding and the ANCLE-LM token model | about 85 % | CPU, with SIMD kernels; one keyframe stretch per thread |
| dequantisation, stereo, noise filling | small | CPU threads |
| inverse MDCT and windowing | most of the rest | CPU threads, or a GPU through Vulkan (`--gpu`) |

The token model predicts each coefficient from the ones decoded just before it, so within a
keyframe stretch the work is strictly sequential; that is why it stays on the CPU. Entropy state
and noise filling restart at every keyframe, so the stretches (about 1.1 s each by default)
decode in parallel.

## CPU kernels

`ancle/src/cpukernels.cpp` has kernels for the token model's three integer layers:

| kernel | instructions | CPUs |
|---|---|---|
| `avx512` | AVX-512 VNNI (`vpdpwssd`, 16 lanes) | Intel Ice Lake, Tiger Lake, Sapphire Rapids and later Xeons; AMD Zen 4 and later |
| `avxvnni` | AVX-VNNI (`vpdpwssd`, 8 lanes) | Intel Alder Lake, Raptor Lake, Meteor Lake and later |
| `avx2` | AVX2 (`vpmaddwd`) | Intel Haswell (2013) and later, including Kaby Lake (i7-7700); AMD Zen and later |
| `generic` | the plain C++ loops | anything else (ARM, older x86) |

The fastest one the CPU supports is picked at run time; `ANCLE_CPU=generic|avx2|avxvnni|avx512`
forces one. They do the same integer arithmetic as the reference, so every kernel gives the same
probabilities and the decoded audio is bit for bit the same; `ancle_tests` checks each kernel the
machine supports against the reference on 20,000 inputs. The encoder uses the same kernels.

## Threads

`ancle decode` (and `ancle_decode_file_to_wav`, `ancle_decode_file_to_wav_ex` and the Python `decode_to_wav`)
decode a whole file on all CPU threads by default; `--threads 1` gives the one-thread decoder.
The output is bit for bit the same as one thread. A file with damaged pages or missing frames
falls back to the one-thread decoder, which conceals them as before. Seeking (`--start`,
`--duration`) and packet-by-packet decoding (FFmpeg, the C decoder API, players) use one thread,
with the SIMD kernels.

## GPU (Vulkan)

`--gpu [DEVICE]` runs the inverse MDCT and windowing of every block as a Vulkan compute shader
(`ancle/src/gpu/synth.comp`): one workgroup per block, the DCT-IV computed directly with a
quarter-wave cosine table, 12 KB of shared memory. Vulkan was chosen over CUDA because one shader
runs on NVIDIA (Pascal and later on current drivers), AMD and Intel GPUs (Gen9 HD Graphics and
later, Arc), and because CUDA 13 can no longer build for Pascal (`nvcc --list-gpu-arch` starts at
`compute_75`). libvulkan is loaded at run time, so libancle needs only the Vulkan headers to build
and runs unchanged on machines without a GPU. `ancle backends` lists the GPUs found.

The GPU's float rounding differs from the CPU's: on the test streams the samples differ by at
most 1.5e-6 (a sixteenth of a 16-bit step). The token model and entropy decoding are untouched.

## Measured

On Rayla's PC (Intel Core i7-7700, 4 cores / 8 threads, AVX2; NVIDIA GTX 1080 with driver
580.196, Vulkan 1.4), 30 Dec 2026, decoding a 161 s, 96 kHz stereo song encoded at `-q 6`
(157.8 kbit/s, default `mix` entropy, 656 short frames), best of three runs:

| decoder | time | speed |
|---|---:|---:|
| one thread, generic loops (the decoder before this change) | 11.72 s | 13.8× real time |
| one thread, AVX2 | 5.53 s | 29.2× |
| 4 threads, AVX2 | 2.52 s | 64.1× |
| 8 threads, AVX2 (the new default) | 1.77 s | 91.4× |
| 8 threads, AVX2, inverse MDCT on the GTX 1080 | 2.31 s | 69.9× |
| one thread, AVX2, inverse MDCT on the GTX 1080 | 5.90 s | 27.4× |

All CPU outputs were identical; the GPU output was within 8.9e-7 of them. On the build machine
(4 vCPU Xeon with AVX-512 VNNI) a 30 s stereo song went from 1.07 s to 0.50 s on one thread with
the `avx512` kernel and to 0.18 s on four threads.

**The GPU makes decoding slower on this PC**, because the part it takes over is small and the
spectra and samples have to cross PCIe both ways (about 370 MB for this song). It is there for
machines where the CPU is the bottleneck and the GPU shares memory with it (integrated GPUs,
handhelds), and as the base for moving more of the decoder onto the GPU later. It is off unless
`--gpu` is given; it has not been measured on an Intel or AMD GPU.

## Not done

* CUDA kernels: not needed for the part the GPU can take; Vulkan covers NVIDIA, including Pascal.
* Token model on the GPU: it is sequential within each keyframe stretch, and a GPU is much slower
  than a CPU core at that.
* ARM NEON kernels: the generic loops are vectorised by the compiler there, untested.
