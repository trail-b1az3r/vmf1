#include <algorithm>
#include <cstring>
#include <exception>
#include <memory>

#include "ancle/ancle.h"
#include "anclfile.h"
#include "decoder.h"
#include "paralleldecode.h"
#include "synth.h"
#include "encoder.h"
#include "wav.h"
#include "tags.h"
#include "ffpipe.h"
#include "anclfile.h"

using namespace ancle;

static void setErr(char* err, size_t len, const std::string& m) {
    if (err && len) {
        size_t n = std::min(len - 1, m.size());
        memcpy(err, m.data(), n);
        err[n] = 0;
    }
}

struct ancle_encoder { std::unique_ptr<Encoder> e; EncodedPacket peek; bool hasPeek = false; };
struct ancle_decoder { std::unique_ptr<Decoder> d; std::vector<float> buf; };

const char* ancle_version(void) { return ANCLE_VERSION_STRING; }

void ancle_encoder_config_default(ancle_encoder_config* c) {
    EncoderConfig d;
    memset(c, 0, sizeof(*c));
    c->sample_rate = d.sample_rate;
    c->channels = d.channels;
    c->bitrate_mode = d.bitrate_mode;
    c->quality = d.quality;
    c->entropy_mode = d.entropy_mode;
    c->layers = d.layers;
    c->keyframe_interval = d.keyframe_interval;
    c->complexity = d.complexity;
    c->allow_short_blocks = 1;
    c->allow_mid_side = 1;
    c->studio_from_hz = d.studio_from_hz;
    c->studio_err = d.studio_err;
    c->studio_err_high = d.studio_err_high;
}

static EncoderConfig toCfg(const ancle_encoder_config* c) {
    EncoderConfig e;
    e.sample_rate = c->sample_rate;
    e.channels = c->channels;
    e.channel_mask = c->channel_mask;
    e.bitrate_mode = c->bitrate_mode;
    e.quality = c->quality;
    e.bitrate = c->bitrate;
    e.entropy_mode = c->entropy_mode;
    e.model_path = c->model_path ? c->model_path : "";
    e.layers = c->layers;
    e.keyframe_interval = c->keyframe_interval;
    e.complexity = c->complexity;
    e.lowpass_hz = c->lowpass_hz;
    e.allow_short = c->allow_short_blocks != 0;
    e.allow_ms = c->allow_mid_side != 0;
    e.denoise = c->denoise;
    e.studio = c->studio != 0;
    if (e.studio) {
        e.studio_from_hz = c->studio_from_hz;
        e.studio_err = c->studio_err;
        e.studio_err_high = c->studio_err_high;
    }
    return e;
}

ancle_encoder* ancle_encoder_create(const ancle_encoder_config* cfg, char* err, size_t errlen) {
    try {
        auto* e = new ancle_encoder;
        e->e = std::make_unique<Encoder>(toCfg(cfg));
        if (!e->e->warning().empty()) setErr(err, errlen, e->e->warning());
        return e;
    } catch (const std::exception& ex) {
        setErr(err, errlen, ex.what());
        return nullptr;
    }
}
void ancle_encoder_destroy(ancle_encoder* e) { delete e; }
size_t ancle_encoder_header(ancle_encoder* e, uint8_t* buf, size_t cap) {
    auto h = e->e->header().serialize();
    if (h.size() <= cap) memcpy(buf, h.data(), h.size());
    return h.size();
}
void ancle_encoder_set_total_samples(ancle_encoder* e, uint64_t t) { e->e->setTotalSamples(t); }
int ancle_encoder_push(ancle_encoder* e, const float* pcm, size_t frames) {
    try { e->e->push(pcm, frames); return 0; } catch (...) { return -1; }
}
int ancle_encoder_flush(ancle_encoder* e) {
    try { e->e->flush(); return 0; } catch (...) { return -1; }
}

size_t ancle_encoder_pop(ancle_encoder* e, uint8_t* buf, size_t cap, int64_t* idx, int* key) {
    if (!e->hasPeek) {
        if (!e->e->pop(e->peek)) return 0;
        e->hasPeek = true;
    }
    size_t n = e->peek.data.size();
    if (n > cap) return n;
    memcpy(buf, e->peek.data.data(), n);
    if (idx) *idx = e->peek.frame_index;
    if (key) *key = e->peek.keyframe;
    e->hasPeek = false;
    return n;
}

