// Tags (title, artist, album, ...) and cover art for .ancl and .anne files. Header-only, shared
// by libancle and libanle.
//
// Both files keep them in one chunk between the seek index and the trailer, so the packet data
// and every index offset stay where they were, and readers that do not know the chunk skip it:
//
//   [header][pages or blocks][index]["AnMd" (.ancl) or "ANMD" (.anne)  u32 size  u32 crc32(payload)  payload][trailer]
//
//   payload = u8 version (1), u32 count, item * count
//   item    = u8 kind
//             kind 1 (text):    u16 key_len, key (UTF-8, lower case), u32 value_len, value (UTF-8)
//             kind 2 (picture): u8 picture_type (ID3v2 APIC / FLAC: 3 = front cover), u16 mime_len, mime,
//                               u16 desc_len, description, u32 data_len, data
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace avtags {

struct Text {
    std::string key, value;
};

struct Picture {
    int type = 3;
    std::string mime, description;
    std::vector<uint8_t> data;
};

struct Tags {
    std::vector<Text> text;
    std::vector<Picture> pictures;

    bool empty() const { return text.empty() && pictures.empty(); }

    // Sets a text tag (keys are compared case-insensitively and stored in lower case).
    void set(std::string key, const std::string& value) {
        for (auto& c : key) c = (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        for (auto& t : text)
            if (t.key == key) { t.value = value; return; }
        text.push_back({key, value});
    }
    const std::string* get(const std::string& key) const {
        for (auto& t : text)
            if (t.key == key) return &t.value;
        return nullptr;
    }

    std::vector<uint8_t> payload() const {
        std::vector<uint8_t> b;
        auto u8 = [&](uint32_t v) { b.push_back((uint8_t)v); };
        auto u16 = [&](uint32_t v) { u8(v); u8(v >> 8); };
        auto u32 = [&](uint32_t v) { u16(v & 0xFFFF); u16(v >> 16); };
        auto raw = [&](const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); };
        u8(1);
        u32((uint32_t)(text.size() + pictures.size()));
        for (auto& t : text) {
            u8(1);
            size_t k = std::min<size_t>(t.key.size(), 65535);
            u16((uint32_t)k); raw(t.key.data(), k);
            u32((uint32_t)t.value.size()); raw(t.value.data(), t.value.size());
        }
        for (auto& p : pictures) {
            u8(2);
            u8((uint32_t)p.type);
            size_t m = std::min<size_t>(p.mime.size(), 65535), d = std::min<size_t>(p.description.size(), 65535);
            u16((uint32_t)m); raw(p.mime.data(), m);
            u16((uint32_t)d); raw(p.description.data(), d);
            u32((uint32_t)p.data.size()); raw(p.data.data(), p.data.size());
        }
        return b;
    }

    // Parses a payload; returns false if it is malformed (out keeps what was read before that).
    static bool parse(const uint8_t* p, size_t n, Tags& out) {
        size_t i = 0;
        auto have = [&](size_t k) { return n - i >= k; };
        auto r16 = [&]() { uint32_t v = p[i] | p[i + 1] << 8; i += 2; return v; };
        auto r32 = [&]() { uint32_t v = p[i] | p[i + 1] << 8 | p[i + 2] << 16 | (uint32_t)p[i + 3] << 24; i += 4; return v; };
        if (!have(5) || p[0] != 1) return false;
        i = 1;
        uint32_t count = r32();
        for (uint32_t c = 0; c < count; c++) {
            if (!have(1)) return false;
            int kind = p[i++];
            if (kind == 1) {
                if (!have(2)) return false;
                uint32_t kl = r16();
                if (!have(kl + 4)) return false;
                std::string key((const char*)p + i, kl); i += kl;
                uint32_t vl = r32();
                if (!have(vl)) return false;
                out.text.push_back({key, std::string((const char*)p + i, vl)});
                i += vl;
            } else if (kind == 2) {
                Picture pic;
                if (!have(3)) return false;
                pic.type = p[i++];
                uint32_t ml = r16();
                if (!have(ml + 2)) return false;
                pic.mime.assign((const char*)p + i, ml); i += ml;
                uint32_t dl = r16();
                if (!have(dl + 4)) return false;
                pic.description.assign((const char*)p + i, dl); i += dl;
                uint32_t sz = r32();
                if (!have(sz)) return false;
                pic.data.assign(p + i, p + i + sz); i += sz;
                out.pictures.push_back(std::move(pic));
            } else {
                return false;  // unknown kind: its length is unknown, so stop here
            }
        }
        return true;
    }
};

// CRC-32 (IEEE, as zlib) for the chunk.
inline uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// The whole chunk (tag, size, CRC, payload); empty if there is nothing to store.
inline std::vector<uint8_t> chunk(const char tag[4], const Tags& t) {
    std::vector<uint8_t> out;
    if (t.empty()) return out;
    std::vector<uint8_t> pl = t.payload();
    out.insert(out.end(), tag, tag + 4);
    uint32_t n = (uint32_t)pl.size(), c = crc32(pl.data(), pl.size());
    for (int i = 0; i < 4; i++) out.push_back((uint8_t)(n >> (8 * i)));
    for (int i = 0; i < 4; i++) out.push_back((uint8_t)(c >> (8 * i)));
    out.insert(out.end(), pl.begin(), pl.end());
    return out;
}

// Reads the chunk at p (n bytes available). Returns true if one was there and is intact.
inline bool readChunk(const char tag[4], const uint8_t* p, size_t n, Tags& out) {
    if (n < 12 || memcmp(p, tag, 4) != 0) return false;
    uint32_t sz = p[4] | p[5] << 8 | p[6] << 16 | (uint32_t)p[7] << 24;
    uint32_t c = p[8] | p[9] << 8 | p[10] << 16 | (uint32_t)p[11] << 24;
    if (n - 12 < sz || crc32(p + 12, sz) != c) return false;
    return Tags::parse(p + 12, sz, out);
}

// Reads the tags of a complete .ancl ("AnIx", "AnEd", "AnMd") or .anne ("ANIX", "ANED", "ANMD") file
// by seeking to its trailer, without reading the audio. Returns false if there are none.
inline bool readFileTags(const char* path, const char ix[4], const char end[4], const char md[4], Tags& out) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    auto rd = [&](long long pos, uint8_t* b, size_t n) {
        return fseeko(f, (off_t)pos, SEEK_SET) == 0 && fread(b, 1, n, f) == n;
    };
    bool ok = false;
    uint8_t t[12], h[8];
    if (fseeko(f, 0, SEEK_END) == 0) {
        long long size = (long long)ftello(f);
        if (size >= 20 && rd(size - 12, t, 12) && memcmp(t + 8, end, 4) == 0) {
            unsigned long long ixo = 0;
            for (int i = 7; i >= 0; i--) ixo = ixo << 8 | t[i];
            if ((long long)ixo + 8 <= size - 12 && rd((long long)ixo, h, 8) && memcmp(h, ix, 4) == 0) {
                unsigned long long n = h[4] | h[5] << 8 | h[6] << 16 | (unsigned long long)h[7] << 24;
                long long mpos = (long long)(ixo + 8 + n * 16), mlen = size - 12 - mpos;
                if (mlen >= 12 && mlen < (1ll << 31)) {
                    std::vector<uint8_t> buf((size_t)mlen);
                    ok = rd(mpos, buf.data(), buf.size()) && readChunk(md, buf.data(), buf.size(), out);
                }
            }
        }
    }
    fclose(f);
    return ok;
}

