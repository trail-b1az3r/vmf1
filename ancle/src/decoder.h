#pragma once
#include <memory>
#include <string>
#include <vector>

#include "codec.h"
#include "dsp.h"
#include "syntax.h"

namespace ancle {

enum class PacketStatus { Ok, Concealed, Skipped };

class Decoder {
public:
    // Throws std::runtime_error if the stream needs a model that cannot be found.
    Decoder(const StreamHeader& h, const std::string& modelPath = "");
    const StreamHeader& header() const { return hdr_; }
    // Decode one packet. Appends decoded interleaved samples (pre-skip and end trim already
    // applied) to `out`. `maxLayers` limits how many layers are used (0 = all present).
    PacketStatus decode(const uint8_t* data, size_t size, std::vector<float>& out, int maxLayers = 0);
    // Report a lost packet (outputs one frame of concealment).
    void lost(std::vector<float>& out);
    // Decode the packet of stream frame `frameIndex` (as stored in .ancl pages or a container).
    // Frames that never arrived are concealed first, so a missing page or cluster cannot leave
    // the entropy decoder out of step; a stale or repeated frame is ignored. pageOk = false
    // conceals the frame.
    PacketStatus decodeFrame(int64_t frameIndex, const uint8_t* data, size_t size, std::vector<float>& out,
                             int maxLayers = 0, bool pageOk = true);
    // Prepare for decoding from a keyframe after a seek. `discardSamples` extra samples of valid
    // output are dropped (to land exactly on the seek target).
    void resetForSeek(int64_t keyframeIndex, int64_t discardSamples);
    int64_t framesDecoded() const { return frame_; }

    // Segment mode, used by the parallel and GPU decoders (paralleldecode.h): decode from the
    // keyframe `keyframeIndex` with an empty overlap buffer and append every frame whole
    // (kFrame samples per channel, no pre-skip or end trimming). The first frame's output is the
    // new block only; adding the previous segment's overlapTail() gives exactly the samples a
    // linear decode produces. With deferSynth, nothing is synthesised: each frame appends one
    // spectrum (kFrame floats) and one window type per channel to deferredSpec/deferredWin.
    void beginSegment(int64_t keyframeIndex, bool deferSynth);
    const std::vector<std::vector<float>>& overlapTail() const { return ola_; }
    std::vector<float> deferredSpec;
    std::vector<uint8_t> deferredWin;
    int layersUsed() const { return lastLayers_; }
    const std::string& modelInfo() const { return modelInfo_; }

private:
    void reconstruct(ElementFrame& ef, int elem, int layers);
    void synth(int ch, int win, const float* spec, float* outFrame);
    void emit(std::vector<float>& out, bool last, int endTrim);

    StreamHeader hdr_;
    ElementMap map_;
    std::shared_ptr<const TokenModel> lm_;
    CodingContext cc_;
    std::vector<ElementState> est_;
    std::vector<std::vector<float>> ola_;
    std::vector<std::vector<float>> frameOut_;  // per channel 1024 samples of the current frame
    std::vector<std::vector<float>> spec_;
    Mdct mdctLong_{kLongN}, mdctShort_{2 * kShortLen};
    Lcg rng_;
    int64_t frame_ = 0;          // frames decoded since start / seek
    int64_t discard_ = 0;        // output samples still to drop
    bool needKey_ = false;
    int lastLayers_ = 1;
    std::string modelInfo_;
    float fade_ = 1.f;
    bool segment_ = false, defer_ = false, segFirst_ = false;
};

// Find an installed token model by hash. Searches modelPath (file or directory),
// $ANCLE_MODEL_PATH, ~/.local/share/ancle/models, /usr/local/share/ancle/models,
// /usr/share/ancle/models and finally the model built into the library.
std::shared_ptr<const TokenModel> findTokenModel(const std::array<uint8_t, 16>& hash, const std::string& modelPath,
                                                 std::string* searched);

}  // namespace ancle
