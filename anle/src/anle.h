// ANLE — Advanced Next Lossless Encoder.
//
// Lossless (and, if asked, nearly lossless) audio coding for integer PCM. Each block of
// `block_size` frames is coded on its own (so every block is a seek point):
//   1. optional rounding of the lowest bits where the result stays under the masking threshold
//      (near-lossless levels only; never more than `max_saving` of the lossless size)
//   2. per-channel "wasted bits" shift (samples that are all multiples of 2^k)
//   3. stereo decorrelation: L/R, L/S, R/S or M/S, chosen per block
//   4. LPC prediction (order up to 32, quantised coefficients)
//   5. a cascade of normalised sign-data LMS stages (16 and 256 taps) on the LPC residual
//   6. adaptive context range coding of the final residual
// Everything after step 1 is exactly invertible with integer arithmetic.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace anle {

constexpr int kMaxChannels = 16;  // v1.1: up to 16 channels (7.1.4, 9.1.6, 3rd-order ambisonics)
constexpr int kMaxOrder = 32;
constexpr int kVersion = 1;

struct Header {
    uint32_t sample_rate = 0;
    int channels = 0;
    int bits = 0;               // 8..32 bits per sample (integer PCM)
    uint32_t channel_mask = 0;
    uint64_t total_frames = 0;  // 0 = unknown
    uint32_t block_size = 8192;
    int level = 0;              // 0 = lossless; 1..9 near-lossless
    uint8_t pcm_hash[16] = {};  // SHA-256 prefix of the decoded PCM (little-endian samples); 0 = unknown
    bool exact = true;          // decoded PCM is bit-identical to the input

    std::vector<uint8_t> serialize() const;
    static bool parse(const uint8_t* p, size_t n, Header& h, size_t* used, std::string* err);
};

struct EncoderConfig {
    int level = 0;              // 0 lossless, 1..9 nearly lossless
    double max_saving = 0.0635; // the most a near-lossless file may save against lossless (6.35 %)
    uint32_t block_size = 8192;
    int effort = 5;             // 0..9: LPC order search breadth
};

struct BlockStats {
    size_t lossless_bytes = 0;  // what this block costs losslessly
    size_t bytes = 0;           // what it cost as written
    int rounded_bits = 0;       // LSBs rounded away (0 = exact)
};

// Encodes one block (interleaved int32 samples, `frames` frames). In near-lossless mode the
// samples are rounded in place, so `pcm` afterwards holds exactly what the decoder will output.
std::vector<uint8_t> encodeBlock(const Header& h, const EncoderConfig& cfg, int32_t* pcm, int frames,
                                 int roundBits);
// Decodes one block; returns false on corrupt data.
bool decodeBlock(const Header& h, const uint8_t* data, size_t size, int frames, int32_t* pcm);

// Near-lossless: how many low bits of this block can be rounded away while the rounding noise stays
// below the masking threshold (0..bits-1). Level 1..9 sets the safety margin.
int maskedRoundBits(const Header& h, const int32_t* pcm, int frames, int level);

// Stream encoder that applies the 6.35 % saving cap across the whole file.
class Encoder {
public:
    Encoder(const Header& h, const EncoderConfig& c);
    // Encodes a block; `pcm` is rounded in place when near-lossless rounding was used.
    std::vector<uint8_t> encode(int32_t* pcm, int frames, BlockStats* st = nullptr);
    double savedFraction() const { return lossless_ ? (double)(lossless_ - written_) / (double)lossless_ : 0.0; }
    size_t losslessBytes() const { return lossless_; }
    size_t writtenBytes() const { return written_; }

private:
    Header h_;
    EncoderConfig c_;
    size_t lossless_ = 0, written_ = 0;
};

}  // namespace anle