ancle_decoder* ancle_decoder_create(const uint8_t* header, size_t size, const char* model, char* err, size_t errlen) {
    StreamHeader h;
    std::string e;
    if (!StreamHeader::parse(header, size, h, nullptr, &e)) { setErr(err, errlen, e); return nullptr; }
    try {
        auto* d = new ancle_decoder;
        d->d = std::make_unique<Decoder>(h, model ? model : "");
        return d;
    } catch (const std::exception& ex) {
        setErr(err, errlen, ex.what());
        return nullptr;
    }
}
void ancle_decoder_destroy(ancle_decoder* d) { delete d; }
int ancle_decoder_info(const ancle_decoder* d, ancle_stream_info* i) {
    const auto& h = d->d->header();
    memset(i, 0, sizeof(*i));
    i->sample_rate = h.sample_rate;
    i->channels = h.channels;
    i->channel_mask = h.channel_mask;
    i->pre_skip = h.pre_skip;
    i->total_samples = h.total_samples;
    i->entropy_mode = h.entropy_mode;
    i->layers = h.num_layers;
    i->keyframe_interval = h.keyframe_interval;
    i->bitrate_mode = h.bitrate_mode;
    i->nominal_bitrate = h.nominal_bitrate;
    strncpy(i->model_id, h.model_id.c_str(), sizeof(i->model_id) - 1);
    return 0;
}
int ancle_decoder_decode(ancle_decoder* d, const uint8_t* pkt, size_t size, float* out, int maxLayers, int* status) {
    d->buf.clear();
    PacketStatus s;
    try { s = d->d->decode(pkt, size, d->buf, maxLayers); } catch (...) { return -1; }
    if (status) *status = s == PacketStatus::Ok ? 0 : (s == PacketStatus::Concealed ? 1 : 2);
    memcpy(out, d->buf.data(), d->buf.size() * sizeof(float));
    return (int)(d->buf.size() / d->d->header().channels);
}
int ancle_decoder_decode_at(ancle_decoder* d, int64_t idx, const uint8_t* pkt, size_t size, int corrupt, float* out,
                            int maxGap, int maxLayers, int* status) {
    d->buf.clear();
    PacketStatus s;
    try {
        // Clamp the concealed gap to what the caller's buffer holds.
        int64_t next = d->d->framesDecoded();
        if (maxGap < 0) maxGap = 0;
        if (idx - next > maxGap) d->d->resetForSeek(idx, 0);
        s = d->d->decodeFrame(idx, pkt, size, d->buf, maxLayers, corrupt == 0);
    } catch (...) { return -1; }
    if (status) *status = s == PacketStatus::Ok ? 0 : (s == PacketStatus::Concealed ? 1 : 2);
    memcpy(out, d->buf.data(), d->buf.size() * sizeof(float));
    return (int)(d->buf.size() / d->d->header().channels);
}
void ancle_decoder_seek_reset(ancle_decoder* d, int64_t k, int64_t discard) { d->d->resetForSeek(k, discard); }

int ancle_encode_wav_file(const char* in, const char* out, const ancle_encoder_config* cfg, char* err, size_t errlen) {
    WavData w;
    std::string e;
    if (!readWav(in, w, &e)) { setErr(err, errlen, e); return -1; }
    try {
        EncoderConfig c = toCfg(cfg);
        c.sample_rate = w.sample_rate;
        c.channels = w.channels;
        if (!c.channel_mask) c.channel_mask = w.channel_mask;
        Encoder enc(c);
        uint64_t frames = w.samples.size() / w.channels;
        enc.setTotalSamples(frames);
        AnclWriter wr;
        if (!wr.open(out, enc.header(), &e)) { setErr(err, errlen, e); return -1; }
        const size_t chunk = 4096;
        EncodedPacket p;
        for (size_t i = 0; i < frames; i += chunk) {
            size_t n = std::min<size_t>(chunk, frames - i);
            enc.push(w.samples.data() + i * w.channels, n);
            while (enc.pop(p)) wr.write(p.data, p.frame_index, p.keyframe);
        }
        enc.flush();
        while (enc.pop(p)) wr.write(p.data, p.frame_index, p.keyframe);
        if (!wr.close(frames, &e)) { setErr(err, errlen, e); return -1; }
    } catch (const std::exception& ex) {
        setErr(err, errlen, ex.what());
        return -1;
    }
    return 0;
}

