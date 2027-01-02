#include "decoder.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dirent.h>

namespace ancle {

static std::string hex(const std::array<uint8_t, 16>& h) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (auto x : h) { s.push_back(d[x >> 4]); s.push_back(d[x & 15]); }
    return s;
}

std::shared_ptr<const TokenModel> findTokenModel(const std::array<uint8_t, 16>& hash, const std::string& modelPath,
                                                 std::string* searched) {
    std::vector<std::string> dirs;
    auto tryFile = [&](const std::string& f) -> std::shared_ptr<const TokenModel> {
        auto m = std::make_shared<TokenModel>();
        if (m->load(f) && m->hash() == hash) return m;
        return nullptr;
    };
    auto tryDir = [&](const std::string& d) -> std::shared_ptr<const TokenModel> {
        if (searched) *searched += d + "; ";
        DIR* dir = opendir(d.c_str());
        if (!dir) return nullptr;
        std::shared_ptr<const TokenModel> found;
        while (dirent* e = readdir(dir)) {
            std::string n = e->d_name;
            if (n.size() > 5 && n.substr(n.size() - 5) == ".anlm") {
                found = tryFile(d + "/" + n);
                if (found) break;
            }
        }
        closedir(dir);
        return found;
    };
    if (!modelPath.empty()) {
        if (auto m = tryFile(modelPath)) return m;
        if (auto m = tryDir(modelPath)) return m;
    }
    if (const char* env = getenv("ANCLE_MODEL_PATH")) {
        std::string s = env;
        size_t st = 0;
        while (st <= s.size()) {
            size_t e = s.find(':', st);
            std::string part = s.substr(st, e == std::string::npos ? std::string::npos : e - st);
            if (!part.empty()) {
                if (auto m = tryFile(part)) return m;
                if (auto m = tryDir(part)) return m;
            }
            if (e == std::string::npos) break;
            st = e + 1;
        }
    }
    if (const char* home = getenv("HOME")) {
        if (auto m = tryDir(std::string(home) + "/.local/share/ancle/models")) return m;
    }
    if (auto m = tryDir("/usr/local/share/ancle/models")) return m;
    if (auto m = tryDir("/usr/share/ancle/models")) return m;
    if (searched) *searched += "built-in";
    auto d = defaultTokenModel();
    if (d && d->hash() == hash) return d;
    return nullptr;
}

Decoder::Decoder(const StreamHeader& h, const std::string& modelPath) : hdr_(h) {
    map_ = ElementMap::make(h.channels, h.channel_mask, (h.profile & kProfileAmbisonic) != 0);
    if (h.entropy_mode != EM_ACM) {
        std::string searched;
        lm_ = findTokenModel(h.model_hash, modelPath, &searched);
        if (!lm_)
            throw std::runtime_error("this ANCLE stream needs token model '" + h.model_id + "' (hash " +
                                     hex(h.model_hash) + "), which is not installed. Searched: " + searched);
        modelInfo_ = lm_->name() + " " + hex(lm_->hash());
    } else {
        modelInfo_ = "none (adaptive context model)";
    }
    cc_.lm = lm_.get();
    cc_.mode = h.entropy_mode;
    est_.resize(map_.elems.size());
    ola_.assign(h.channels, std::vector<float>(kFrame, 0.f));
    frameOut_.assign(h.channels, std::vector<float>(kFrame, 0.f));
    spec_.assign(h.channels, std::vector<float>(kFrame, 0.f));
    discard_ = h.pre_skip;
}

void Decoder::resetForSeek(int64_t keyframeIndex, int64_t discardSamples) {
    for (auto& s : est_) s.reset();
    for (auto& o : ola_) std::fill(o.begin(), o.end(), 0.f);
    frame_ = keyframeIndex;
    // The first frame after a seek has no overlap partner: drop its output.
    discard_ = kFrame + discardSamples;
    needKey_ = true;
}

void Decoder::beginSegment(int64_t keyframeIndex, bool deferSynth) {
    for (auto& s : est_) s.reset();
    for (auto& o : ola_) std::fill(o.begin(), o.end(), 0.f);
    frame_ = keyframeIndex;
    discard_ = 0;
    needKey_ = true;
    segment_ = true;
    defer_ = deferSynth;
    segFirst_ = true;
    deferredSpec.clear();
    deferredWin.clear();
}

