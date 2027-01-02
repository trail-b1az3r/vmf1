// ANCLE internal definitions shared by the encoder and the decoder.
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "cpukernels.h"
#include "rangecoder.h"

namespace ancle {

constexpr int kFrame = 1024;        // new samples per frame (long block hop)
constexpr int kLongN = 2048;        // long window length
constexpr int kShortLen = 128;      // coefficients per short window
constexpr int kNumShort = 8;        // short windows per frame
constexpr int kMaxBands = 64;
constexpr int kAlphabet = 16;       // magnitude symbols 0..14, 15 = escape
constexpr int kEsc = 15;
constexpr int kQMax = 8191;
constexpr int kLMin = -128;         // log-magnitude of "nothing coded here"
constexpr int kMaxLayers = 3;       // base + 2 enhancement layers
constexpr int kNumFeatures = 12;
constexpr int kSfOffset = 160;      // step = 2^((sf - 160) / 4)
constexpr int kSfDeltaMax = 30;     // scale factor deltas are coded in [-30, 30]
constexpr int kMaxChannels = 16;   // v1.1: up to 16 (7.1.4, 9.1.6, 3rd-order ambisonics); > 8 needs bitstream v2
constexpr uint8_t kProfileAmbisonic = 0x01;  // header profile bit: channels are ambisonic (ACN, SN3D), v2 only
constexpr uint8_t kProfileStudio = 0x02;     // header profile bit: ANCLS (studio) encode; informational,
                                             // the stream is ordinary ANCLE syntax that 1.0 decoders play
constexpr double kInbandNoiseStartHz = 2500.0;  // in-band noise filling applies above this

enum WinSeq : uint8_t { WIN_LONG = 0, WIN_START = 1, WIN_SHORT = 2, WIN_STOP = 3 };
enum BandType : uint8_t { BT_ZERO = 0, BT_NOISE = 1, BT_CODED = 2 };
enum EntropyMode : uint8_t { EM_ACM = 0, EM_LM = 1, EM_MIX = 2 };

struct BandLayout {
    std::vector<int> edges;  // nbands + 1 entries
    int nbands = 0;
    static BandLayout make(int nbins);
};
const BandLayout& longBands();
const BandLayout& shortBands();

// Per-channel data of one frame (the symbols that are transmitted).
struct ChannelFrame {
    uint8_t win = WIN_LONG;
    int global_gain = 0;
    int max_band = 0;
    int nf_inband = 0;  // 0..7; in-band noise filling of zeroed coefficients
    uint8_t band_type[kNumShort][kMaxBands] = {};
    int16_t sf[kNumShort][kMaxBands] = {};  // scale factor (coded) or noise level (noise)
    int16_t q[kFrame] = {};                 // for short frames: window j at [j*128, j*128+128)
    int8_t ref[kMaxLayers - 1][kFrame] = {};  // refinement symbols -1/0/+1 per enhancement layer
};

struct ElementFrame {
    bool pair = false;
    uint8_t win = WIN_LONG;
    int ms_mode = 0;  // 0 = L/R, 1 = M/S for all bands, 2 = per-band flags
    uint8_t ms_flag[kMaxBands] = {};
    ChannelFrame ch[2];
};

// The neural token model (ANCLE-LM): a small integer-only MLP that predicts the
// probability distribution of each quantized-coefficient token from causal context.
class TokenModel {
public:
    bool load(const std::string& path);
    bool loadFromMemory(const uint8_t* data, size_t size);
    // freq[kAlphabet] with sum exactly 32768, every entry >= 1. Uses the fastest CPU kernel.
    void predict(const uint8_t* feat, uint16_t* freq) const;
    // The same with the plain reference loops, or with a chosen kernel (for tests).
    void predictReference(const uint8_t* feat, uint16_t* freq) const;
    void predictWith(const CpuKernels& k, const uint8_t* feat, uint16_t* freq) const;
    const std::string& name() const { return name_; }
    const std::array<uint8_t, 16>& hash() const { return hash_; }
    int hidden() const { return h1_; }

private:
    int nin_ = 0, h1_ = 0, h2_ = 0, nout_ = 0;
    std::vector<int16_t> w1_, w2_, w3_;
    std::vector<int32_t> b1_, b2_, b3_;
    PackedLayer p1_, p2_, p3_;
    std::string name_;
    std::array<uint8_t, 16> hash_{};
};

std::shared_ptr<const TokenModel> defaultTokenModel();  // embedded weights (may be null)

// Context-modelling state of one channel, carried from frame to frame and reset at keyframes.
struct ChannelState {
    int16_t mem1[kFrame];  // log-magnitudes of the previous frame (long resolution)
    int16_t mem2[kFrame];  // two frames back
    uint8_t prev_bt[kMaxBands];
    std::vector<AdaptiveModel> coef;      // ACM contexts
    std::vector<AdaptiveModel> esc;       // escape prefix bits
    std::vector<AdaptiveModel> bt;        // band types
    std::vector<AdaptiveModel> sfd;       // scale factor deltas
    std::vector<AdaptiveModel> nfd;       // noise level deltas
    std::vector<AdaptiveModel> ref;       // refinement symbols
    ChannelState();
    void reset();
};

struct ElementState {
    ChannelState ch[2];
    AdaptiveModel msflag[2];
    ElementState() : msflag{AdaptiveModel(2, 24), AdaptiveModel(2, 24)} {}
    void reset() { ch[0].reset(); ch[1].reset(); msflag[0].reset(); msflag[1].reset(); }
};

int numAcmContexts();

// Channel layout: list of elements; each element is a single channel or a pair.
struct ElementMap {
    std::vector<std::vector<int>> elems;  // channel indices
    std::vector<bool> lfe;
    // Ambisonic streams code every channel on its own (no pairs, no mid/side).
    static ElementMap make(int channels, uint32_t mask, bool ambisonic = false);
};

// Stream header (codec configuration).
struct StreamHeader {
    // 1 = every stream v1.0 can play; 2 = uses a v1.1 feature that v1.0 decoders would misread
    // (more than 8 channels, or ambisonic channels). The encoder picks the lowest that fits.
    uint8_t version = 1;
    uint32_t sample_rate = 48000;
    uint8_t channels = 2;
    uint32_t channel_mask = 0;
    uint16_t frame_size = kFrame;
    uint16_t pre_skip = kFrame;
    uint64_t total_samples = 0;  // per channel, 0 = unknown
    uint8_t entropy_mode = EM_ACM;
    std::string model_id;
    std::array<uint8_t, 16> model_hash{};
    uint8_t profile = 0;
    uint8_t bitrate_mode = 0;    // 0 VBR, 1 ABR, 2 CBR
    uint32_t nominal_bitrate = 0;
    uint8_t num_layers = 1;
    uint16_t keyframe_interval = 48;
    std::vector<uint8_t> serialize() const;
    static bool parse(const uint8_t* p, size_t n, StreamHeader& h, size_t* used, std::string* err);
};

uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc = 0);
uint8_t crc8(const uint8_t* p, size_t n);
void sha256(const uint8_t* data, size_t n, uint8_t out[32]);

// Packet (one frame) payload framing.
struct PacketInfo {
    bool keyframe = false;
    bool last = false;
    int end_trim = 0;
    int layers = 1;
    const uint8_t* layer_data[kMaxLayers] = {};
    size_t layer_size[kMaxLayers] = {};
};
bool parsePacket(const uint8_t* p, size_t n, PacketInfo& info);
std::vector<uint8_t> buildPacket(bool keyframe, bool last, int end_trim,
                                 const std::vector<std::vector<uint8_t>>& layers);

}  // namespace ancle
