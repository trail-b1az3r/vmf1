// C API over the ANLE codec (include/anle/anle.h).
#include "anle/anle.h"

#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "anle.h"
#include "util.h"
#include "../../ancle/src/tags.h"

namespace {

void setErr(char* err, size_t len, const std::string& m) {
    if (!err || !len) return;
    size_t n = m.size() < len - 1 ? m.size() : len - 1;
    memcpy(err, m.data(), n);
    err[n] = 0;
}

void toInfo(const anle::Header& h, anle_stream_info* i) {
    i->sample_rate = h.sample_rate;
    i->channels = h.channels;
    i->bits = h.bits;
    i->channel_mask = h.channel_mask;
    i->total_frames = h.total_frames;
    i->block_size = h.block_size;
    i->level = h.level;
    i->exact = h.exact ? 1 : 0;
    memcpy(i->pcm_hash, h.pcm_hash, 16);
}

}  // namespace

struct anle_decoder {
    anle::Header h;
};

struct anle_encoder {
    anle::Header h;
    anle::EncoderConfig c;
    std::unique_ptr<anle::Encoder> enc;
    anle::Sha256 sha;
    uint64_t frames = 0;
    bool exact = true;
    std::vector<uint8_t> out;
};

extern "C" {

const char* anle_version(void) { return ANLE_VERSION_STRING; }

int anle_parse_header(const uint8_t* p, size_t n, anle_stream_info* info, char* err, size_t errlen) {
    anle::Header h;
    std::string e;
    if (!p || !anle::Header::parse(p, n, h, nullptr, &e)) {
        setErr(err, errlen, p ? e : "no header");
        return -1;
    }
    if (info) toInfo(h, info);
    return 0;
}

anle_decoder* anle_decoder_create(const uint8_t* p, size_t n, char* err, size_t errlen) {
    auto* d = new (std::nothrow) anle_decoder;
    if (!d) return nullptr;
    std::string e;
    if (!p || !anle::Header::parse(p, n, d->h, nullptr, &e)) {
        setErr(err, errlen, p ? e : "no header");
        delete d;
        return nullptr;
    }
    return d;
}

void anle_decoder_destroy(anle_decoder* d) { delete d; }

int anle_decoder_info(const anle_decoder* d, anle_stream_info* info) {
    if (!d || !info) return -1;
    toInfo(d->h, info);
    return 0;
}

int anle_decode_block(anle_decoder* d, const uint8_t* data, size_t size, int frames, int32_t* out) {
    if (!d || !out || frames <= 0 || (uint32_t)frames > d->h.block_size) return -1;
    bool ok = data && anle::decodeBlock(d->h, data, size, frames, out);
    if (!ok) memset(out, 0, sizeof(int32_t) * (size_t)frames * d->h.channels);
    return ok ? 0 : -1;
}

void anle_encoder_config_default(anle_encoder_config* cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->block_size = 8192;
    cfg->effort = 5;
}

anle_encoder* anle_encoder_create(const anle_encoder_config* cfg, char* err, size_t errlen) {
    if (!cfg) return nullptr;
    if (cfg->channels < 1 || cfg->channels > ANLE_MAX_CHANNELS || cfg->bits < 4 || cfg->bits > 32 ||
        cfg->sample_rate == 0 || cfg->level < 0 || cfg->level > 9) {
        setErr(err, errlen, "invalid ANLE encoder settings");
        return nullptr;
    }
    uint32_t bs = cfg->block_size ? cfg->block_size : 8192;
    if (bs < 16 || bs > (1u << 20)) {
        setErr(err, errlen, "block size must be 16..1048576");
        return nullptr;
    }
    auto* e = new (std::nothrow) anle_encoder;
    if (!e) return nullptr;
    e->h.sample_rate = cfg->sample_rate;
    e->h.channels = cfg->channels;
    e->h.bits = cfg->bits;
    e->h.channel_mask = cfg->channel_mask;
    e->h.block_size = bs;
    e->h.level = cfg->level;
    e->h.exact = cfg->level == 0;
    e->c.level = cfg->level;
    e->c.block_size = bs;
    e->c.effort = cfg->effort < 0 ? 0 : cfg->effort > 9 ? 9 : cfg->effort;
    e->enc.reset(new anle::Encoder(e->h, e->c));
    return e;
}

void anle_encoder_destroy(anle_encoder* e) { delete e; }

size_t anle_encoder_header(anle_encoder* e, uint8_t* buf, size_t cap) {
    if (!e) return 0;
    anle::Header h = e->h;
    if (e->frames) {
        h.total_frames = e->frames;
        anle::Sha256 copy = e->sha;
        uint8_t d[32];
        copy.final(d);
        memcpy(h.pcm_hash, d, 16);
        h.exact = e->exact;
    }
    std::vector<uint8_t> b = h.serialize();
    if (buf && cap >= b.size()) memcpy(buf, b.data(), b.size());
    return b.size();
}

const uint8_t* anle_encode_block(anle_encoder* e, int32_t* pcm, int frames, size_t* size) {
    if (!e || !pcm || frames <= 0 || (uint32_t)frames > e->h.block_size) return nullptr;
    anle::BlockStats st;
    e->out = e->enc->encode(pcm, frames, &st);
    if (st.rounded_bits) e->exact = false;
    anle::hashSamples(e->sha, pcm, (size_t)frames * e->h.channels);
    e->frames += (uint64_t)frames;
    if (size) *size = e->out.size();
    return e->out.data();
}

double anle_encoder_saved_fraction(const anle_encoder* e) { return e ? e->enc->savedFraction() : 0.0; }

}  // extern "C"

extern "C" int anle_read_tags(const char* path, anle_tag_callback fn, void* user) {
    if (!path) return -1;
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    fclose(f);
    avtags::Tags t;
    if (!avtags::readFileTags(path, "ANIX", "ANED", "ANMD", t)) return 0;
    int n = 0;
    for (auto& x : t.text) {
        anle_tag g{};
        g.kind = 1;
        g.key = x.key.c_str();
        g.value = x.value.c_str();
        if (fn) fn(user, &g);
        n++;
    }
    for (auto& pic : t.pictures) {
        anle_tag g{};
        g.kind = 2;
        g.picture_type = pic.type;
        g.mime = pic.mime.c_str();
        g.description = pic.description.c_str();
        g.data = pic.data.data();
        g.size = pic.data.size();
        if (fn) fn(user, &g);
        n++;
    }
    return n;
}