void Decoder::synth(int ch, int win, const float* spec, float* outFrame) {
    if (defer_) {
        deferredSpec.insert(deferredSpec.end(), spec, spec + kFrame);
        deferredWin.push_back((uint8_t)win);
        return;
    }
    const Windows& W = windows();
    float y[kLongN];
    if (win != WIN_SHORT) {
        float w[kLongN];
        W.longType(win, w);
        mdctLong_.inverse(spec, y);
        for (int n = 0; n < kLongN; n++) y[n] *= w[n];
    } else {
        for (int n = 0; n < kLongN; n++) y[n] = 0.f;
        float t[2 * kShortLen];
        for (int j = 0; j < kNumShort; j++) {
            mdctShort_.inverse(spec + j * kShortLen, t);
            float* d = y + 448 + kShortLen * j;
            for (int n = 0; n < 2 * kShortLen; n++) d[n] += t[n] * W.shortw[n];
        }
    }
    float* o = ola_[ch].data();
    if (segFirst_) {
        for (int n = 0; n < kFrame; n++) { outFrame[n] = y[n]; o[n] = y[kFrame + n]; }
        return;
    }
    for (int n = 0; n < kFrame; n++) {
        outFrame[n] = o[n] + y[n];
        o[n] = y[kFrame + n];
    }
}

void Decoder::reconstruct(ElementFrame& ef, int e, int layers) {
    const auto& chs = map_.elems[e];
    const auto& p43 = pow43();
    for (size_t i = 0; i < chs.size(); i++) {
        ChannelFrame& cf = ef.ch[i];
        float* spec = spec_[chs[i]].data();
        std::fill(spec, spec + kFrame, 0.f);
        bool isShort = cf.win == WIN_SHORT;
        const BandLayout& bl = isShort ? shortBands() : longBands();
        int nwin = isShort ? kNumShort : 1;
        for (int j = 0; j < nwin; j++) {
            float* s = spec + (isShort ? j * kShortLen : 0);
            const int16_t* q = cf.q + (isShort ? j * kShortLen : 0);
            for (int b = 0; b < cf.max_band; b++) {
                int lo = bl.edges[b], hi = bl.edges[b + 1];
                if (cf.band_type[j][b] == BT_CODED) {
                    double step = stepOf(cf.sf[j][b]);
                    bool fill = layers <= 1 && cf.nf_inband > 0 &&
                                lo * (double)hdr_.sample_rate / (2.0 * (isShort ? kShortLen : kFrame)) >= kInbandNoiseStartHz;
                    float fillAmp = (float)(step * cf.nf_inband * 0.0625 * 1.7320508);
                    for (int k = lo; k < hi; k++) {
                        int a = std::abs(q[k]);
                        if (layers <= 1) {
                            float v = (float)(p43[a] * step);
                            s[k] = q[k] < 0 ? -v : v;
                            if (a == 0 && fill) s[k] = fillAmp * rng_.next();
                        } else {
                            int idx = (isShort ? j * kShortLen : 0) + k;
                            double l, h;
                            if (a == 0) { l = -0.5 * step; h = 0.5 * step; }
                            else { l = std::pow(a - 0.4054, 4.0 / 3.0) * step; h = std::pow(a + 0.5946, 4.0 / 3.0) * step; }
                            for (int L = 1; L < layers; L++) {
                                double third = (h - l) / 3.0;
                                l += (cf.ref[L - 1][idx] + 1) * third;
                                h = l + third;
                            }
                            double v = 0.5 * (l + h);
                            s[k] = (float)(q[k] < 0 ? -v : v);
                        }
                    }
                } else if (cf.band_type[j][b] == BT_NOISE) {
                    float r = (float)(stepOf(cf.sf[j][b]) * 1.7320508);
                    for (int k = lo; k < hi; k++) s[k] = r * rng_.next();
                }
            }
        }
    }
    if (ef.pair && ef.ms_mode) {
        float* l = spec_[chs[0]].data();
        float* r = spec_[chs[1]].data();
        bool isShort = ef.win == WIN_SHORT;
        const BandLayout& bl = isShort ? shortBands() : longBands();
        int nwin = isShort ? kNumShort : 1;
        for (int b = 0; b < bl.nbands; b++) {
            if (!ef.ms_flag[b]) continue;
            for (int j = 0; j < nwin; j++) {
                int off = isShort ? j * kShortLen : 0;
                for (int k = bl.edges[b]; k < bl.edges[b + 1]; k++) {
                    float m = l[off + k], s = r[off + k];
                    l[off + k] = m + s;
                    r[off + k] = m - s;
                }
            }
        }
    }
    for (size_t i = 0; i < chs.size(); i++) synth(chs[i], ef.win, spec_[chs[i]].data(), frameOut_[chs[i]].data());
}

