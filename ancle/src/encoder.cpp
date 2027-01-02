// ANCLE encoder: transient detection, MDCT analysis, psychoacoustic model, perceptual
// quantization, stereo decision, rate control and entropy coding.
#include "encoder.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>

namespace ancle {

const Windows& windows() {
    static const Windows w;
    return w;
}

const std::vector<float>& pow43() {
    static const std::vector<float> t = [] {
        std::vector<float> v(kQMax + 1);
        for (int i = 0; i <= kQMax; i++) v[i] = (float)std::pow((double)i, 4.0 / 3.0);
        return v;
    }();
    return t;
}

static double tune(const char* n, double d) {
    const char* v = getenv(n);
    return v ? atof(v) : d;
}

static double bark(double f) { return 13.0 * std::atan(0.00076 * f) + 3.5 * std::atan((f / 7500.0) * (f / 7500.0)); }

static double terhardtDb(double f) {
    f = std::max(f, 20.0) / 1000.0;
    return 3.64 * std::pow(f, -0.8) - 6.5 * std::exp(-0.6 * (f - 3.3) * (f - 3.3)) + 1e-3 * f * f * f * f;
}

static double athDb(double f) {
    double a = terhardtDb(f);
    // v1.1: Terhardt's formula climbs by about 18 dB per kHz above 16 kHz and, with full scale at
    // 96 dB SPL, put everything above about 17 kHz under the threshold of hearing, so v1.0 dropped
    // the top octave's last part whatever the bitrate. Above the knee the rise is limited.
    static const double knee = tune("ANCLE_ATHK", 14000.0), slope = tune("ANCLE_ATHS", 6.0);
    if (slope > 0 && f > knee) a = std::min(a, terhardtDb(knee) + slope * (f - knee) / 1000.0);
    return std::min(a, 96.0);
}

// Quality (0..10) to allowed-noise offset in dB relative to the masking threshold.
static float qualityToOffset(float q) { return 9.0f - 2.0f * q; }

static float autoLowpass(const EncoderConfig& c) {
    double perCh;
    if (c.bitrate_mode == 0) {
        float q = c.quality;
        if (q >= 8) return 20000.f;
        if (q >= 6) return 18000.f;
        if (q >= 4) return 16500.f;
        if (q >= 2) return 14500.f;
        return 12000.f;
    }
    perCh = (double)c.bitrate / std::max(1, c.channels);
    if (perCh >= 80000) return 20000.f;
    if (perCh >= 56000) return 18000.f;
    if (perCh >= 40000) return 16500.f;
    if (perCh >= 28000) return 14500.f;
    if (perCh >= 20000) return 12000.f;
    return 9000.f;
}

Encoder::Encoder(const EncoderConfig& cfg) : cfg_(cfg) {
    if (cfg_.channels < 1 || cfg_.channels > kMaxChannels) throw std::invalid_argument("unsupported channel count");
    if (cfg_.sample_rate < 8000 || cfg_.sample_rate > 384000) throw std::invalid_argument("unsupported sample rate");
    cfg_.layers = std::max(1, std::min(kMaxLayers, cfg_.layers));
    if (cfg_.keyframe_interval < 1) cfg_.keyframe_interval = 1;
    if (cfg_.keyframe_interval > 65535) cfg_.keyframe_interval = 65535;
    if (cfg_.ambisonic) {
        int order = (int)std::lround(std::sqrt((double)cfg_.channels)) - 1;
        if ((order + 1) * (order + 1) != cfg_.channels)
            throw std::invalid_argument("ambisonic input needs 4, 9 or 16 channels (1st, 2nd or 3rd order)");
        cfg_.profile |= kProfileAmbisonic;
        cfg_.channel_mask = 0;
    }
    if (cfg_.studio) {
        // ANCLS: the error bound is measured against the input, so nothing may change the sound
        // on purpose, and nothing above the bound's start may be left out or replaced by noise.
        if (cfg_.denoise > 0.f) throw std::invalid_argument("noise reduction changes the sound; ANCLS (studio) cannot use it");
        if (!(cfg_.studio_err > 0.f) || !(cfg_.studio_err_high > 0.f)) throw std::invalid_argument("ANCLS error bound must be above 0");
        cfg_.profile |= kProfileStudio;
        cfg_.lowpass_hz = cfg_.sample_rate * 0.5f;
        cfg_.hf_noise_hz = -1.f;
    }
    map_ = ElementMap::make(cfg_.channels, cfg_.channel_mask, cfg_.ambisonic);
    if (cfg_.entropy_mode != EM_ACM) {
        if (!cfg_.model_path.empty()) {
            auto m = std::make_shared<TokenModel>();
            if (!m->load(cfg_.model_path)) throw std::invalid_argument("cannot load token model: " + cfg_.model_path);
            lm_ = m;
        } else {
            lm_ = defaultTokenModel();
        }
        if (!lm_) {
            warning_ = "no ANCLE-LM model available; using the adaptive context model (ACM) only";
            cfg_.entropy_mode = EM_ACM;
        }
    }
    cc_.lm = lm_.get();
    cc_.mode = cfg_.entropy_mode;
    hdr_.sample_rate = cfg_.sample_rate;
    hdr_.channels = (uint8_t)cfg_.channels;
    hdr_.channel_mask = cfg_.channel_mask;
    hdr_.entropy_mode = (uint8_t)cfg_.entropy_mode;
    if (lm_) { hdr_.model_id = lm_->name(); hdr_.model_hash = lm_->hash(); }
    hdr_.profile = (uint8_t)cfg_.profile;
    hdr_.version = (cfg_.channels > 8 || cfg_.ambisonic) ? 2 : 1;
    hdr_.bitrate_mode = (uint8_t)cfg_.bitrate_mode;
    hdr_.nominal_bitrate = cfg_.bitrate;
    hdr_.num_layers = (uint8_t)cfg_.layers;
    hdr_.keyframe_interval = (uint16_t)cfg_.keyframe_interval;
    est_.resize(map_.elems.size());
    prevRightShort_.assign(map_.elems.size(), 0);
    in_.assign(cfg_.channels, std::vector<float>(kFrame, 0.f));  // x[-1024..0) = 0
    hpEnergy_.assign(cfg_.channels, std::vector<double>());
    hpPrev_.assign(cfg_.channels, 0.f);
    prevThr_.assign(cfg_.channels, std::vector<double>(kMaxBands, 0.0));

    float lp = cfg_.lowpass_hz > 0 ? cfg_.lowpass_hz : autoLowpass(cfg_);
    lp = std::min<float>(lp, cfg_.sample_rate * 0.5f);
    auto bandsBelow = [&](const BandLayout& bl, int nbins) {
        int n = 0;
        for (int b = 0; b < bl.nbands; b++) {
            double f = (double)bl.edges[b] * cfg_.sample_rate / (2.0 * nbins);
            if (f < lp) n = b + 1;
        }
        return n;
    };
    maxBandLong_ = bandsBelow(longBands(), kFrame);
    maxBandShort_ = bandsBelow(shortBands(), kShortLen);
    {
        float top = cfg_.hf_noise_hz == 0.f ? (float)tune("ANCLE_HFTOP", 20000.0) : cfg_.hf_noise_hz;
        top = std::min<float>(top, cfg_.sample_rate * 0.5f);
        float saved = lp;
        lp = top;
        hfBandLong_ = top > saved ? std::max(maxBandLong_, bandsBelow(longBands(), kFrame)) : maxBandLong_;
        hfBandShort_ = top > saved ? std::max(maxBandShort_, bandsBelow(shortBands(), kShortLen)) : maxBandShort_;
        lp = saved;
    }
    if (cfg_.bitrate_mode == 0) {
        offset_db_ = qualityToOffset(cfg_.quality);
    } else {
        if (cfg_.bitrate < 6000) throw std::invalid_argument("bitrate too low");
        // Rough starting point; the rate controller adapts it.
        double perCh = (double)cfg_.bitrate / cfg_.channels;
        offset_db_ = (float)(8.0 - 10.0 * std::log2(perCh / 32000.0));
    }
}

void Encoder::push(const float* x, size_t frames) {
    int C = cfg_.channels;
    for (int c = 0; c < C; c++) {
        auto& v = in_[c];
        size_t old = v.size();
        v.resize(old + frames);
        for (size_t i = 0; i < frames; i++) v[old + i] = x[i * C + c];
    }
    pushed_ += (int64_t)frames;
    // High-pass block energies for transient detection (blocks of 128 input samples from x[0]).
    for (int c = 0; c < C; c++) {
        auto& v = in_[c];
        auto& e = hpEnergy_[c];
        // index into v of x[n] is n - (base_-1)*1024; complete blocks only
        int64_t vOrigin = (base_ - 1) * kFrame;  // x index of v[0]
        int64_t nextBlock = (int64_t)e.size();
        while ((nextBlock + 1) * 128 <= pushed_) {
            double s = 0;
            for (int i = 0; i < 128; i++) {
                int64_t n = nextBlock * 128 + i;
                float cur = v[(size_t)(n - vOrigin)];
                float d = cur - hpPrev_[c];
                hpPrev_[c] = cur;
                s += (double)d * d;
            }
            e.push_back(s);
            nextBlock++;
        }
    }
    while (pushed_ >= (base_ + 2) * kFrame) encodeFrame(false);
}

void Encoder::flush() {
    if (flushed_) return;
    flushed_ = true;
    int64_t total = pushed_;
    if (hdr_.total_samples == 0) hdr_.total_samples = (uint64_t)total;
    int64_t lastFrame = (total + kFrame - 1) / kFrame;  // frame whose output completes x[total-1]
    // Pad with zeros to cover lookahead of the last frame.
    std::vector<float> zeros((size_t)kFrame * cfg_.channels, 0.f);
    while (pushed_ < (lastFrame + 2) * kFrame) {
        int64_t n = std::min<int64_t>(kFrame, (lastFrame + 2) * kFrame - pushed_);
        int64_t saved = pushed_;
        // push without triggering frames beyond lastFrame
        int C = cfg_.channels;
        for (int c = 0; c < C; c++) in_[c].resize(in_[c].size() + (size_t)n, 0.f);
        pushed_ = saved + n;
        for (int c = 0; c < C; c++) {
            auto& e = hpEnergy_[c];
            while ((int64_t)(e.size() + 1) * 128 <= pushed_) e.push_back(0.0);
        }
    }
    while (base_ <= lastFrame) encodeFrame(base_ == lastFrame);
    if (!out_.empty()) {
        // patch end trim into the final packet
        EncodedPacket& p = out_.back();
        (void)p;
    }
}

bool Encoder::pop(EncodedPacket& p) {
    if (out_.empty()) return false;
    p = std::move(out_.front());
    out_.pop_front();
    return true;
}

bool Encoder::transientAt(int ch, int64_t t) {
    if (t <= 0) return false;
    const auto& e = hpEnergy_[ch];
    int64_t first = 8 * t - 4, last = 8 * t + 3;
    for (int64_t i = first; i <= last; i++) {
        if (i < 8 || i >= (int64_t)e.size()) continue;
        double prev = 0;
        for (int64_t j = i - 8; j < i; j++) prev += e[(size_t)j];
        prev /= 8.0;
        static const double ratio = tune("ANCLE_TR", 12.0);
        if (e[(size_t)i] > 1e-5 * 128 && e[(size_t)i] > ratio * (prev + 1e-9)) return true;
    }
    return false;
}

void Encoder::analyse(int ch, int64_t t, int win, ChanAnalysis& a) {
    const Windows& W = windows();
    const float* blk = in_[ch].data();  // v[0] == x[(t-1)*1024]
    float buf[kLongN];
    if (win != WIN_SHORT) {
        float w[kLongN];
        W.longType(win, w);
        for (int n = 0; n < kLongN; n++) buf[n] = blk[n] * w[n];
        mdctLong_.forward(buf, a.coef);
    } else {
        for (int j = 0; j < kNumShort; j++) {
            const float* s = blk + 448 + kShortLen * j;
            for (int n = 0; n < 2 * kShortLen; n++) buf[n] = s[n] * W.shortw[n];
            mdctShort_.forward(buf, a.coef + j * kShortLen);
        }
    }
}

void Encoder::psy(int ch, int win, ChanAnalysis& a) {
    const bool isShort = win == WIN_SHORT;
    const BandLayout& bl = isShort ? shortBands() : longBands();
    const int nbins = isShort ? kShortLen : kFrame;
    const int nwin = isShort ? kNumShort : 1;
    const double fs = cfg_.sample_rate;
    double z[kMaxBands], fc[kMaxBands];
    for (int b = 0; b < bl.nbands; b++) {
        fc[b] = 0.5 * (bl.edges[b] + bl.edges[b + 1]) * fs / (2.0 * nbins);
        z[b] = bark(fc[b]);
        double amin = 1e9;
        for (int k = bl.edges[b]; k < bl.edges[b + 1]; k++) amin = std::min(amin, athDb((k + 0.5) * fs / (2.0 * nbins)));
        // A full-scale sine has about 512 units of energy in its band (long blocks); short
        // blocks see 1/8 of the energy per window.
        double ref = isShort ? 64.0 : 512.0;
        a.ath[b] = ref * std::pow(10.0, (amin - 96.0) / 10.0);
    }
    for (int j = 0; j < nwin; j++) {
        const float* x = a.coef + (isShort ? j * kShortLen : 0);
        double E[kMaxBands], ton[kMaxBands];
        for (int b = 0; b < bl.nbands; b++) {
            double s = 0, slog = 0;
            int w = bl.edges[b + 1] - bl.edges[b];
            for (int k = bl.edges[b]; k < bl.edges[b + 1]; k++) {
                double p = (double)x[k] * x[k];
                s += p;
                slog += std::log10(p + 1e-12);
            }
            E[b] = s;
            a.energy[j][b] = s;
            double am = s / w + 1e-12;
            double sfm = 10.0 * (slog / w - std::log10(am));  // dB, <= 0
            static const double ta = tune("ANCLE_TA", 4.0), tb = tune("ANCLE_TB", 30.0);  // v1.1: 30 (v1.0: 20)
            ton[b] = std::min(1.0, std::max(0.0, (sfm + ta) / -tb));
        }
        for (int b = 0; b < bl.nbands; b++) {
            double spread = 0;
            for (int m = 0; m < bl.nbands; m++) {
                double d = z[b] - z[m];
                // v1.1: upward spreading 7 dB/Bark (v1.0: 12). Masking spreads further upward at
                // music levels (PEAQ's level-dependent slope is about 8 dB/Bark at 80 dB SPL);
                // 12 asked for too little noise above loud bands and starved other bands of bits.
                static const double su = tune("ANCLE_SU", 7.0), sd = tune("ANCLE_SD", 27.0);
                double db = d >= 0 ? -su * d : sd * d;
                if (db < -60) continue;
                spread += E[m] * std::pow(10.0, db / 10.0);
            }
            static const double to = tune("ANCLE_TO", 8.0), no = tune("ANCLE_NO", 14.0);
            double off = ton[b] * (to + z[b]) + (1.0 - ton[b]) * no;
            static const double tilt = tune("ANCLE_TILT", 1.0), lfb = tune("ANCLE_LFB", 0.0);
            double t = spread * std::pow(10.0, (-off + tilt * (z[b] - 12.0) + (z[b] < 4 ? lfb : 0.0)) / 10.0);
            a.thr[j][b] = t;
        }
        if (!isShort) {
            // pre-echo control: the threshold may not jump up by more than 6 dB per frame
            for (int b = 0; b < bl.nbands; b++) {
                double prev = prevThr_[ch][b];
                static const double pe = tune("ANCLE_PE", 4.0);
                if (prev > 0) a.thr[j][b] = std::min(a.thr[j][b], pe * prev);
                prevThr_[ch][b] = a.thr[j][b];
            }
        }
    }
    if (isShort) for (int b = 0; b < kMaxBands; b++) prevThr_[ch][b] = 0;
    for (int j = 0; j < kNumShort; j++)
        for (int b = 0; b < kMaxBands; b++) a.bound[j][b] = -1.0;
    if (cfg_.studio) {
        // ANCLS error bound. The coded bands overlap, in time and (through the window) in
        // frequency, so the bound starts a guard band below studio_from_hz and the stricter
        // bound reaches a guard band past studio_mid_hz; the targets carry a margin for the
        // decoder's float rounding and for measuring in another transform.
        static const double g1 = tune("ANCLE_SG1", 1500.0), g2 = tune("ANCLE_SG2", 1500.0);
        static const double m1 = tune("ANCLE_SM1", 0.8), m2 = tune("ANCLE_SM2", 1.0);
        // The noise of a band is flat across it (one step size), so the bound is set by the band's
        // quietest part: every group of about 200 Hz keeps its own relative error. Groups under
        // the silence level (default -130 dBFS per group and block, above 24-bit rounding noise
        // and 10 dB under the -120 dBFS that band_error.py treats as silence) hold no sound to
        // keep, such as a resampler's stop band just under Nyquist, and do not count.
        static const double silDb = tune("ANCLE_SSILENCE", -130.0);
        const double ref = isShort ? 64.0 : 512.0;  // energy of a full-scale sine in one block
        const double silence = ref * std::pow(10.0, silDb / 10.0);
        const double binHz = fs / (2.0 * nbins);
        const int gsz = std::max(2, (int)std::lround(200.0 / binHz));
        // The guard is at least 8 bins: short blocks at 96 kHz have 375 Hz bins, and the sine
        // window's side lobes let a noisier neighbour through for several bins.
        const double gd1 = std::max(g1, 8 * binHz), gd2 = std::max(g2, 8 * binHz);
        const double r1 = cfg_.studio_err * m1, r2 = cfg_.studio_err_high * m2;
        for (int b = 0; b < bl.nbands; b++) {
            double flo = bl.edges[b] * binHz, fhi = bl.edges[b + 1] * binHz;
            if (fhi <= cfg_.studio_from_hz - gd1) continue;
            double r = flo < cfg_.studio_mid_hz + gd2 ? r1 : r2;
            int lo = bl.edges[b], hi = bl.edges[b + 1], w = hi - lo;
            for (int j = 0; j < nwin; j++) {
                const float* x = a.coef + (isShort ? j * kShortLen : 0);
                double perBin = 1e300;
                for (int g0 = lo; g0 < hi; g0 += gsz) {
                    int g1e = std::min(hi, g0 + gsz);
                    if (hi - g1e < gsz / 2) g1e = hi;  // fold a short tail into the last group
                    double eg = 0;
                    for (int k = g0; k < g1e; k++) eg += (double)x[k] * x[k];
                    if (eg >= silence * (g1e - g0) / gsz) perBin = std::min(perBin, eg / (g1e - g0));
                    g0 = g1e - gsz;
                }
                if (perBin == 1e300) perBin = silence / gsz;  // the whole band is silent
                a.bound[j][b] = r * r * perBin * w;
            }
        }
    }
}

static int quantizeBand(const float* x, int n, int sf, int16_t* q, double* noise) {
    double step = stepOf(sf), inv = 1.0 / step;
    const auto& p43 = pow43();
    double nz = 0;
    int nonzero = 0;
    for (int k = 0; k < n; k++) {
        double ax = std::fabs(x[k]);
        int a = (int)std::floor(std::pow(ax * inv, 0.75) + 0.4054);
        if (a > kQMax) a = kQMax;
        q[k] = (int16_t)(x[k] < 0 ? -a : a);
        double r = p43[a] * step;
        nz += (ax - r) * (ax - r);
        nonzero += a != 0;
    }
    *noise = nz;
    return nonzero;
}

void Encoder::quantizeChannel(ChannelFrame& cf, const ChanAnalysis& a, int win, double offsetDb, int maxBand,
                              int noiseBand, bool lfe) {
    const bool isShort = win == WIN_SHORT;
    const BandLayout& bl = isShort ? shortBands() : longBands();
    const int nwin = isShort ? kNumShort : 1;
    const int nbins = isShort ? kShortLen : kFrame;
    const double fs = cfg_.sample_rate;
    const double g = std::pow(10.0, offsetDb / 10.0);
    int mb = maxBand;
    int nbMax = std::max(maxBand, noiseBand);  // bands [mb, nbMax) carry only a noise level
    if (lfe) {
        mb = 0;
        for (int b = 0; b < bl.nbands; b++) if (bl.edges[b] * fs / (2.0 * nbins) < 160.0) mb = b + 1;
        nbMax = mb;
    }
    static const double hfg = tune("ANCLE_HFG", 0.8);
    // A noise band costs a few bits, so the top end is kept down to 30 dB under the (already
    // conservative) threshold of hearing there.
    static const double hfAth = std::pow(10.0, -tune("ANCLE_HFATH", 30.0) / 10.0);
    cf.win = (uint8_t)win;
    cf.nf_inband = 0;
    int iters = 2 + cfg_.complexity;
    int lastCoded = 0;
    int firstSf = -1;
    for (int j = 0; j < nwin; j++) {
        const float* x = a.coef + (isShort ? j * kShortLen : 0);
        int16_t* qw = cf.q + (isShort ? j * kShortLen : 0);
        for (int b = 0; b < bl.nbands; b++) {
            int lo = bl.edges[b], hi = bl.edges[b + 1], w = hi - lo;
            for (int k = lo; k < hi; k++) qw[k] = 0;
            cf.band_type[j][b] = BT_ZERO;
            if (b >= nbMax) continue;
            double E = a.energy[j][b];
            if (b >= mb) {
                // Above the coded bandwidth (v1.1): keep the band's level as a noise band when
                // it is above the threshold of hearing, instead of cutting the top end off.
                if (E > a.ath[b] * hfAth && E > 1e-12) {
                    double rms = std::sqrt(E / w) * hfg;
                    int nf = (int)std::lround(4.0 * std::log2(rms)) + kSfOffset;
                    cf.band_type[j][b] = BT_NOISE;
                    cf.sf[j][b] = (int16_t)std::max(0, std::min(255, nf));
                }
                continue;
            }
            double N = std::max(a.thr[j][b], a.ath[b]) * g;
            double fcHz = 0.5 * (lo + hi) * fs / (2.0 * nbins);
            const bool bounded = a.bound[j][b] >= 0.0 && !lfe;
            if (bounded) {
                // ANCLS: never more noise than the bound, never noise substitution.
                N = std::min(N, a.bound[j][b]);
                if (E <= N) continue;
            } else if (E <= N || E < 1e-14) {
                static const double nfs = tune("ANCLE_NFS", 3500.0);
                if (fcHz >= nfs && E > a.ath[b] && E > 1e-12) {
                    double rms = std::sqrt(E / w) * tune("ANCLE_NFG", 0.8);
                    int nf = (int)std::lround(4.0 * std::log2(rms)) + kSfOffset;
                    cf.band_type[j][b] = BT_NOISE;
                    cf.sf[j][b] = (int16_t)std::max(0, std::min(255, nf));
                }
                continue;
            }
            // initial step from the uniform-noise approximation, then refine
            double stepEst = std::sqrt(12.0 * N / w);
            int sf = (int)std::floor(4.0 * std::log2(stepEst)) + kSfOffset;
            sf = std::max(0, std::min(255, sf));
            // make sure q stays within range
            double amax = 0;
            for (int k = lo; k < hi; k++) amax = std::max(amax, (double)std::fabs(x[k]));
            while (sf < 255 && std::pow(amax / stepOf(sf), 0.75) > kQMax - 1) sf++;
            int sfMin = 0;
            if (bounded) {
                // Never finer than the quantiser's range allows (a clipped coefficient would be
                // far worse than any bound); from here the loop below only refines.
                sfMin = sf;
                while (sfMin > 0 && std::pow(amax / stepOf(sfMin - 1), 0.75) <= kQMax - 1) sfMin--;
            }
            double noise;
            int nzc = quantizeBand(x + lo, w, sf, qw + lo, &noise);
            int it = 0;
            const int itDown = bounded ? 255 : iters;
            while (noise > N && sf > sfMin && it++ < itDown) {
                sf--;
                nzc = quantizeBand(x + lo, w, sf, qw + lo, &noise);
            }
            it = 0;
            while (sf < 255 && it++ < iters) {
                int16_t tmp[kFrame];
                double n2;
                int nz2 = quantizeBand(x + lo, w, sf + 1, tmp, &n2);
                if (n2 > N) break;
                sf++;
                noise = n2;
                nzc = nz2;
                memcpy(qw + lo, tmp, sizeof(int16_t) * w);
            }
            if (nzc == 0 && !bounded) {
                if (fcHz >= tune("ANCLE_NFS", 3500.0) && E > a.ath[b]) {
                    double rms = std::sqrt(E / w) * tune("ANCLE_NFG", 0.8);
                    int nf = (int)std::lround(4.0 * std::log2(rms)) + kSfOffset;
                    cf.band_type[j][b] = BT_NOISE;
                    cf.sf[j][b] = (int16_t)std::max(0, std::min(255, nf));
                }
                continue;
            }
            if (nzc == 0) continue;  // ANCLS band whose whole content is under its bound
            cf.band_type[j][b] = BT_CODED;
            cf.sf[j][b] = (int16_t)sf;
            if (firstSf < 0) firstSf = sf;
            lastCoded = std::max(lastCoded, b + 1);
        }
    }
    (void)lastCoded;
    cf.max_band = nbMax;
    cf.global_gain = firstSf < 0 ? 100 : firstSf;
    if (cfg_.studio) {
        // ANCLS: the scale factor delta limit may only make a band finer, never coarser (that
        // would break the error bound). So (1) no band may be more than kSfDeltaMax coarser than
        // the next coded band: walk down from the top and refine the ones that are; (2) the
        // global gain is the finest first scale factor of all windows, so the first band of
        // every window is at or above it. The forward pass below then only refines.
        int gg = 1 << 30;
        for (int j = 0; j < nwin; j++) {
            const float* x = a.coef + (isShort ? j * kShortLen : 0);
            int16_t* qw = cf.q + (isShort ? j * kShortLen : 0);
            int next = -1;
            for (int b = nbMax - 1; b >= 0; b--) {
                if (cf.band_type[j][b] != BT_CODED) continue;
                if (next >= 0 && cf.sf[j][b] > next + kSfDeltaMax) {
                    int lo = bl.edges[b], hi = bl.edges[b + 1];
                    double noise, amax = 0;
                    for (int k = lo; k < hi; k++) amax = std::max(amax, (double)std::fabs(x[k]));
                    // but not past the quantiser's range: a clipped coefficient would be worse
                    int s = next + kSfDeltaMax;
                    while (s < cf.sf[j][b] && std::pow(amax / stepOf(s), 0.75) > kQMax - 1) s++;
                    if (s < cf.sf[j][b]) {
                        cf.sf[j][b] = (int16_t)s;
                        quantizeBand(x + lo, hi - lo, s, qw + lo, &noise);
                    }
                }
                next = cf.sf[j][b];
            }
            if (next >= 0) gg = std::min(gg, next);
        }
        if (gg != (1 << 30)) cf.global_gain = gg;
        cf.nf_inband = 0;
    }
    // In-band noise filling level: RMS (in units of the band step) of the coefficients that
    // quantized to zero inside coded bands above the noise-fill start frequency.
    {
        double sum = 0;
        long cnt = 0;
        const double nfStart = kInbandNoiseStartHz;
        for (int j = 0; j < nwin; j++) {
            const float* x = a.coef + (isShort ? j * kShortLen : 0);
            const int16_t* qw = cf.q + (isShort ? j * kShortLen : 0);
            for (int b = 0; b < mb; b++) {
                if (cf.band_type[j][b] != BT_CODED) continue;
                if (bl.edges[b] * fs / (2.0 * nbins) < nfStart) continue;
                double step = stepOf(cf.sf[j][b]);
                for (int k = bl.edges[b]; k < bl.edges[b + 1]; k++)
                    if (qw[k] == 0) { double r = x[k] / step; sum += r * r; cnt++; }
            }
        }
        static const double g = tune("ANCLE_IBG", 0.0);
        int lvl = cnt ? (int)std::lround(std::sqrt(sum / cnt) * g / 0.0625) : 0;
        cf.nf_inband = cfg_.studio ? 0 : std::max(0, std::min(7, lvl));
    }
    // Enforce the scale factor delta range (requantize bands that must move).
    for (int j = 0; j < nwin; j++) {
        const float* x = a.coef + (isShort ? j * kShortLen : 0);
        int16_t* qw = cf.q + (isShort ? j * kShortLen : 0);
        int pred = cf.global_gain, predN = cf.global_gain - 8;
        for (int b = 0; b < nbMax; b++) {
            int lo = bl.edges[b], hi = bl.edges[b + 1];
            if (cf.band_type[j][b] == BT_CODED) {
                int sf = cf.sf[j][b];
                int nsf = std::max(pred - kSfDeltaMax, std::min(pred + kSfDeltaMax, sf));
                if (nsf != sf) {
                    double noise;
                    if (quantizeBand(x + lo, hi - lo, nsf, qw + lo, &noise) == 0) {
                        cf.band_type[j][b] = BT_ZERO;
                        for (int k = lo; k < hi; k++) qw[k] = 0;
                        continue;
                    }
                    cf.sf[j][b] = (int16_t)nsf;
                }
                pred = cf.sf[j][b];
            } else if (cf.band_type[j][b] == BT_NOISE) {
                int v = cf.sf[j][b];
                v = std::max(predN - kSfDeltaMax, std::min(predN + kSfDeltaMax, v));
                cf.sf[j][b] = (int16_t)v;
                predN = v;
            }
        }
    }
}

void Encoder::computeRefinement(ChannelFrame& cf, const ChanAnalysis& a, int layers) {
    const bool isShort = cf.win == WIN_SHORT;
    const BandLayout& bl = isShort ? shortBands() : longBands();
    const int nwin = isShort ? kNumShort : 1;
    for (int j = 0; j < nwin; j++) {
        for (int b = 0; b < cf.max_band; b++) {
            if (cf.band_type[j][b] != BT_CODED) continue;
            double step = stepOf(cf.sf[j][b]);
            for (int k = bl.edges[b]; k < bl.edges[b + 1]; k++) {
                int idx = (isShort ? j * kShortLen : 0) + k;
                int qa = std::abs(cf.q[idx]);
                double x = a.coef[idx];
                double lo, hi, v;
                if (qa == 0) { lo = -0.5 * step; hi = 0.5 * step; v = x; }
                else {
                    lo = std::pow(qa - 0.4054, 4.0 / 3.0) * step;
                    hi = std::pow(qa + 0.5946, 4.0 / 3.0) * step;
                    v = std::fabs(x);
                }
                for (int l = 1; l < layers; l++) {
                    double third = (hi - lo) / 3.0;
                    int r = (int)std::floor((v - lo) / third);
                    r = std::max(0, std::min(2, r));
                    cf.ref[l - 1][idx] = (int8_t)(r - 1);
                    lo = lo + r * third;
                    hi = lo + third;
                }
            }
        }
    }
}

std::vector<uint8_t> Encoder::codeFrame(std::vector<ElementFrame>& ef, std::vector<ElementState>& st, int layers,
                                        std::vector<std::vector<uint8_t>>& layerOut) {
    layerOut.assign(layers, {});
    {
        RangeEncoder rc;
        EncIO io{rc};
        for (size_t e = 0; e < ef.size(); e++) codeElement(io, ef[e], st[e], cc_, sink_);
        layerOut[0] = rc.finish();
    }
    for (int l = 1; l < layers; l++) {
        RangeEncoder rc;
        EncIO io{rc};
        for (size_t e = 0; e < ef.size(); e++) codeRefinement(io, ef[e], st[e], l);
        layerOut[l] = rc.finish();
    }
    return {};
}

static double peOf(double E, double N) { return E > N ? std::log2(E / N) : 0.0; }

// Noise reduction (cfg_.denoise > 0). Runs after the psychoacoustic model, so the masking
// thresholds still describe the original sound: noise-like bands that are turned down fall under
// them and cost few or no bits. The noise floor of each long band is the minimum of its smoothed
// level over the last ~2 s (minimum statistics); the gain is a spectral-subtraction gain with a
// floor, rising at once and falling slowly so it does not "pump". Tonal bands keep their level.
void Encoder::denoise(int ch, int win, ChanAnalysis& a) {
    constexpr int kHist = 240;  // ~5 s of long frames at 48 kHz
    const BandLayout& L = longBands();
    const int nb = L.nbands;
    if (dn_.empty()) dn_.resize(cfg_.channels);
    DenoiseState& d = dn_[ch];
    if (d.smooth.empty()) {
        d.smooth.assign(nb, 0.0);
        d.gain.assign(nb, 1.0);
        d.post.assign(nb, 1.0);
        d.hist.assign(kHist, std::vector<double>(nb, 1e300));
    }
    const double s = std::min(10.0, std::max(0.0, (double)cfg_.denoise));
    const double over = 0.5 + 0.25 * s;                         // how hard to push noise down
    const double gmin = std::pow(10.0, -(2.0 + 1.2 * s) / 20.0);  // floor -3.2 dB .. -14 dB
    if (win != WIN_SHORT) {
        for (int b = 0; b < nb; b++) {
            int w = L.edges[b + 1] - L.edges[b];
            double e = a.energy[0][b] / w;
            d.smooth[b] = d.filled ? 0.85 * d.smooth[b] + 0.15 * e : e;
            d.hist[d.pos][b] = d.smooth[b];
        }
        d.pos = (d.pos + 1) % kHist;
        d.filled = std::min(d.filled + 1, kHist);
        double total = 0;
        for (int b = 0; b < nb; b++) total += a.energy[0][b];
        const double binHz = cfg_.sample_rate / (2.0 * kFrame);
        for (int b = 0; b < nb; b++) {
            int lo = L.edges[b], hi = L.edges[b + 1], w = hi - lo;
            double e = a.energy[0][b] / w, nmin = 1e300;
            // Below 300 Hz steady bass notes look like a noise floor: leave them alone.
            if (hi * binHz < 300.0) { d.gain[b] = 1.0; continue; }
            for (int i = 0; i < d.filled; i++) nmin = std::min(nmin, d.hist[i][b]);
            double g = 1.0;
            if (d.filled >= 16 && e > 0) {
                double noise = std::max(1.2 * nmin, 1e-30);
                double post = e / noise;
                // Decision-directed a-priori SNR (Ephraim-Malah): smooth, so no "musical noise".
                double prio = 0.98 * d.gain[b] * d.gain[b] * d.post[b] + 0.02 * std::max(post - 1.0, 0.0);
                d.post[b] = post;
                g = std::max(prio / (prio + over), gmin);
                // Keep tonal (peaky) bands: spectral flatness near 0 dB means noise-like.
                double slog = 0;
                for (int k = lo; k < hi; k++) slog += std::log10((double)a.coef[k] * a.coef[k] + 1e-12);
                double sfm = 10.0 * (slog / w - std::log10(e + 1e-12));
                double ton = std::min(1.0, std::max(0.0, (sfm + 4.0) / -20.0));
                if (w < 4) ton = 1.0;  // too few bins to tell
                g = 1.0 - (1.0 - g) * (1.0 - ton);
                // A band that carries much of the frame's energy is music, not background noise.
                if (a.energy[0][b] > 0.01 * total) g = std::max(g, 0.89);
            }
            g = g > d.gain[b] ? g : 0.7 * d.gain[b] + 0.3 * g;
            d.gain[b] = g;
            if (g < 1.0) {
                for (int k = lo; k < hi; k++) a.coef[k] *= (float)g;
                a.energy[0][b] *= g * g;
            }
        }
    } else {
        // Short blocks (transients): reuse the long-band gains, mapped by frequency.
        const BandLayout& S = shortBands();
        for (int sb = 0; sb < S.nbands; sb++) {
            int centre = ((S.edges[sb] + S.edges[sb + 1]) / 2) * (kFrame / kShortLen);
            int lb = 0;
            while (lb + 1 < nb && L.edges[lb + 1] <= centre) lb++;
            double g = d.gain[lb];
            if (g >= 1.0) continue;
            for (int j = 0; j < kNumShort; j++) {
                for (int k = S.edges[sb]; k < S.edges[sb + 1]; k++) a.coef[j * kShortLen + k] *= (float)g;
                a.energy[j][sb] *= g * g;
            }
        }
    }
}

void Encoder::encodeFrame(bool last) {
    const int64_t t = base_;
    const bool key = (t % cfg_.keyframe_interval) == 0;
    if (key) for (auto& s : est_) s.reset();
    std::vector<ElementFrame> ef(map_.elems.size());
    std::vector<std::vector<ChanAnalysis>> an(map_.elems.size());
    for (size_t e = 0; e < map_.elems.size(); e++) {
        const auto& chs = map_.elems[e];
        bool tr = false, trNext = false;
        if (cfg_.allow_short && !map_.lfe[e]) {
            for (int c : chs) { tr = tr || transientAt(c, t); trNext = trNext || transientAt(c, t + 1); }
        }
        bool leftShort = prevRightShort_[e] != 0;
        int win;
        if (tr && leftShort) win = WIN_SHORT;
        else if (leftShort) win = trNext ? WIN_SHORT : WIN_STOP;
        else win = trNext ? WIN_START : WIN_LONG;
        prevRightShort_[e] = (win == WIN_START || win == WIN_SHORT) ? 1 : 0;
        ef[e].pair = chs.size() == 2;
        ef[e].win = (uint8_t)win;
        an[e].resize(chs.size());
        for (size_t i = 0; i < chs.size(); i++) {
            analyse(chs[i], t, win, an[e][i]);
            psy(chs[i], win, an[e][i]);
            if (cfg_.denoise > 0.f && !map_.lfe[e]) denoise(chs[i], win, an[e][i]);
        }
        if (win == WIN_SHORT) stats_.short_frames++;
        if (ef[e].pair && cfg_.allow_ms) {
            // Per-band M/S decision by perceptual entropy.
            const bool isShort = win == WIN_SHORT;
            const BandLayout& bl = isShort ? shortBands() : longBands();
            int nwin = isShort ? kNumShort : 1;
            ChanAnalysis& A = an[e][0];
            ChanAnalysis& B = an[e][1];
            int nms = 0, nb = 0;
            for (int b = 0; b < bl.nbands; b++) {
                double pelr = 0, pems = 0;
                for (int j = 0; j < nwin; j++) {
                    double eM = 0, eS = 0;
                    const float* l = A.coef + (isShort ? j * kShortLen : 0);
                    const float* r = B.coef + (isShort ? j * kShortLen : 0);
                    for (int k = bl.edges[b]; k < bl.edges[b + 1]; k++) {
                        double m = 0.5 * (l[k] + r[k]), s = 0.5 * (l[k] - r[k]);
                        eM += m * m;
                        eS += s * s;
                    }
                    double nl = std::max(A.thr[j][b], A.ath[b]), nr = std::max(B.thr[j][b], B.ath[b]);
                    if (A.bound[j][b] >= 0) nl = std::min(nl, A.bound[j][b]);
                    if (B.bound[j][b] >= 0) nr = std::min(nr, B.bound[j][b]);
                    double nms2 = 0.5 * std::min(nl, nr);
                    int w = bl.edges[b + 1] - bl.edges[b];
                    pelr += w * (peOf(A.energy[j][b], nl) + peOf(B.energy[j][b], nr));
                    pems += w * (peOf(eM, nms2) + peOf(eS, nms2));
                }
                bool ms = pems < pelr;
                ef[e].ms_flag[b] = ms;
                nms += ms;
                nb++;
            }
            ef[e].ms_mode = nms == 0 ? 0 : (nms == nb ? 1 : 2);
            if (ef[e].ms_mode) {
                for (int b = 0; b < bl.nbands; b++) {
                    if (!ef[e].ms_flag[b]) continue;
                    for (int j = 0; j < nwin; j++) {
                        float* l = A.coef + (isShort ? j * kShortLen : 0);
                        float* r = B.coef + (isShort ? j * kShortLen : 0);
                        double em = 0, es = 0;
                        for (int k = bl.edges[b]; k < bl.edges[b + 1]; k++) {
                            float m = 0.5f * (l[k] + r[k]), s = 0.5f * (l[k] - r[k]);
                            l[k] = m;
                            r[k] = s;
                            em += (double)m * m;
                            es += (double)s * s;
                        }
                        double nl = std::max(A.thr[j][b], A.ath[b]), nr = std::max(B.thr[j][b], B.ath[b]);
                        double nm = 0.5 * std::min(nl, nr);
                        A.energy[j][b] = em;
                        B.energy[j][b] = es;
                        A.thr[j][b] = nm; B.thr[j][b] = nm;
                        if (A.bound[j][b] >= 0 || B.bound[j][b] >= 0) {
                            // L = M + S and R = M - S: with N(M) = N(S) = min(bound L, bound R) / 2
                            // each output channel keeps its own bound.
                            double bl0 = A.bound[j][b] >= 0 ? A.bound[j][b] : 1e300;
                            double br0 = B.bound[j][b] >= 0 ? B.bound[j][b] : 1e300;
                            A.bound[j][b] = B.bound[j][b] = 0.5 * std::min(bl0, br0);
                        }
                    }
                    A.ath[b] = std::min(A.ath[b], B.ath[b]);
                    B.ath[b] = A.ath[b];
                }
            }
        }
    }

    auto quantizeAll = [&](double off) {
        for (size_t e = 0; e < ef.size(); e++) {
            int mb = ef[e].win == WIN_SHORT ? maxBandShort_ : maxBandLong_;
            int nb = ef[e].win == WIN_SHORT ? hfBandShort_ : hfBandLong_;
            for (size_t i = 0; i < map_.elems[e].size(); i++) {
                quantizeChannel(ef[e].ch[i], an[e][i], ef[e].win, off, mb, nb, map_.lfe[e]);
                if (cfg_.layers > 1) computeRefinement(ef[e].ch[i], an[e][i], cfg_.layers);
            }
        }
    };

    std::vector<std::vector<uint8_t>> layers;
    double target = cfg_.bitrate > 0 ? (double)cfg_.bitrate * kFrame / cfg_.sample_rate : 0;  // bits/frame
    if (cfg_.bitrate_mode == 2) {
        // CBR: find the finest offset that fits the frame budget (snapshot/restore model state).
        std::vector<ElementState> saved = est_;
        double off = offset_db_;
        int tries = 0;
        while (true) {
            est_ = saved;
            quantizeAll(off);
            codeFrame(ef, est_, cfg_.layers, layers);
            size_t bytes = 0;
            for (auto& l : layers) bytes += l.size();
            double bits = 8.0 * (bytes + 4);
            if (bits <= target || tries >= 12) {
                if (bits <= target && tries == 0) offset_db_ = (float)std::max(-20.0, off - 0.5);
                else offset_db_ = (float)off;
                break;
            }
            off += 1.5;
            tries++;
        }
    } else {
        quantizeAll(offset_db_);
        TokenSink* s = sink_;
        codeFrame(ef, est_, cfg_.layers, layers);
        (void)s;
        if (cfg_.bitrate_mode == 1) {
            size_t bytes = 0;
            for (auto& l : layers) bytes += l.size();
            double bits = 8.0 * (bytes + 3);
            reservoir_ += target - bits;
            double maxRes = target * 24;
            reservoir_ = std::max(-maxRes, std::min(maxRes, reservoir_));
            // Slow, smooth adaptation of the noise offset toward the target average rate.
            double err = (bits - target) / target;
            offset_db_ += (float)(0.25 * err - 0.02 * reservoir_ / target);
            offset_db_ = std::max(-20.f, std::min(30.f, offset_db_));
        }
    }

    EncodedPacket p;
    p.frame_index = t;
    p.keyframe = key;
    int trim = 0;
    if (last) {
        int64_t endSample = t * kFrame;  // end of this frame's output in x coordinates
        trim = (int)(endSample - (int64_t)hdr_.total_samples);
        if (trim < 0) trim = 0;
    }
    for (int l = 0; l < (int)layers.size(); l++) p.layer_bytes[l] = layers[l].size();
    p.data = buildPacket(key, last, trim, layers);
    if (cfg_.bitrate_mode == 2) {
        size_t want = (size_t)std::floor(target / 8.0);
        if (p.data.size() < want) {
            // Pad the last layer with zero bytes (decoders ignore bytes past the range-coded data).
            layers.back().resize(layers.back().size() + (want - p.data.size()), 0);
            p.data = buildPacket(key, last, trim, layers);
        }
    }
    stats_.frames++;
    stats_.bytes += p.data.size();
    for (int l = 0; l < (int)layers.size(); l++) stats_.layer_bytes[l] += layers[l].size();
    out_.push_back(std::move(p));

    // Drop consumed input (keep the 1024 samples that overlap into the next block).
    base_++;
    for (auto& v : in_) v.erase(v.begin(), v.begin() + kFrame);
}

}  // namespace ancle
