#include <cstring>

#include "codec.h"

namespace ancle {

BandLayout BandLayout::make(int nbins) {
    BandLayout l;
    int k = 0;
    l.edges.push_back(0);
    while (k < nbins) {
        int w = 4 * ((k + 16) / 32);
        if (w < 4) w = 4;
        k += w;
        if (k > nbins) k = nbins;
        // Merge a tiny last band into its neighbour.
        if (nbins - k > 0 && nbins - k < 4) k = nbins;
        l.edges.push_back(k);
    }
    l.nbands = (int)l.edges.size() - 1;
    return l;
}

const BandLayout& longBands() {
    static const BandLayout l = BandLayout::make(kFrame);
    return l;
}
const BandLayout& shortBands() {
    static const BandLayout l = BandLayout::make(kShortLen);
    return l;
}

int numAcmContexts() { return 7 * 7 * 3 * 2; }

ChannelState::ChannelState() {
    coef.assign(numAcmContexts(), AdaptiveModel(kAlphabet, 24, 1u << 13));
    esc.assign(24, AdaptiveModel(2, 24, 1u << 12));
    bt.assign(16, AdaptiveModel(3, 24, 1u << 12));
    sfd.assign(3, AdaptiveModel(2 * kSfDeltaMax + 1, 24, 1u << 13));
    nfd.assign(3, AdaptiveModel(2 * kSfDeltaMax + 1, 24, 1u << 13));
    ref.assign((kMaxLayers - 1) * 9, AdaptiveModel(3, 24, 1u << 12));
    reset();
}

void ChannelState::reset() {
    for (int i = 0; i < kFrame; i++) { mem1[i] = kLMin; mem2[i] = kLMin; }
    memset(prev_bt, 3, sizeof(prev_bt));
    for (auto& m : coef) m.reset();
    for (auto& m : esc) m.reset();
    for (auto& m : bt) m.reset();
    for (auto& m : sfd) m.reset();
    for (auto& m : nfd) m.reset();
    for (auto& m : ref) m.reset();
}

// Channel masks follow WAVE_FORMAT_EXTENSIBLE bit order.
static constexpr uint32_t kSpkFL = 0x1, kSpkFR = 0x2, kSpkFC = 0x4, kSpkLFE = 0x8;

ElementMap ElementMap::make(int channels, uint32_t mask, bool ambisonic) {
    ElementMap m;
    if (ambisonic) {
        for (int c = 0; c < channels; c++) { m.elems.push_back({c}); m.lfe.push_back(false); }
        return m;
    }
    if (mask == 0) {
        static const uint32_t defaults[9] = {0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x13F, 0x63F};
        mask = channels <= 8 ? defaults[channels] : 0;
    }
    // Map channel index -> speaker bit (channels appear in increasing bit order).
    std::vector<uint32_t> spk;
    for (int b = 0; b < 32 && (int)spk.size() < channels; b++)
        if (mask & (1u << b)) spk.push_back(1u << b);
    while ((int)spk.size() < channels) spk.push_back(0);
    std::vector<bool> used(channels, false);
    // Pair channels that are left/right partners (consecutive bits, even index in mask order),
    // keep centre and LFE single.
    for (int c = 0; c < channels; c++) {
        if (used[c]) continue;
        bool single = spk[c] == kSpkFC || spk[c] == kSpkLFE || channels == 1;
        if (!single && c + 1 < channels && !used[c + 1] && spk[c + 1] != kSpkFC && spk[c + 1] != kSpkLFE) {
            m.elems.push_back({c, c + 1});
            m.lfe.push_back(false);
            used[c] = used[c + 1] = true;
        } else {
            m.elems.push_back({c});
            m.lfe.push_back(spk[c] == kSpkLFE);
            used[c] = true;
        }
    }
    (void)kSpkFL; (void)kSpkFR;
    return m;
}

// ---------------------------------------------------------------- checksums
uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint8_t crc8(const uint8_t* p, size_t n) {
    uint8_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x07) : (uint8_t)(c << 1);
    }
    return c;
}

