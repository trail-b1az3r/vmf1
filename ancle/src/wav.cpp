#include "wav.h"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace ancle {

static uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

WavReader::~WavReader() {
    if (f_ && own_) fclose(f_);
}

bool WavReader::open(const std::string& path, std::string* err) {
    FILE* f = path == "-" ? stdin : fopen(path.c_str(), "rb");
    if (!f) { if (err) *err = "cannot open " + path; return false; }
    return open(f, path != "-", err);
}

bool WavReader::open(FILE* f, bool own, std::string* err) {
    auto fail = [&](const std::string& m) { if (err) *err = m; return false; };
    f_ = f;
    own_ = own;
    uint8_t h[12];
    if (fread(h, 1, 12, f_) != 12 || memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0)
        return fail("not a RIFF/WAVE file (convert other formats with ffmpeg first)");
    bool haveFmt = false;
    int bits = 0;
    while (true) {
        uint8_t c[8];
        if (fread(c, 1, 8, f_) != 8) return fail("WAV file has no fmt or data chunk");
        uint32_t sz = rd32(c + 4);
        if (memcmp(c, "data", 4) == 0) {
            if (!haveFmt) return fail("WAV data chunk before fmt chunk");
            // Streams written to pipes often carry a bogus size (0 or 0xFFFFFFFF): read to EOF.
            bool bogus = sz == 0 || sz == 0xFFFFFFFFu;
            left_ = bogus ? UINT64_MAX : sz;
            if (!bogus) total_ = sz / (uint64_t)(bps_ * ch_);
            if (own_ && !bogus) {
                // Clamp a size that claims more than the file holds.
                long here = ftell(f_);
                if (here >= 0 && fseek(f_, 0, SEEK_END) == 0) {
                    long end = ftell(f_);
                    if (end >= here && (uint64_t)(end - here) < sz) {
                        left_ = (uint64_t)(end - here);
                        total_ = left_ / (uint64_t)(bps_ * ch_);
                    }
                    fseek(f_, here, SEEK_SET);
                }
            }
            return true;
        }
        std::vector<uint8_t> body(sz + (sz & 1));
        if (!body.empty() && fread(body.data(), 1, body.size(), f_) != body.size())
            return fail("truncated WAV header");
        if (memcmp(c, "fmt ", 4) == 0 && sz >= 16) {
            tag_ = rd16(&body[0]);
            ch_ = rd16(&body[2]);
            rate_ = rd32(&body[4]);
            bits = rd16(&body[14]);
            if (tag_ == 0xFFFE && sz >= 40) {
                mask_ = rd32(&body[20]);
                tag_ = rd16(&body[24]);
            }
            if (ch_ < 1 || ch_ > 16) return fail("unsupported channel count (1..16)");
            if (!(tag_ == 1 || tag_ == 3)) return fail("unsupported WAV encoding (PCM or IEEE float only)");
            bps_ = bits / 8;
            if (bps_ < 1 || (tag_ == 1 && bps_ > 4) || (tag_ == 3 && bps_ != 4 && bps_ != 8))
                return fail("unsupported bit depth");
            haveFmt = true;
        }
    }
}

size_t WavReader::read(float* out, size_t maxFrames) {
    if (!f_ || left_ == 0) return 0;
    size_t fb = (size_t)bps_ * ch_;
    size_t want = maxFrames * fb;
    if (left_ != UINT64_MAX && want > left_) want = (size_t)(left_ / fb * fb);
    buf_.resize(want);
    size_t got = fread(buf_.data(), 1, want, f_);
    got -= got % fb;
    if (left_ != UINT64_MAX) left_ -= got;
    if (got < want) left_ = 0;
    size_t n = got / bps_;
    for (size_t i = 0; i < n; i++) {
        const uint8_t* p = buf_.data() + i * bps_;
        float v;
        if (tag_ == 3) {
            if (bps_ == 4) { float x; memcpy(&x, p, 4); v = x; }
            else { double x; memcpy(&x, p, 8); v = (float)x; }
        } else if (bps_ == 1) v = (p[0] - 128) / 128.f;
        else if (bps_ == 2) v = (int16_t)rd16(p) / 32768.f;
        else if (bps_ == 3) { int32_t x = (int32_t)(p[0] << 8 | p[1] << 16 | (uint32_t)p[2] << 24) >> 8; v = x / 8388608.f; }
        else v = (float)((int32_t)rd32(p) / 2147483648.0);
        out[i] = v;
    }
    return got / fb;
}

