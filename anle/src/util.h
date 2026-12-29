// Small helpers shared by the ANLE library and tools: little-endian I/O, CRC-32, SHA-256.
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace anle {

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
inline uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
inline uint64_t rd64(const uint8_t* p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

struct Bytes {
    std::vector<uint8_t> v;
    void u8(uint32_t x) { v.push_back((uint8_t)x); }
    void u16(uint32_t x) { u8(x); u8(x >> 8); }
    void u32(uint32_t x) { u16(x); u16(x >> 16); }
    void u64(uint64_t x) { u32((uint32_t)x); u32((uint32_t)(x >> 32)); }
    void raw(const void* p, size_t n) { v.insert(v.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
};

uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc = 0);

// Incremental SHA-256 (FIPS 180-4).
class Sha256 {
public:
    Sha256();
    void update(const uint8_t* p, size_t n);
    void final(uint8_t out[32]);

private:
    void block(const uint8_t* p);
    uint32_t h_[8];
    uint8_t buf_[64];
    size_t len_ = 0;
    uint64_t total_ = 0;
};

// Hash of decoded PCM as stored in the header: each sample as a little-endian int32.
inline void hashSamples(Sha256& s, const int32_t* x, size_t n) {
    uint8_t b[4096];
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = (uint32_t)x[i];
        b[k++] = (uint8_t)v; b[k++] = (uint8_t)(v >> 8); b[k++] = (uint8_t)(v >> 16); b[k++] = (uint8_t)(v >> 24);
        if (k == sizeof(b)) { s.update(b, k); k = 0; }
    }
    if (k) s.update(b, k);
}

}  // namespace anle