void sha256(const uint8_t* data, size_t n, uint8_t out[32]) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    auto rotr = [](uint32_t x, int r) { return (x >> r) | (x << (32 - r)); };
    std::vector<uint8_t> msg(data, data + n);
    uint64_t bitlen = (uint64_t)n * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int i = 7; i >= 0; i--) msg.push_back((uint8_t)(bitlen >> (i * 8)));
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)msg[off + 4 * i] << 24 | (uint32_t)msg[off + 4 * i + 1] << 16 |
                   (uint32_t)msg[off + 4 * i + 2] << 8 | msg[off + 4 * i + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 4; j++) out[4 * i + j] = (uint8_t)(h[i] >> (24 - 8 * j));
}

// ---------------------------------------------------------------- header
namespace {
struct W {
    std::vector<uint8_t> b;
    void u8(uint32_t v) { b.push_back((uint8_t)v); }
    void u16(uint32_t v) { u8(v); u8(v >> 8); }
    void u32(uint32_t v) { u16(v); u16(v >> 16); }
    void u64(uint64_t v) { u32((uint32_t)v); u32((uint32_t)(v >> 32)); }
};
struct R {
    const uint8_t* p; size_t n; size_t i = 0; bool ok = true;
    uint32_t u8() { if (i >= n) { ok = false; return 0; } return p[i++]; }
    uint32_t u16() { uint32_t a = u8(); return a | u8() << 8; }
    uint32_t u32() { uint32_t a = u16(); return a | u16() << 16; }
    uint64_t u64() { uint64_t a = u32(); return a | (uint64_t)u32() << 32; }
};
}  // namespace

std::vector<uint8_t> StreamHeader::serialize() const {
    W w;
    w.b = {'A', 'N', 'C', 'L'};
    w.u8(version);
    w.u16(0);  // header size, patched below
    w.u32(sample_rate);
    w.u8(channels);
    w.u32(channel_mask);
    w.u16(frame_size);
    w.u16(pre_skip);
    w.u64(total_samples);
    w.u8(entropy_mode);
    w.u8((uint32_t)model_id.size());
    for (char c : model_id) w.u8((uint8_t)c);
    for (auto x : model_hash) w.u8(x);
    w.u8(profile);
    w.u8(bitrate_mode);
    w.u32(nominal_bitrate);
    w.u8(num_layers);
    w.u16(keyframe_interval);
    size_t total = w.b.size() + 4;
    w.b[5] = (uint8_t)total;
    w.b[6] = (uint8_t)(total >> 8);
    w.u32(crc32(w.b.data(), w.b.size()));
    return w.b;
}

bool StreamHeader::parse(const uint8_t* p, size_t n, StreamHeader& h, size_t* used, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (n < 11 || memcmp(p, "ANCL", 4) != 0) return fail("not an ANCLE stream (bad magic)");
    R r{p, n};
    r.i = 4;
    h.version = (uint8_t)r.u8();
    size_t size = r.u16();
    if (h.version != 1 && h.version != 2) return fail("unsupported ANCLE bitstream version");
    if (size < 11 || size > n) return fail("truncated ANCLE header");
    uint32_t crc = (uint32_t)p[size - 4] | (uint32_t)p[size - 3] << 8 | (uint32_t)p[size - 2] << 16 |
                   (uint32_t)p[size - 1] << 24;
    if (crc32(p, size - 4) != crc) return fail("ANCLE header checksum mismatch");
    r.n = size - 4;
    h.sample_rate = r.u32();
    h.channels = (uint8_t)r.u8();
    h.channel_mask = r.u32();
    h.frame_size = (uint16_t)r.u16();
    h.pre_skip = (uint16_t)r.u16();
    h.total_samples = r.u64();
    h.entropy_mode = (uint8_t)r.u8();
    size_t idl = r.u8();
    h.model_id.clear();
    for (size_t i = 0; i < idl; i++) h.model_id.push_back((char)r.u8());
    for (auto& x : h.model_hash) x = (uint8_t)r.u8();
    h.profile = (uint8_t)r.u8();
    h.bitrate_mode = (uint8_t)r.u8();
    h.nominal_bitrate = r.u32();
    h.num_layers = (uint8_t)r.u8();
    h.keyframe_interval = (uint16_t)r.u16();
    if (!r.ok) return fail("truncated ANCLE header fields");
    if (h.channels < 1 || h.channels > kMaxChannels) return fail("unsupported channel count");
    if (h.version == 1 && h.channels > 8) return fail("more than 8 channels needs bitstream v2");
    if (h.version == 1) h.profile &= (uint8_t)~kProfileAmbisonic;  // informational in v1
    if (h.sample_rate < 8000 || h.sample_rate > 384000) return fail("unsupported sample rate");
    if (h.frame_size != kFrame) return fail("unsupported frame size");
    if (h.num_layers < 1 || h.num_layers > kMaxLayers) return fail("bad layer count");
    if (h.entropy_mode > EM_MIX) return fail("unknown entropy mode");
    if (used) *used = size;
    return true;
}