void Decoder::emit(std::vector<float>& out, bool last, int endTrim) {
    int C = hdr_.channels;
    if (segment_) {
        segFirst_ = false;
        if (!defer_)
            for (int i = 0; i < kFrame; i++)
                for (int c = 0; c < C; c++) out.push_back(frameOut_[c][i]);
        frame_++;
        return;
    }
    int n = kFrame;
    if (last) n -= std::min(endTrim, kFrame);
    if (hdr_.total_samples > 0) {
        // Never emit past the end of the stream, even if the last packet was lost or damaged.
        int64_t left = (int64_t)hdr_.total_samples + hdr_.pre_skip - frame_ * (int64_t)kFrame;
        if (left < n) n = (int)std::max<int64_t>(0, left);
    }
    int start = 0;
    if (discard_ > 0) {
        int d = (int)std::min<int64_t>(discard_, n);
        start = d;
        discard_ -= d;
    }
    for (int i = start; i < n; i++)
        for (int c = 0; c < C; c++) out.push_back(frameOut_[c][i]);
    frame_++;
}

void Decoder::lost(std::vector<float>& out) {
    // Concealment: fade out the overlap tail, then silence until the next keyframe.
    for (int c = 0; c < hdr_.channels; c++) {
        for (int n = 0; n < kFrame; n++) {
            float g = fade_ * (1.0f - (float)n / kFrame);
            frameOut_[c][n] = ola_[c][n] * g;
            ola_[c][n] = 0.f;
        }
    }
    fade_ = 0.f;
    needKey_ = true;
    emit(out, false, 0);
}

PacketStatus Decoder::decodeFrame(int64_t frameIndex, const uint8_t* data, size_t size, std::vector<float>& out,
                                  int maxLayers, bool pageOk) {
    if (frameIndex < frame_) return PacketStatus::Skipped;  // already played (duplicate or stale)
    int64_t gap = frameIndex - frame_;
    // Bound the concealment so a damaged index can never produce unbounded output.
    int64_t limit = 1 << 16;
    if (hdr_.total_samples > 0)
        limit = std::min<int64_t>(limit, ((int64_t)hdr_.total_samples + hdr_.pre_skip) / kFrame + 1 - frame_);
    bool concealed = gap > 0;
    for (int64_t i = 0; i < std::min(gap, std::max<int64_t>(limit, 0)); i++) lost(out);
    frame_ = frameIndex;
    if (!pageOk) { lost(out); return PacketStatus::Concealed; }
    PacketStatus s = decode(data, size, out, maxLayers);
    return concealed && s == PacketStatus::Ok ? PacketStatus::Concealed : s;
}

PacketStatus Decoder::decode(const uint8_t* data, size_t size, std::vector<float>& out, int maxLayers) {
    PacketInfo info;
    if (!parsePacket(data, size, info)) { lost(out); return PacketStatus::Concealed; }
    if (needKey_ && !info.keyframe) { lost(out); return PacketStatus::Skipped; }
    if (info.keyframe) {
        for (auto& s : est_) s.reset();
        // Noise filling is reseeded at every keyframe so a seek reproduces the linear decode.
        rng_.s = 0x12345678u ^ (uint32_t)((uint64_t)frame_ * 2654435761u);
    }
    int layers = info.layers;
    if (maxLayers > 0 && maxLayers < layers) layers = maxLayers;
    std::vector<ElementFrame> ef(map_.elems.size());
    for (size_t e = 0; e < ef.size(); e++) ef[e].pair = map_.elems[e].size() == 2;
    try {
        {
            RangeDecoder rd(info.layer_data[0], info.layer_size[0]);
            DecIO io{rd};
            for (size_t e = 0; e < ef.size(); e++) codeElement(io, ef[e], est_[e], cc_, nullptr);
            if (rd.overrun() > 5) throw DecodeError("base layer truncated");
        }
        for (int l = 1; l < layers; l++) {
            RangeDecoder rd(info.layer_data[l], info.layer_size[l]);
            DecIO io{rd};
            for (size_t e = 0; e < ef.size(); e++) codeRefinement(io, ef[e], est_[e], l);
            if (rd.overrun() > 5) throw DecodeError("enhancement layer truncated");
        }
    } catch (const DecodeError&) {
        lost(out);
        return PacketStatus::Concealed;
    }
    needKey_ = false;
    fade_ = 1.f;
    lastLayers_ = layers;
    for (size_t e = 0; e < ef.size(); e++) reconstruct(ef[e], (int)e, layers);
    emit(out, info.last, info.end_trim);
    return PacketStatus::Ok;
}

}  // namespace ancle