// RIFF LIST/INFO chunk for WAV output (text tags only; WAV has no standard place for pictures).
inline std::vector<uint8_t> wavInfo(const Tags& t) {
    static const char* map[][2] = {{"title", "INAM"},  {"artist", "IART"},    {"album", "IPRD"},
                                   {"date", "ICRD"},   {"genre", "IGNR"},     {"comment", "ICMT"},
                                   {"track", "ITRK"},  {"copyright", "ICOP"}, {"composer", "IMUS"},
                                   {"encoder", "ISFT"}};
    std::vector<uint8_t> body = {'I', 'N', 'F', 'O'};
    for (auto& m : map) {
        const std::string* v = t.get(m[0]);
        if (!v || v->empty()) continue;
        uint32_t n = (uint32_t)v->size() + 1;  // with its terminating NUL
        body.insert(body.end(), m[1], m[1] + 4);
        for (int i = 0; i < 4; i++) body.push_back((uint8_t)(n >> (8 * i)));
        body.insert(body.end(), v->begin(), v->end());
        body.push_back(0);
        if (n & 1) body.push_back(0);
    }
    if (body.size() == 4) return {};
    std::vector<uint8_t> out = {'L', 'I', 'S', 'T'};
    uint32_t n = (uint32_t)body.size();
    for (int i = 0; i < 4; i++) out.push_back((uint8_t)(n >> (8 * i)));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

}  // namespace avtags
