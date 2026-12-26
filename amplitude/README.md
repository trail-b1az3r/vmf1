# ANCLE codec for the Amplitude Audio SDK

`AncleCodec.h` / `AncleCodec.cpp` add ANCLE (`.ancl`) as a codec for the
[Amplitude Audio SDK](https://github.com/SparkyStudios/AmplitudeAudioSDK). Written and tested
against the SDK source at commit `2a832409` (10 Nov 2026).

## What it does

| SDK call | ANCLE behaviour |
|---|---|
| `Codec::CanHandleFile(file)` | checks the `ANCL` magic and puts the file position back |
| `Decoder::Open(file)` | reads the whole `.ancl` file into memory on the calling thread, parses the header, sets the `SoundFormat` (float32, channels, sample rate, frame count) |
| `Decoder::Load(buffer)` | decodes the whole sound |
| `Decoder::Stream(buffer, bufferOffset, seekOffset, length)` | decodes from memory only (no file I/O on the streaming thread); jumps through the keyframe index when `seekOffset` is not where the last call ended; thread-safe (mutex) |
| `Decoder::Seek(offset)` | sample-accurate seek through the keyframe index |
| `Encoder::SetFormat` / `Open` | starts a worker thread that encodes and writes the file |
| `Encoder::Write(buffer, offset, length)` | copies the samples into a queue under a short lock and returns; encoding happens on the worker |
| `Encoder::Close()` | drains the queue, flushes the last frames, writes the keyframe index, patches the header |

Codec objects are created with `ampoolshared(eMemoryPoolKind_Codec, ...)`. libancle's own buffers
use the standard allocator.

Encoder settings (quality, ABR bitrate, layers, entropy mode) are set on the codec with
`SetEncoderSettings()`. MIX and LM streams need the ANCLE-LM model: the one built into libancle,
or a `.anlm` file found by the search order in `docs/ANCLE_BITSTREAM.md`.

## Using it in a game

Static linking (simplest): compile `AncleCodec.cpp` into your game with libancle and register the
codec before the engine starts:

```cpp
#include "AncleCodec.h"

SparkyStudios::Audio::Amplitude::AncleCodec::RegisterCodec();  // before Engine::Initialize()
```

As a plugin: build `AncleCodec.cpp` and libancle into a shared library (`AM_DEFINE_DYNAMIC_PLUGIN`
is the default; define `ANCLE_AMPLITUDE_STATIC_PLUGIN` for `AM_DEFINE_STATIC_PLUGIN`) and load it
with `Engine::LoadPlugin()`.

Sound assets then just point at `.ancl` files; the engine picks the codec with `FindForFile`.

## Building and running the test

The test builds only the SDK sources the codec touches (codec registry, audio buffer, memory
manager, file classes, logging, smmalloc), not the whole engine, so it needs none of the engine's
other dependencies. It installs nothing.

Needs: g++ with C++20, the SDK's header-only dependencies **xsimd** and **Eigen**, and libancle
built first (`docs/BUILDING.md`). On Arch these are the `xsimd` and `eigen` packages; on Debian or
Ubuntu `libxsimd-dev` and `libeigen3-dev`. If they live somewhere else, pass their include
directories in `EXTRA_INCLUDES`.

```bash
git clone https://github.com/SparkyStudios/AmplitudeAudioSDK ~/src/AmplitudeAudioSDK
AMPLITUDE_SDK=~/src/AmplitudeAudioSDK ./amplitude/build_test.sh
```

The script also builds the plugin library `build/amplitude/libAmplitudeAncleCodec.so`. It
generates the SDK's `Version.h` (normally made by its xmake build) under
`build/amplitude/gen`, compiles, and runs `build/amplitude/test_ancle_amplitude`. It checks codec
registration, `FindForFile`, encoding through `Encoder::Write`, `Open`, format, `Load` (identical to
libancle's own decoder), `Stream` with seeks at many positions (identical to the linear decode),
concurrent `Stream` calls, `Seek`, `Close`, and that other data is rejected.

## Not tested yet

* Loading `libAmplitudeAncleCodec.so` with `Engine::LoadPlugin()`: it builds and exports
  `AmGetPluginDescriptor`, but was not loaded into an engine here.
* Inside a running `Engine` (mixer, channels, streaming sound objects): the test drives the codec
  interface directly. The next check is to play an `.ancl` sound in an Amplitude project.
* Windows, macOS and Android builds of the plugin.
* Amplitude's asset tools (`amac` and friends) do not know `.ancl` yet.