// ---------------------------------------------------------------- packets
// Packet layout:
//   byte 0: bit0 keyframe, bit1 last frame, bits 2-3 = layers-1
//   [u16 end_trim if last]
//   [varint size of layer i for i < layers-1]
//   layer 0 data, layer 1 data, ...  (the last layer takes the remaining bytes)
//   final byte: CRC-8 over everything before it
static void putVarint(std::vector<uint8_t>& b, size_t v) {
    while (v >= 0x80) { b.push_back((uint8_t)(v | 0x80)); v >>= 7; }
    b.push_back((uint8_t)v);
}

std::vector<uint8_t> buildPacket(bool keyframe, bool last, int end_trim,
                                 const std::vector<std::vector<uint8_t>>& layers) {
    std::vector<uint8_t> b;
    int nl = (int)layers.size();
    b.push_back((uint8_t)((keyframe ? 1 : 0) | (last ? 2 : 0) | ((nl - 1) << 2)));
    if (last) { b.push_back((uint8_t)end_trim); b.push_back((uint8_t)(end_trim >> 8)); }
    for (int i = 0; i + 1 < nl; i++) putVarint(b, layers[i].size());
    for (auto& l : layers) b.insert(b.end(), l.begin(), l.end());
    b.push_back(crc8(b.data(), b.size()));
    return b;
}

bool parsePacket(const uint8_t* p, size_t n, PacketInfo& info) {
    if (n < 2) return false;
    if (crc8(p, n - 1) != p[n - 1]) return false;
    n -= 1;
    size_t i = 0;
    uint8_t f = p[i++];
    info.keyframe = f & 1;
    info.last = (f >> 1) & 1;
    info.layers = ((f >> 2) & 3) + 1;
    if (f & 0xF0) return false;
    if (info.layers > kMaxLayers) return false;
    info.end_trim = 0;
    if (info.last) {
        if (i + 2 > n) return false;
        info.end_trim = p[i] | p[i + 1] << 8;
        i += 2;
    }
    size_t sizes[kMaxLayers];
    for (int l = 0; l + 1 < info.layers; l++) {
        size_t v = 0;
        int shift = 0;
        while (true) {
            if (i >= n || shift > 28) return false;
            uint8_t c = p[i++];
            v |= (size_t)(c & 0x7F) << shift;
            shift += 7;
            if (!(c & 0x80)) break;
        }
        sizes[l] = v;
    }
    size_t pos = i;
    for (int l = 0; l < info.layers; l++) {
        size_t s = (l + 1 < info.layers) ? sizes[l] : (n - pos);
        if (pos + s > n) return false;
        info.layer_data[l] = p + pos;
        info.layer_size[l] = s;
        pos += s;
    }
    return true;
}

}  // namespace ancle