bool readWav(const std::string& path, WavData& w, std::string* err) {
    WavReader r;
    if (!r.open(path, err)) return false;
    w.sample_rate = r.sampleRate();
    w.channels = r.channels();
    w.channel_mask = r.channelMask();
    w.samples.clear();
    if (r.totalFrames()) w.samples.reserve((size_t)r.totalFrames() * w.channels);
    std::vector<float> tmp((size_t)65536 * w.channels);
    size_t n;
    while ((n = r.read(tmp.data(), 65536)) > 0) w.samples.insert(w.samples.end(), tmp.begin(), tmp.begin() + n * w.channels);
    return true;
}

WavWriter::~WavWriter() {
    if (f_ && own_) fclose(f_);
}

std::vector<uint8_t> WavWriter::header(uint64_t frames) const {
    int bps = format_ == 16 ? 2 : (format_ == 24 ? 3 : 4);
    bool fl = format_ == 32;
    uint64_t ds = frames * ch_ * bps;
    uint32_t dataSize = ds > 0xFFFFFFF0ull ? 0xFFFFFFFFu : (uint32_t)ds;
    bool ext = ch_ > 2 || mask_ != 0;
    std::vector<uint8_t> h;
    auto p32 = [&](uint32_t v) { for (int i = 0; i < 4; i++) h.push_back((uint8_t)(v >> (8 * i))); };
    auto p16 = [&](uint32_t v) { h.push_back((uint8_t)v); h.push_back((uint8_t)(v >> 8)); };
    uint32_t fmtSize = ext ? 40 : 16;
    h.insert(h.end(), {'R', 'I', 'F', 'F'});
    p32(dataSize == 0xFFFFFFFFu ? 0xFFFFFFFFu : 4 + 8 + fmtSize + (uint32_t)extra_.size() + 8 + dataSize);
    h.insert(h.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    p32(fmtSize);
    p16(ext ? 0xFFFE : (fl ? 3 : 1));
    p16(ch_);
    p32(rate_);
    p32(rate_ * ch_ * bps);
    p16(ch_ * bps);
    p16(bps * 8);
    if (ext) {
        p16(22);
        p16(bps * 8);
        p32(mask_);
        // KSDATAFORMAT_SUBTYPE_PCM / IEEE_FLOAT GUID
        p16(fl ? 3 : 1);
        const uint8_t g[14] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        h.insert(h.end(), g, g + 14);
    }
    h.insert(h.end(), extra_.begin(), extra_.end());
    h.insert(h.end(), {'d', 'a', 't', 'a'});
    p32(dataSize);
    return h;
}

bool WavWriter::open(const std::string& path, uint32_t rate, int channels, uint32_t mask, int format,
                     uint64_t expectedFrames, std::string* err) {
    f_ = path == "-" ? stdout : fopen(path.c_str(), "wb");
    own_ = path != "-";
    if (!f_) { if (err) *err = "cannot create " + path; return false; }
    rate_ = rate; ch_ = channels; mask_ = mask; format_ = format; expected_ = expectedFrames;
    auto h = header(expectedFrames);
    return fwrite(h.data(), 1, h.size(), f_) == h.size();
}

bool WavWriter::write(const float* in, size_t frames) {
    int bps = format_ == 16 ? 2 : (format_ == 24 ? 3 : 4);
    size_t n = frames * ch_;
    buf_.resize(n * bps);
    for (size_t i = 0; i < n; i++) {
        float v = in[i];
        uint8_t* p = buf_.data() + i * bps;
        if (format_ == 32) { memcpy(p, &v, 4); continue; }
        double s = v < -1.f ? -1.0 : (v > 1.f ? 1.0 : v);
        if (bps == 2) {
            int x = (int)std::lrint(s * 32767.0);
            p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8);
        } else {
            int x = (int)std::lrint(s * 8388607.0);
            p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8); p[2] = (uint8_t)(x >> 16);
        }
    }
    written_ += frames;
    return fwrite(buf_.data(), 1, buf_.size(), f_) == buf_.size();
}

bool WavWriter::close(std::string* err) {
    if (!f_) return false;
    bool ok = !ferror(f_);
    if (written_ != expected_ && own_ && fseek(f_, 0, SEEK_SET) == 0) {
        auto h = header(written_);
        ok &= fwrite(h.data(), 1, h.size(), f_) == h.size();
    }
    if (own_) ok &= fclose(f_) == 0; else fflush(f_);
    f_ = nullptr;
    if (!ok && err) *err = "write error";
    return ok;
}

bool writeWav(const std::string& path, const WavData& w, int format, std::string* err,
              const std::vector<uint8_t>& extraChunk) {
    WavWriter wr;
    wr.setExtraChunk(extraChunk);
    uint64_t frames = w.samples.size() / w.channels;
    if (!wr.open(path, w.sample_rate, w.channels, w.channel_mask, format, frames, err)) return false;
    if (!wr.write(w.samples.data(), frames)) { if (err) *err = "write error"; return false; }
    return wr.close(err);
}

}  // namespace ancle
