#pragma once
#include <deque>
#include <memory>
#include <vector>

#include "codec.h"
#include "dsp.h"
#include "syntax.h"

namespace ancle {

struct EncoderConfig {
    uint32_t sample_rate = 48000;
    int channels = 2;
    uint32_t channel_mask = 0;
    int bitrate_mode = 0;      // 0 VBR (quality), 1 ABR, 2 CBR
    float quality = 5.0f;      // VBR quality 0 (smallest) .. 10 (best)
    uint32_t bitrate = 0;      // bits/s for ABR/CBR
    int entropy_mode = EM_MIX; // EM_ACM / EM_LM / EM_MIX (falls back to ACM without a model)
    std::string model_path;    // empty: built-in model
    int layers = 1;            // 1 = base only, up to 3
    int keyframe_interval = 48;
    int complexity = 5;        // 0..10
    float lowpass_hz = 0.f;    // 0 = automatic
    // v1.1: above the low-pass, send each band's level (the decoder fills it with noise) up to
    // this frequency, so the top end does not just stop. 0 = automatic (20 kHz), < 0 = off.
    float hf_noise_hz = 0.f;
    bool allow_short = true;
    bool allow_ms = true;
    bool ambisonic = false;    // v1.1: input is ambisonic (ACN order, SN3D); writes a v2 stream
    int profile = 0;
    // Optional noise reduction before coding, 0 = off (default), 1..10 = stronger. It lowers
    // steady background noise (hiss, hum, room tone) in noise-like bands, which saves bits.
    // Tonal bands are left alone. It changes the sound, so it is never on unless asked for.
    float denoise = 0.f;
    // ANCLS (studio, v1.1): an error bound on top of the perceptual coding. In every band that
    // reaches above studio_from_hz the coded spectrum stays within studio_err of the original
    // (relative RMS error per band and block) up to studio_mid_hz, and within studio_err_high
    // above it (96 kHz and higher sample rates). Bands are never replaced by noise there, the
    // low-pass is off and the bitrate follows from the bound (VBR is the intended mode).
    bool studio = false;
    float studio_from_hz = 20600.f;
    float studio_mid_hz = 24000.f;
    float studio_err = 0.0101f;       // 1.01 %
    float studio_err_high = 0.081f;   // 8.1 %
};

struct EncodedPacket {
    std::vector<uint8_t> data;
    int64_t frame_index = 0;
    bool keyframe = false;
    size_t layer_bytes[kMaxLayers] = {};
};

struct EncoderStats {
    int64_t frames = 0, short_frames = 0;
    uint64_t bytes = 0, layer_bytes[kMaxLayers] = {};
    uint64_t coef_tokens = 0;
};

class Encoder {
public:
    explicit Encoder(const EncoderConfig& cfg);
    const StreamHeader& header() const { return hdr_; }
    void setTotalSamples(uint64_t n) { hdr_.total_samples = n; }
    // Interleaved float samples in [-1, 1].
    void push(const float* interleaved, size_t frames);
    void flush();
    bool pop(EncodedPacket& p);
    const EncoderStats& stats() const { return stats_; }
    void setTokenSink(TokenSink* s) { sink_ = s; }
    // Mean allowed-noise offset in dB currently used (rate control state).
    float currentOffset() const { return offset_db_; }
    const std::string& warning() const { return warning_; }

private:
    struct ChanAnalysis {
        float coef[kFrame];
        double energy[kNumShort][kMaxBands];
        double thr[kNumShort][kMaxBands];
        double ath[kMaxBands];
        double bound[kNumShort][kMaxBands];  // ANCLS: largest allowed noise energy, < 0 = none
    };
    void encodeFrame(bool last);
    bool transientAt(int ch, int64_t frame);
    void analyse(int ch, int64_t frame, int win, ChanAnalysis& a);
    void psy(int ch, int win, ChanAnalysis& a);
    void denoise(int ch, int win, ChanAnalysis& a);
    void quantizeChannel(ChannelFrame& cf, const ChanAnalysis& a, int win, double offsetDb, int maxBand,
                         int noiseBand, bool lfe);
    void computeRefinement(ChannelFrame& cf, const ChanAnalysis& a, int layers);
    std::vector<uint8_t> codeFrame(std::vector<ElementFrame>& ef, std::vector<ElementState>& st, int layers,
                                   std::vector<std::vector<uint8_t>>& layerOut);

    EncoderConfig cfg_;
    StreamHeader hdr_;
    ElementMap map_;
    std::shared_ptr<const TokenModel> lm_;
    CodingContext cc_;
    std::vector<ElementState> est_;
    std::vector<std::vector<float>> in_;     // per-channel input, index 0 = sample (base_-1024)
    int64_t base_ = 0;                       // frame index of the next frame to encode
    int64_t pushed_ = 0;                     // samples pushed per channel
    bool flushed_ = false;
    std::vector<uint8_t> prevRightShort_;    // per element
    std::vector<std::vector<double>> prevThr_;  // per channel long-band thresholds (pre-echo control)
    std::deque<EncodedPacket> out_;
    std::vector<std::vector<double>> hpEnergy_;  // per channel 128-sample block energies
    std::vector<float> hpPrev_;
    Mdct mdctLong_{kLongN}, mdctShort_{2 * kShortLen};
    EncoderStats stats_;
    TokenSink* sink_ = nullptr;
    float offset_db_ = 0.f;
    double reservoir_ = 0;
    int maxBandLong_ = 0, maxBandShort_ = 0;
    // v1.1: bands above the low-pass up to these are sent as noise bands (level only).
    int hfBandLong_ = 0, hfBandShort_ = 0;
    std::string warning_;
    // Noise reduction state per channel: recent smoothed band levels (for the minimum-statistics
    // noise floor) and the current band gains.
    struct DenoiseState {
        std::vector<std::vector<double>> hist;
        std::vector<double> smooth, gain, post;
        int pos = 0, filled = 0;
    };
    std::vector<DenoiseState> dn_;
};

}  // namespace ancle
