#include "anle.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "../../ancle/src/rangecoder.h"
#include "util.h"

namespace anle {

using ancle::AdaptiveModel;
using ancle::DecodeError;
using ancle::RangeDecoder;
using ancle::RangeEncoder;

// ------------------------------------------------------------------------------------- header

std::vector<uint8_t> Header::serialize() const {
    Bytes b;
    b.raw("ANLE", 4);
    b.u8(kVersion);
    b.u16(51);
    b.u32(sample_rate);
    b.u8((uint8_t)channels);
    b.u8((uint8_t)bits);
    b.u32(channel_mask);
    b.u64(total_frames);
    b.u32(block_size);
    b.u8((uint8_t)level);
    b.u8(exact ? 1 : 0);
    b.raw(pcm_hash, 16);
    b.u32(crc32(b.v.data(), b.v.size()));
    return b.v;
}

bool Header::parse(const uint8_t* p, size_t n, Header& h, size_t* used, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (n < 7 || memcmp(p, "ANLE", 4) != 0) return fail("not an ANLE stream");
    if (p[4] != kVersion) return fail("unsupported ANLE version");
    size_t hs = rd16(p + 5);
    if (hs < 51 || n < hs) return fail("truncated ANLE header");
    if (crc32(p, hs - 4) != rd32(p + hs - 4)) return fail("ANLE header checksum mismatch");
    h.sample_rate = rd32(p + 7);
    h.channels = p[11];
    h.bits = p[12];
    h.channel_mask = rd32(p + 13);
    h.total_frames = rd64(p + 17);
    h.block_size = rd32(p + 25);
    h.level = p[29];
    h.exact = p[30] != 0;
    memcpy(h.pcm_hash, p + 31, 16);
    if (h.channels < 1 || h.channels > kMaxChannels || h.bits < 4 || h.bits > 32 || h.block_size < 16 ||
        h.block_size > (1u << 20) || h.sample_rate == 0)
        return fail("invalid ANLE header");
    if (used) *used = hs;
    return true;
}

// ------------------------------------------------------------------------------ entropy coder

namespace {

constexpr int kSyms = 42;  // bit length of a zigzagged residual: 0..41
constexpr int kCtx = 26;

int bitlen(uint64_t u) {
    int b = 0;
    while (u) { b++; u >>= 1; }
    return b;
}
uint64_t zz(int64_t v) { return v >= 0 ? (uint64_t)v << 1 : ((uint64_t)(-(v + 1)) << 1) | 1; }
int64_t unzz(uint64_t u) { return (u & 1) ? -(int64_t)(u >> 1) - 1 : (int64_t)(u >> 1); }

// Adaptive context coder for residuals: the context is the bit length of a running mean of the
// magnitudes; the symbol is the residual's bit length, then one modelled bit, then raw bits.
struct ResidualModels {
    std::vector<AdaptiveModel> len;
    std::vector<AdaptiveModel> second;  // the bit below the leading one, per bit length
    ResidualModels() {
        len.reserve(kCtx);
        for (int c = 0; c < kCtx; c++) {
            len.emplace_back(kSyms, 32, 1u << 15);
            // Start each context peaked where its residuals are likely to be.
            for (int r = 0; r < 6; r++) {
                len[c].update(std::min(c + 1, kSyms - 1));
                len[c].update(std::min(c, kSyms - 1));
                if (c + 2 < kSyms) len[c].update(c + 2);
            }
        }
        second.assign(kSyms, AdaptiveModel(2, 24, 1u << 12));
    }
};

struct RunningMean {
    uint64_t a = 16 << 4;
    int ctx() const { return std::min(kCtx - 1, bitlen(a >> 4)); }
    void add(uint64_t u) {
        int64_t d = (int64_t)(std::min<uint64_t>(u, 1ull << 40) << 4) - (int64_t)a;
        a = (uint64_t)((int64_t)a + d / 16);
    }
};

void putRaw(RangeEncoder& rc, uint64_t v, int n) {
    while (n > 0) {
        int k = std::min(n, 16);
        n -= k;
        rc.bits((uint32_t)((v >> n) & ((1u << k) - 1)), k);
    }
}
uint64_t getRaw(RangeDecoder& rd, int n) {
    uint64_t v = 0;
    while (n > 0) {
        int k = std::min(n, 16);
        n -= k;
        v = (v << k) | rd.bits(k);
    }
    return v;
}

void encodeResidual(RangeEncoder& rc, ResidualModels& m, RunningMean& rm, int64_t r) {
    uint64_t u = zz(r);
    int b = bitlen(u);
    m.len[rm.ctx()].encode(rc, b);
    if (b >= 2) {
        m.second[b].encode(rc, (int)((u >> (b - 2)) & 1));
        putRaw(rc, u, b - 2);
    }
    rm.add(u);
}
int64_t decodeResidual(RangeDecoder& rd, ResidualModels& m, RunningMean& rm) {
    int b = m.len[rm.ctx()].decode(rd);
    uint64_t u;
    if (b == 0) u = 0;
    else if (b == 1) u = 1;
    else {
        int s = m.second[b].decode(rd);
        u = (1ull << (b - 1)) | ((uint64_t)s << (b - 2)) | getRaw(rd, b - 2);
    }
    rm.add(u);
    return unzz(u);
}

// ----------------------------------------------------------------------------------- predictor

struct Lpc {
    int order = 0;
    int shift = 0;
    int32_t q[kMaxOrder] = {};
};

inline int64_t lpcPredict(const Lpc& p, const int64_t* x, int n) {
    if (n < p.order) return n == 0 ? 0 : x[n - 1];
    int64_t s = 0;
    for (int i = 0; i < p.order; i++) s += (int64_t)p.q[i] * x[n - 1 - i];
    return s >> p.shift;
}

// Normalised sign-data LMS on the LPC residual. Integer only, so encoder and decoder agree.
// Mode 1 uses 16 taps, mode 2 a 16-tap stage followed by a 256-tap stage (for long-range
// structure such as high-resolution audio with an empty top band).
constexpr int kLmsTaps[3] = {0, 16, 256};

struct LmsStage {
    int n = 16;
    int pos = 0;
    std::vector<int64_t> h, w;  // h: mirrored ring buffer, newest at h[pos]
    int64_t sumAbs = 0;
    int mu = 32;  // step: the prediction moves 1/mu of the way towards each error
    static constexpr int S = 14;
    explicit LmsStage(int taps, int step) : n(taps), h(2 * taps, 0), w(taps, 0), mu(step) {}
    int64_t predict() const {
        const int64_t* x = h.data() + pos;
        int64_t s = 0;
        for (int i = 0; i < n; i++) s += w[i] * x[i];
        return s >> S;
    }
    void update(int64_t in, int64_t err) {
        int64_t d = (std::max<int64_t>(-(1ll << 40), std::min<int64_t>(1ll << 40, err)) * (1ll << S)) /
                    (sumAbs + 16) / mu;
        const int64_t* x = h.data() + pos;
        for (int i = 0; i < n; i++) {
            if (x[i] > 0) w[i] += d;
            else if (x[i] < 0) w[i] -= d;
            w[i] = std::max<int64_t>(-(1 << 20), std::min<int64_t>(1 << 20, w[i]));
        }
        sumAbs -= std::llabs(h[pos + n - 1]);
        pos = pos == 0 ? n - 1 : pos - 1;
        int64_t v = std::max<int64_t>(-(1ll << 36), std::min<int64_t>(1ll << 36, in));
        h[pos] = h[pos + n] = v;
        sumAbs += std::llabs(v);
    }
};

// Cascade: each stage predicts the residual left by the stages before it.
struct Lms {
    std::vector<LmsStage> st;
    explicit Lms(int mode = 0) {
        // Step sizes chosen by measurement on three files (see docs/ANLE.md).
        if (mode >= 1) st.emplace_back(16, 12);
        if (mode >= 2) st.emplace_back(256, 6);
    }
    // Returns the final residual for input e1 (encoder).
    int64_t forward(int64_t e1) {
        int64_t e = e1;
        for (auto& s : st) {
            int64_t p = s.predict();
            int64_t r = e - p;
            s.update(e, r);
            e = r;
        }
        return e;
    }
    // Inverse (decoder): from the final residual back to e1.
    int64_t inverse(int64_t r) {
        // Stage predictions depend only on past inputs, so compute them first, then unwind.
        int64_t preds[2] = {0, 0};
        for (size_t i = 0; i < st.size(); i++) preds[i] = st[i].predict();
        int64_t e = r;
        for (int i = (int)st.size() - 1; i >= 0; i--) {
            int64_t in = e + preds[i];
            st[i].update(in, e);
            e = in;
        }
        return e;
    }
};

void levinson(const double* r, int maxOrder, std::vector<std::vector<double>>& coefs, std::vector<double>& err) {
    coefs.assign(maxOrder + 1, {});
    err.assign(maxOrder + 1, 0.0);
    std::vector<double> a(maxOrder + 1, 0.0), tmp(maxOrder + 1);
    double e = r[0];
    err[0] = e;
    for (int m = 1; m <= maxOrder; m++) {
        if (e <= 0) { coefs[m] = coefs[m - 1]; coefs[m].resize(m, 0.0); err[m] = e; continue; }
        double acc = r[m];
        for (int i = 1; i < m; i++) acc -= a[i] * r[m - i];
        double k = acc / e;
        tmp = a;
        a[m] = k;
        for (int i = 1; i < m; i++) a[i] = tmp[i] - k * tmp[m - i];
        e *= (1 - k * k);
        err[m] = e;
        coefs[m].assign(a.begin() + 1, a.begin() + 1 + m);
    }
}

Lpc quantise(const std::vector<double>& c, int order) {
    Lpc p;
    p.order = order;
    double mx = 0;
    for (int i = 0; i < order; i++) mx = std::max(mx, std::fabs(c[i]));
    int sh = 14;  // 15-bit signed coefficients
    if (mx > 0) {
        int lg = (int)std::ceil(std::log2(mx + 1e-12));
        sh = std::max(0, std::min(20, 14 - lg));
    }
    while (sh > 0 && std::lround(mx * (1 << sh)) > 16383) sh--;
    p.shift = sh;
    double errAcc = 0;
    for (int i = 0; i < order; i++) {
        double v = c[i] * (1 << sh) + errAcc;
        long q = std::lround(v);
        q = std::max(-16384L, std::min(16383L, q));
        errAcc = v - q;
        p.q[i] = (int32_t)q;
    }
    return p;
}

// Rough cost in bits of a residual sequence (for choices only).
double estBits(const std::vector<int64_t>& e) {
    if (e.empty()) return 0;
    long double s = 0;
    for (auto v : e) s += std::llabs(v);
    double mean = (double)(s / e.size()) + 0.5;
    return e.size() * (std::log2(mean) + 1.6);
}

struct ChannelPlan {
    int method = 2;  // 0 constant, 1 verbatim, 2 predicted
    int64_t constant = 0;
    Lpc lpc;
    int lms = 0;  // 0 none, 1 16 taps, 2 16 + 256 taps
};

void residuals(const int64_t* x, int n, const ChannelPlan& p, std::vector<int64_t>& out) {
    out.resize(n);
    Lms lms(p.lms);
    for (int i = 0; i < n; i++) {
        int64_t e1 = x[i] - lpcPredict(p.lpc, x, i);
        out[i] = p.lms ? lms.forward(e1) : e1;
    }
}

ChannelPlan plan(const int64_t* x, int n, int bits, int effort, std::vector<int64_t>& res) {
    ChannelPlan best;
    bool constant = true;
    for (int i = 1; i < n && constant; i++) constant = x[i] == x[0];
    if (constant) {
        best.method = 0;
        best.constant = n ? x[0] : 0;
        res.clear();
        return best;
    }
    // Autocorrelation of a windowed copy.
    int maxOrder = std::min({kMaxOrder, effort >= 7 ? 32 : (effort >= 3 ? 24 : 12), std::max(1, n / 4)});
    std::vector<double> xw(n);
    for (int i = 0; i < n; i++) {
        double t = (double)i / std::max(1, n - 1);
        double w = t < 0.25 ? 0.5 - 0.5 * std::cos(M_PI * t / 0.25) : (t > 0.75 ? 0.5 - 0.5 * std::cos(M_PI * (1 - t) / 0.25) : 1.0);
        xw[i] = (double)x[i] * w;
    }
    std::vector<double> r(maxOrder + 1, 0.0);
    for (int l = 0; l <= maxOrder; l++) {
        double s = 0;
        for (int i = l; i < n; i++) s += xw[i] * xw[i - l];
        r[l] = s;
    }
    r[0] *= 1.0 + 1e-9;
    r[0] += 1e-9;
    std::vector<std::vector<double>> coefs;
    std::vector<double> err;
    levinson(r.data(), maxOrder, coefs, err);
    std::vector<int> orders;
    if (effort <= 1) orders = {std::min(8, maxOrder)};
    else if (effort <= 4) orders = {4, 8, 12, 16, 24};
    else orders = {2, 4, 6, 8, 10, 12, 16, 20, 24, 28, 32};
    // Rank the candidate orders by the Levinson prediction error (cheap), then measure the real
    // residual of the best few, and try the LMS stage on the winner.
    std::vector<std::pair<double, int>> ranked;
    for (int o : orders) {
        if (o > maxOrder) continue;
        double ev = std::max(err[o], 1e-9) / std::max(1, n);
        ranked.push_back({0.5 * n * std::log2(ev + 1.0) + o * 15.0, o});
    }
    std::sort(ranked.begin(), ranked.end());
    size_t keep = effort >= 9 ? ranked.size() : (effort >= 7 ? 4 : (effort >= 3 ? 3 : 1));
    ranked.resize(std::min(ranked.size(), keep));
    double bestCost = 1e300;
    std::vector<int64_t> e;
    for (auto& ro : ranked) {
        int o = ro.second;
        ChannelPlan c;
        c.lpc = quantise(coefs[o], o);
        c.lms = 0;
        residuals(x, n, c, e);
        double cost = estBits(e) + o * 15 + 8;
        if (cost < bestCost) { bestCost = cost; best = c; res = e; }
    }
    for (int mode = 1; mode <= (effort >= 4 ? 2 : 1) && effort >= 2 && bestCost < 1e299; mode++) {
        ChannelPlan c = best;
        c.lms = mode;
        residuals(x, n, c, e);
        double cost = estBits(e) + c.lpc.order * 15 + 8;
        if (cost < bestCost) { bestCost = cost; best = c; res = e; }
        else if (mode == 1) break;  // the long stage rarely helps when the short one does not
    }
    if (bestCost > (double)n * bits + 8) {
        best.method = 1;
        res.clear();
    }
    return best;
}

int trailingZeros(const int64_t* x, int n) {
    uint64_t acc = 0;
    for (int i = 0; i < n; i++) acc |= (uint64_t)x[i];
    if (acc == 0) return 0;
    int k = 0;
    while (!(acc & 1) && k < 40) { acc >>= 1; k++; }
    return k;
}

}  // namespace

// -------------------------------------------------------------------------------- block coding

std::vector<uint8_t> encodeBlock(const Header& h, const EncoderConfig& cfg, int32_t* pcm, int frames,
                                 int roundBits) {
    const int C = h.channels;
    const int64_t lo = -(1ll << (h.bits - 1)), hi = (1ll << (h.bits - 1)) - 1;
    // 1. near-lossless rounding (to multiples of 2^roundBits), in place
    if (roundBits > 0) {
        for (int i = 0; i < frames * C; i++) {
            int64_t v = pcm[i];
            int64_t r = ((v + (1ll << (roundBits - 1))) >> roundBits) << roundBits;
            if (r > hi) r = (v >> roundBits) << roundBits;
            pcm[i] = (int32_t)std::max(lo, std::min(hi, r));
        }
    }
    std::vector<std::vector<int64_t>> ch(C, std::vector<int64_t>(frames));
    for (int c = 0; c < C; c++)
        for (int i = 0; i < frames; i++) ch[c][i] = pcm[i * C + c];

    RangeEncoder rc;
    // 2. wasted bits
    std::vector<int> shift(C);
    for (int c = 0; c < C; c++) {
        shift[c] = trailingZeros(ch[c].data(), frames);
        if (shift[c] >= h.bits) shift[c] = 0;
        rc.bits((uint32_t)shift[c], 6);
        for (auto& v : ch[c]) v >>= shift[c];
    }
    // 3. stereo: choose the pair of signals that costs least
    int stereo = 0;
    std::vector<std::vector<int64_t>> sig = ch;
    std::vector<int> sigBits(C, h.bits);
    if (C == 2 && shift[0] == shift[1]) {
        std::vector<int64_t> S(frames), M(frames);
        for (int i = 0; i < frames; i++) {
            S[i] = ch[0][i] - ch[1][i];
            M[i] = (ch[0][i] + ch[1][i]) >> 1;
        }
        auto quick = [&](const std::vector<int64_t>& v) {
            // cost of a 2nd-order fixed predictor: a cheap proxy for choosing the stereo mode
            long double s = 0;
            for (int i = 2; i < frames; i++) s += std::llabs(v[i] - 2 * v[i - 1] + v[i - 2]);
            return (double)std::log2((double)(s / std::max(1, frames - 2)) + 1.0);
        };
        double cL = quick(ch[0]), cR = quick(ch[1]), cS = quick(S), cM = quick(M);
        double cost[4] = {cL + cR, cL + cS, cR + cS, cM + cS};
        stereo = (int)(std::min_element(cost, cost + 4) - cost);
        if (stereo == 1) sig = {ch[0], S};
        else if (stereo == 2) sig = {S, ch[1]};
        else if (stereo == 3) sig = {M, S};
        if (stereo) sigBits = {h.bits + 1, h.bits + 1};
    }
    if (C == 2) rc.bits((uint32_t)stereo, 2);
    // 4-6. predict and code every signal
    ResidualModels models;
    std::vector<int64_t> res;
    for (int c = 0; c < C; c++) {
        ChannelPlan p = plan(sig[c].data(), frames, sigBits[c], cfg.effort, res);
        rc.bits((uint32_t)p.method, 2);
        if (p.method == 0) {
            putRaw(rc, zz(p.constant), 42);
            continue;
        }
        if (p.method == 1) {
            for (int i = 0; i < frames; i++) putRaw(rc, zz(sig[c][i]), sigBits[c] + 1);
            continue;
        }
        rc.bits((uint32_t)p.lpc.order, 6);
        rc.bits((uint32_t)p.lpc.shift, 5);
        for (int i = 0; i < p.lpc.order; i++) rc.bits((uint32_t)(p.lpc.q[i] & 0x7FFF), 15);
        rc.bits((uint32_t)p.lms, 2);
        RunningMean rm;
        for (int i = 0; i < frames; i++) encodeResidual(rc, models, rm, res[i]);
    }
    return rc.finish();
}

bool decodeBlock(const Header& h, const uint8_t* data, size_t size, int frames, int32_t* pcm) {
    const int C = h.channels;
    try {
        RangeDecoder rd(data, size);
        std::vector<int> shift(C);
        for (int c = 0; c < C; c++) {
            shift[c] = (int)rd.bits(6);
            if (shift[c] >= h.bits) throw DecodeError("bad shift");
        }
        int stereo = C == 2 ? (int)rd.bits(2) : 0;
        std::vector<int> sigBits(C, h.bits);
        if (stereo) sigBits = {h.bits + 1, h.bits + 1};
        std::vector<std::vector<int64_t>> sig(C, std::vector<int64_t>(frames));
        ResidualModels models;
        for (int c = 0; c < C; c++) {
            int method = (int)rd.bits(2);
            auto& x = sig[c];
            if (method == 0) {
                int64_t v = unzz(getRaw(rd, 42));
                std::fill(x.begin(), x.end(), v);
                continue;
            }
            if (method == 1) {
                for (int i = 0; i < frames; i++) x[i] = unzz(getRaw(rd, sigBits[c] + 1));
                continue;
            }
            if (method != 2) throw DecodeError("bad method");
            ChannelPlan p;
            p.lpc.order = (int)rd.bits(6);
            p.lpc.shift = (int)rd.bits(5);
            if (p.lpc.order > kMaxOrder || p.lpc.shift > 20) throw DecodeError("bad predictor");
            for (int i = 0; i < p.lpc.order; i++) {
                int32_t v = (int32_t)rd.bits(15);
                p.lpc.q[i] = v >= 16384 ? v - 32768 : v;
            }
            p.lms = (int)rd.bits(2);
            if (p.lms > 2) throw DecodeError("bad LMS mode");
            RunningMean rm;
            Lms lms(p.lms);
            for (int i = 0; i < frames; i++) {
                int64_t r = decodeResidual(rd, models, rm);
                int64_t e1 = p.lms ? lms.inverse(r) : r;
                x[i] = e1 + lpcPredict(p.lpc, x.data(), i);
                if (std::llabs(x[i]) > (1ll << 40)) throw DecodeError("sample out of range");
            }
        }
        if (rd.overrun() > 5) return false;
        std::vector<std::vector<int64_t>> ch = sig;
        if (stereo == 1) for (int i = 0; i < frames; i++) ch[1][i] = sig[0][i] - sig[1][i];
        else if (stereo == 2) for (int i = 0; i < frames; i++) ch[0][i] = sig[0][i] + sig[1][i];
        else if (stereo == 3)
            for (int i = 0; i < frames; i++) {
                // Undo M = (L+R)>>1, S = L-R: L+R = 2M + (S&1), so L = M + ceil(S/2).
                int64_t S = sig[1][i];
                int64_t L = sig[0][i] + (S - (S >> 1));
                ch[0][i] = L;
                ch[1][i] = L - S;
            }
        const int64_t lo = -(1ll << (h.bits - 1)), hi = (1ll << (h.bits - 1)) - 1;
        for (int c = 0; c < C; c++)
            for (int i = 0; i < frames; i++) {
                int64_t v = ch[c][i] * (1ll << shift[c]);
                if (v < lo || v > hi) return false;
                pcm[i * C + c] = (int32_t)v;
            }
        return true;
    } catch (const DecodeError&) {
        return false;
    }
}

// ----------------------------------------------------------------------------- stream encoder

Encoder::Encoder(const Header& h, const EncoderConfig& c) : h_(h), c_(c) {}

std::vector<uint8_t> Encoder::encode(int32_t* pcm, int frames, BlockStats* st) {
    const size_t n = (size_t)frames * h_.channels;
    std::vector<int32_t> copy(pcm, pcm + n);
    std::vector<uint8_t> best = encodeBlock(h_, c_, copy.data(), frames, 0);
    size_t c0 = best.size();
    int used = 0;
    if (c_.level > 0) {
        int k = maskedRoundBits(h_, pcm, frames, c_.level);
        double cap = c_.max_saving * std::min(9, c_.level) / 9.0;
        // Rounding k bits saves roughly k bits per sample; don't try more than the cap leaves room for.
        double room = cap * (double)(lossless_ + c0) - (double)(lossless_ - written_);
        double perBit = (double)n / 8.0;
        if (room <= 0) k = 0;
        else k = std::min(k, std::max(1, (int)std::floor(room / perBit)));
        for (int tries = 0; k > 0 && tries < 2; k--, tries++) {
            std::vector<int32_t> r(pcm, pcm + n);
            auto b = encodeBlock(h_, c_, r.data(), frames, k);
            size_t saved = (lossless_ - written_) + (c0 > b.size() ? c0 - b.size() : 0);
            if (b.size() < c0 && (double)saved <= cap * (double)(lossless_ + c0)) {
                best = std::move(b);
                std::copy(r.begin(), r.end(), pcm);
                used = k;
                break;
            }
        }
    }
    lossless_ += c0;
    written_ += best.size();
    if (st) { st->lossless_bytes = c0; st->bytes = best.size(); st->rounded_bits = used; }
    return best;
}

}  // namespace anle
