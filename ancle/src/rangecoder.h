// ANCLE range coder and adaptive probability models.
//
// The coder is a 32-bit range coder with carry propagation (the same family as
// the LZMA range coder). All probability arithmetic is integer, so encoder and
// decoder stay in lock-step on every platform.
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include <stdexcept>

namespace ancle {

struct DecodeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class RangeEncoder {
public:
    RangeEncoder() { reset(); }
    void reset() {
        low_ = 0; range_ = 0xFFFFFFFFu; cache_ = 0; cacheSize_ = 1; out_.clear();
    }
    // Encode a symbol occupying [start, start+size) out of total (total <= 2^16).
    void encode(uint32_t start, uint32_t size, uint32_t total) {
        uint32_t r = range_ / total;
        low_ += (uint64_t)start * r;
        range_ = size * r;
        while (range_ < (1u << 24)) { range_ <<= 8; shiftLow(); }
    }
    void bits(uint32_t value, int n) {  // raw equiprobable bits, MSB first
        while (n > 0) {
            int k = n > 16 ? 16 : n;
            n -= k;
            uint32_t v = (value >> n) & ((1u << k) - 1);
            encode(v, 1, 1u << k);
        }
    }
    const std::vector<uint8_t>& finish() {
        for (int i = 0; i < 5; i++) shiftLow();
        return out_;
    }
    size_t bytesSoFar() const { return out_.size() + cacheSize_ + 4; }

private:
    void shiftLow() {
        if ((uint32_t)low_ < 0xFF000000u || (low_ >> 32) != 0) {
            uint8_t carry = (uint8_t)(low_ >> 32);
            uint8_t temp = cache_;
            do {
                out_.push_back((uint8_t)(temp + carry));
                temp = 0xFF;
            } while (--cacheSize_ != 0);
            cache_ = (uint8_t)(low_ >> 24);
        }
        cacheSize_++;
        low_ = (low_ & 0x00FFFFFFu) << 8;
    }
    uint64_t low_;
    uint32_t range_;
    uint8_t cache_;
    uint64_t cacheSize_;
    std::vector<uint8_t> out_;
};

class RangeDecoder {
public:
    RangeDecoder(const uint8_t* data, size_t size) : p_(data), end_(data + size) {
        range_ = 0xFFFFFFFFu; code_ = 0;
        for (int i = 0; i < 5; i++) code_ = (code_ << 8) | next();
    }
    // Returns the cumulative-frequency target; caller finds the symbol, then calls consume().
    uint32_t target(uint32_t total) {
        r_ = range_ / total;
        uint32_t v = code_ / r_;
        if (v >= total) throw DecodeError("range decoder target out of range (corrupt stream)");
        return v;
    }
    void consume(uint32_t start, uint32_t size) {
        code_ -= start * r_;
        range_ = size * r_;
        while (range_ < (1u << 24)) { code_ = (code_ << 8) | next(); range_ <<= 8; }
    }
    uint32_t bits(int n) {
        uint32_t v = 0;
        while (n > 0) {
            int k = n > 16 ? 16 : n;
            n -= k;
            uint32_t t = target(1u << k);
            consume(t, 1);
            v = (v << k) | t;
        }
        return v;
    }
    // Number of bytes consumed past the end of the buffer (used to detect truncation).
    int overrun() const { return overrun_; }

private:
    uint8_t next() {
        if (p_ < end_) return *p_++;
        overrun_++;
        return 0;
    }
    const uint8_t* p_;
    const uint8_t* end_;
    uint32_t range_, code_, r_ = 1;
    int overrun_ = 0;
};

// Adaptive multi-symbol frequency model (N <= 64 symbols).
class AdaptiveModel {
public:
    explicit AdaptiveModel(int n = 2, int inc = 24, uint32_t limit = 1u << 13)
        : n_(n), inc_(inc), limit_(limit) { reset(); }
    void reset() {
        freq_.assign(n_, 1);
        total_ = n_;
    }
    int size() const { return n_; }
    void encode(RangeEncoder& rc, int s) {
        uint32_t start = 0;
        for (int i = 0; i < s; i++) start += freq_[i];
        rc.encode(start, freq_[s], total_);
        update(s);
    }
    int decode(RangeDecoder& rd) {
        uint32_t t = rd.target(total_);
        uint32_t start = 0;
        int s = 0;
        while (start + freq_[s] <= t) { start += freq_[s]; s++; }
        rd.consume(start, freq_[s]);
        update(s);
        return s;
    }
    // Cost estimate in 1/256 bit units (for encoder decisions only).
    const std::vector<uint16_t>& freqs() const { return freq_; }
    uint32_t total() const { return total_; }
    void update(int s) {
        freq_[s] += inc_;
        total_ += inc_;
        if (total_ > limit_) {
            total_ = 0;
            for (auto& f : freq_) { f = (uint16_t)((f + 1) >> 1); total_ += f; }
        }
    }

private:
    int n_, inc_;
    uint32_t limit_;
    std::vector<uint16_t> freq_;
    uint32_t total_ = 0;
};

// Code a symbol with a static cumulative table (freq table, total = sum).
inline void encodeWithFreqs(RangeEncoder& rc, const uint16_t* freq, int n, int s, uint32_t total) {
    uint32_t start = 0;
    for (int i = 0; i < s; i++) start += freq[i];
    (void)n;
    rc.encode(start, freq[s], total);
}
inline int decodeWithFreqs(RangeDecoder& rd, const uint16_t* freq, int n, uint32_t total) {
    uint32_t t = rd.target(total);
    uint32_t start = 0;
    int s = 0;
    while (s < n - 1 && start + freq[s] <= t) { start += freq[s]; s++; }
    if (start + freq[s] <= t) throw DecodeError("symbol search failed (corrupt stream)");
    rd.consume(start, freq[s]);
    return s;
}

}  // namespace ancle
