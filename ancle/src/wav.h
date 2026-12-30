#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ancle {

struct WavData {
    uint32_t sample_rate = 0;
    int channels = 0;
    uint32_t channel_mask = 0;
    int bits = 0;          // source bit depth
    bool is_float = false;
    std::vector<float> samples;  // interleaved, [-1, 1]
};

// Streaming WAV reader: constant memory, works on pipes.
class WavReader {
public:
    ~WavReader();
    bool open(const std::string& path, std::string* err);  // "-" = stdin
    bool open(FILE* f, bool own, std::string* err);         // e.g. a pipe from FFmpeg
    // Reads up to maxFrames interleaved frames; returns frames read (0 at the end).
    size_t read(float* out, size_t maxFrames);
    uint32_t sampleRate() const { return rate_; }
    int channels() const { return ch_; }
    uint32_t channelMask() const { return mask_; }
    uint64_t totalFrames() const { return total_; }  // 0 = unknown (pipe with no valid size)

private:
    FILE* f_ = nullptr;
    bool own_ = false;
    uint32_t rate_ = 0, mask_ = 0;
    int ch_ = 0, bps_ = 0, tag_ = 0;
    uint64_t total_ = 0, left_ = 0;  // left_ in bytes; UINT64_MAX = until EOF
    std::vector<uint8_t> buf_;
};

// Streaming WAV writer. If `expectedFrames` is right, nothing is patched afterwards, so the output
// can be a pipe; otherwise the sizes are fixed on close() when the file is seekable.
class WavWriter {
public:
    ~WavWriter();
    bool open(const std::string& path, uint32_t rate, int channels, uint32_t mask, int format,
              uint64_t expectedFrames, std::string* err);  // format 16, 24 (PCM) or 32 (float)
    bool write(const float* in, size_t frames);
    bool close(std::string* err);
    // A RIFF chunk (e.g. LIST/INFO tags) written before the data; call before open().
    void setExtraChunk(std::vector<uint8_t> c) { extra_ = std::move(c); }

private:
    std::vector<uint8_t> header(uint64_t frames) const;
    std::vector<uint8_t> extra_;
    FILE* f_ = nullptr;
    bool own_ = false;
    uint32_t rate_ = 0, mask_ = 0;
    int ch_ = 0, format_ = 16;
    uint64_t expected_ = 0, written_ = 0;
    std::vector<uint8_t> buf_;
};

// Reads PCM 8/16/24/32-bit and IEEE float 32/64 WAV (incl. WAVE_FORMAT_EXTENSIBLE, RF64 not supported).
// path "-" reads stdin.
bool readWav(const std::string& path, WavData& w, std::string* err);
// format: 16 or 24 (PCM) or 32 (float).
bool writeWav(const std::string& path, const WavData& w, int format, std::string* err,
              const std::vector<uint8_t>& extraChunk = {});

}  // namespace ancle
