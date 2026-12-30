// Whole-stream decoding on several CPU threads and, optionally, on a GPU.
//
// Entropy state and noise filling restart at every keyframe, so the stretches between keyframes
// (about 1.1 s each by default) decode independently. Each thread decodes whole stretches; the
// overlap-add across each seam is then done in order, which gives exactly the samples of the
// one-thread decoder. With a GPU back end the threads only entropy-decode and dequantise, and the
// inverse MDCT and windowing of every block run on the GPU (output then differs from the CPU in
// the last bits of the float samples, typically below 1e-6).
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "anclfile.h"
#include "codec.h"
#include "synth.h"

namespace ancle {

struct ParallelOptions {
    int threads = 0;        // 0: all hardware threads
    int maxLayers = 0;
    SynthBackend* synth = nullptr;  // nullptr: synthesis on the CPU threads
    std::string modelPath;
};

struct ParallelStats {
    bool parallel = false;  // false: fell back to the one-thread decoder (damaged or unusual stream)
    std::string reason;     // why it fell back
    int threads = 1;
    int segments = 0;
    std::string synth = "cpu";
};

// Decodes all packets (as read from an .ancl file, in order) and passes the output samples,
// interleaved, to sink in order, with pre-skip and end trimming applied as by Decoder.
bool decodeParallel(const StreamHeader& h, const std::vector<AnclPacket>& packets, const ParallelOptions& opt,
                    const std::function<void(const float*, size_t frames)>& sink, ParallelStats* stats,
                    std::string* err);

}  // namespace ancle