int ancle_decode_file_to_wav_ex(const char* in, const char* out, int maxLayers, int bits, int threads, int gpu,
                                char* err, size_t errlen) {
    AnclReader r;
    std::string e;
    if (!r.open(in, &e)) { setErr(err, errlen, e); return -1; }
    try {
        const StreamHeader& H = r.header();
        std::vector<AnclPacket> all;
        AnclPacket p;
        while (r.next(p)) all.push_back(std::move(p));
        std::unique_ptr<SynthBackend> synth;
        if (gpu >= -1) synth = makeVulkanSynth(gpu, nullptr);
        ParallelOptions po;
        po.threads = threads;
        po.maxLayers = maxLayers;
        po.synth = synth.get();
        WavData w;
        w.sample_rate = H.sample_rate;
        w.channels = H.channels;
        w.channel_mask = H.channel_mask;
        if (H.total_samples) w.samples.reserve((size_t)H.total_samples * H.channels);
        if (!decodeParallel(H, all, po, [&](const float* pcm, size_t n) { w.samples.insert(w.samples.end(), pcm, pcm + n * H.channels); },
                            nullptr, &e)) {
            setErr(err, errlen, e);
            return -1;
        }
        if (!writeWav(out, w, bits ? bits : 16, &e, avtags::wavInfo(r.tags()))) { setErr(err, errlen, e); return -1; }
    } catch (const std::exception& ex) {
        setErr(err, errlen, ex.what());
        return -1;
    }
    return 0;
}

int ancle_decode_file_to_wav(const char* in, const char* out, int maxLayers, int bits, char* err, size_t errlen) {
    return ancle_decode_file_to_wav_ex(in, out, maxLayers, bits, 0, -2, err, errlen);
}

const char* ancle_cpu_kernel(void) { return cpuKernelName(cpuKernels().kind); }

size_t ancle_list_gpus(char* buf, size_t cap) {
    std::string s = listVulkanDevices();
    if (buf && cap) {
        size_t n = std::min(cap - 1, s.size());
        memcpy(buf, s.data(), n);
        buf[n] = 0;
    }
    return s.size();
}

struct ancle_extractor : TokenSink {
    std::unique_ptr<Encoder> e;
    std::vector<uint8_t> feat, sym;
    std::vector<int32_t> acm;
    void token(const uint8_t* f, int a, int s) override {
        feat.insert(feat.end(), f, f + kNumFeatures);
        acm.push_back(a);
        sym.push_back((uint8_t)s);
    }
};

ancle_extractor* ancle_extractor_create(uint32_t sr, int ch, float q) {
    try {
        auto* x = new ancle_extractor;
        EncoderConfig c;
        c.sample_rate = sr;
        c.channels = ch;
        c.quality = q;
        c.entropy_mode = EM_ACM;
        x->e = std::make_unique<Encoder>(c);
        x->e->setTokenSink(x);
        return x;
    } catch (...) {
        return nullptr;
    }
}
void ancle_extractor_push(ancle_extractor* x, const float* pcm, size_t n) {
    x->e->push(pcm, n);
    EncodedPacket p;
    while (x->e->pop(p)) {}
}
void ancle_extractor_flush(ancle_extractor* x) {
    x->e->flush();
    EncodedPacket p;
    while (x->e->pop(p)) {}
}
size_t ancle_extractor_count(const ancle_extractor* x) { return x->sym.size(); }
void ancle_extractor_take(ancle_extractor* x, uint8_t* f, int32_t* a, uint8_t* s) {
    memcpy(f, x->feat.data(), x->feat.size());
    memcpy(a, x->acm.data(), x->acm.size() * 4);
    memcpy(s, x->sym.data(), x->sym.size());
    x->feat.clear(); x->acm.clear(); x->sym.clear();
}
void ancle_extractor_destroy(ancle_extractor* x) { delete x; }

int ancle_model_predict(const char* path, const uint8_t* feat, size_t count, uint16_t* freq) {
    TokenModel m;
    if (!m.load(path)) return -1;
    for (size_t i = 0; i < count; i++) m.predict(feat + i * kNumFeatures, freq + i * kAlphabet);
    return 0;
}

extern "C" int ancle_read_tags(const char* path, ancle_tag_callback fn, void* user) {
    if (!path) return -1;
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    fclose(f);
    avtags::Tags t;
    if (!avtags::readFileTags(path, "AnIx", "AnEd", "AnMd", t)) return 0;
    int n = 0;
    for (auto& x : t.text) {
        ancle_tag g{};
        g.kind = 1;
        g.key = x.key.c_str();
        g.value = x.value.c_str();
        if (fn) fn(user, &g);
        n++;
    }
    for (auto& pic : t.pictures) {
        ancle_tag g{};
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

extern "C" int ancle_copy_tags(const char* ancl, const char* source, char* err, size_t errlen) {
    if (!ancl || !source) return -1;
    avtags::Tags t;
    if (!ancle::FfmpegPipe::probeTags(source, t)) { setErr(err, errlen, "cannot read tags (is ffprobe installed?)"); return -1; }
    std::string e;
    if (!ancle::rewriteAnclTags(ancl, t, &e)) { setErr(err, errlen, e); return -1; }
    return (int)(t.text.size() + t.pictures.size());
}
