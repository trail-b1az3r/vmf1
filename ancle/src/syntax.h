// ANCLE frame syntax. The same template code runs in the encoder (writing symbols) and in
// the decoder (reading them), so the two can never disagree about the bitstream layout or
// about the context used for each symbol.
#pragma once
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include "codec.h"
#include "tables.inc"

namespace ancle {

struct EncIO {
    RangeEncoder& rc;
    static constexpr bool kEncoder = true;
    void sym(AdaptiveModel& m, int& v) { m.encode(rc, v); }
    void bits(int& v, int n) { rc.bits((uint32_t)v, n); }
    void dist(const uint16_t* f, int n, uint32_t total, int& v) { encodeWithFreqs(rc, f, n, v, total); }
};

struct DecIO {
    RangeDecoder& rd;
    static constexpr bool kEncoder = false;
    void sym(AdaptiveModel& m, int& v) { v = m.decode(rd); }
    void bits(int& v, int n) { v = (int)rd.bits(n); }
    void dist(const uint16_t* f, int n, uint32_t total, int& v) { v = decodeWithFreqs(rd, f, n, total); }
};

struct CodingContext {
    const TokenModel* lm = nullptr;
    int mode = EM_ACM;
};

// Debug statistics (encoder side): bytes spent on side info vs coefficients.
struct SyntaxStats { double side = 0, coef = 0; long coded = 0, zero = 0, noise = 0, ncoef = 0; };
inline SyntaxStats& syntaxStats() { static SyntaxStats s; return s; }
template <class IO> inline double ioPos(IO& io) { return 0; }
template <> inline double ioPos<EncIO>(EncIO& io) { return (double)io.rc.bytesSoFar(); }

inline int ellOf(int q, int sf) {
    int a = std::abs(q);
    if (a == 0) return sf - 6;
    return sf + kLQ[a > kQMax ? kQMax : a];
}

inline int bucket7(int v) {
    if (v <= -12) return 0;
    if (v <= -6) return 1;
    if (v <= -2) return 2;
    if (v <= 2) return 3;
    if (v <= 6) return 4;
    if (v <= 11) return 5;
    return 6;
}

struct CoefContext {
    uint8_t feat[kNumFeatures];
    int acm;
};

// Build the causal context of coefficient k of one window. cur/p1/p2 are log-magnitudes in
// the window's own bin resolution (nbins = 1024 or 128).
inline void buildContext(const int16_t* cur, const int16_t* p1, const int16_t* p2, int k, int nbins,
                         int sf, bool isShort, bool role, CoefContext& c) {
    auto L = [&](const int16_t* a, int i) -> int { return (i < 0 || i >= nbins) ? kLMin : a[i]; };
    auto rel = [&](int v) -> uint8_t {
        if (v <= kLMin) return 0;
        int r = v - sf + 24;
        return (uint8_t)(r < 0 ? 0 : (r > 63 ? 63 : r));
    };
    int c1 = L(cur, k - 1), c2 = L(cur, k - 2), c34 = std::max(L(cur, k - 3), L(cur, k - 4));
    int q0 = L(p1, k), q1 = std::max(L(p1, k - 1), L(p1, k + 1)), q2 = std::max(L(p1, k - 2), L(p1, k + 2));
    int r0 = L(p2, k), r1 = std::max(L(p2, k - 1), L(p2, k + 1));
    int fpos = isShort ? (k * 8) / 16 : k / 16;
    c.feat[0] = rel(c1);
    c.feat[1] = rel(c2);
    c.feat[2] = rel(c34);
    c.feat[3] = rel(q0);
    c.feat[4] = rel(q1);
    c.feat[5] = rel(q2);
    c.feat[6] = rel(r0);
    c.feat[7] = rel(r1);
    c.feat[8] = (uint8_t)(fpos > 63 ? 63 : fpos);
    int s = sf - 96;
    c.feat[9] = (uint8_t)(s < 0 ? 0 : (s > 63 ? 63 : s));
    c.feat[10] = isShort ? 63 : 0;
    c.feat[11] = role ? 63 : 0;
    int a = std::max(c1, c2) - sf, p = std::max(q0, q1) - sf;
    if (std::max(c1, c2) <= kLMin) a = -100;
    if (std::max(q0, q1) <= kLMin) p = -100;
    int g = fpos < 8 ? 0 : (fpos < 24 ? 1 : 2);
    c.acm = ((bucket7(a) * 7 + bucket7(p)) * 3 + g) * 2 + (isShort ? 1 : 0);
}

// Optional hook used by the training-data extractor: sees every coded coefficient token.
struct TokenSink {
    virtual ~TokenSink() = default;
    virtual void token(const uint8_t* feat, int acm, int symbol) = 0;
};

template <class IO>
void codeMagnitude(IO& io, ChannelState& st, const CodingContext& cc, const CoefContext& ctx, int& q,
                   TokenSink* sink) {
    int a = std::abs(q);
    int m = a < kEsc ? a : kEsc;
    if (cc.mode == EM_ACM || cc.lm == nullptr) {
        io.sym(st.coef[ctx.acm], m);
    } else {
        uint16_t f[kAlphabet];
        cc.lm->predict(ctx.feat, f);
        if (cc.mode == EM_LM) {
            io.dist(f, kAlphabet, 32768, m);
        } else {  // EM_MIX: average of the static neural model and the adaptive context model
            const AdaptiveModel& am = st.coef[ctx.acm];
            const auto& af = am.freqs();
            uint32_t T = am.total(), tot = 0;
            uint16_t mix[kAlphabet];
            for (int i = 0; i < kAlphabet; i++) {
                uint32_t v = (f[i] + (uint32_t)af[i] * 32768u / T) >> 1;
                mix[i] = (uint16_t)(v < 1 ? 1 : v);
                tot += mix[i];
            }
            io.dist(mix, kAlphabet, tot, m);
            st.coef[ctx.acm].update(m);
        }
    }
    if (sink && IO::kEncoder) sink->token(ctx.feat, ctx.acm, m);
    if (m == kEsc) {
        // Exp-Golomb (order 0) with an adaptive unary prefix.
        int v = a - kEsc;
        int n = 0;
        if (IO::kEncoder) { while (((v + 1) >> (n + 1)) != 0) n++; }
        int nn = 0;
        while (true) {
            int bit = IO::kEncoder ? (nn < n ? 1 : 0) : 0;
            io.sym(st.esc[nn < 23 ? nn : 23], bit);
            if (!bit) break;
            nn++;
            if (nn > 13) throw DecodeError("escape code too long");
        }
        n = nn;
        int rest = IO::kEncoder ? (v + 1 - (1 << n)) : 0;
        if (n > 0) io.bits(rest, n);
        a = (1 << n) + rest - 1 + kEsc;
        if (a > kQMax) throw DecodeError("coefficient magnitude out of range");
    } else {
        a = m;
    }
    int sign = (q < 0) ? 1 : 0;
    if (a != 0) io.bits(sign, 1);
    q = sign ? -a : a;
}

inline int sfdCtx(int lastd) {
    int a = std::abs(lastd);
    return a == 0 ? 0 : (a <= 2 ? 1 : 2);
}

template <class IO>
void codeChannel(IO& io, ChannelFrame& cf, ChannelState& st, const CodingContext& cc,
                 const ElementFrame& ef, int chIndex, TokenSink* sink) {
    const bool isShort = cf.win == WIN_SHORT;
    const BandLayout& bl = isShort ? shortBands() : longBands();
    const int nwin = isShort ? kNumShort : 1;
    const int nbins = isShort ? kShortLen : kFrame;
    int16_t cur[kFrame];
    int16_t p1buf[kFrame], p2buf[kFrame];
    for (int j = 0; j < nwin; j++) {
        double pos0 = ioPos(io);
        // ---- band types and scale factors
        int prevIn = 3, predSf = cf.global_gain, predNf = cf.global_gain - 8, lastD = 0, lastN = 0;
        for (int b = 0; b < bl.nbands; b++) {
            if (b >= cf.max_band) { cf.band_type[j][b] = BT_ZERO; continue; }
            int prevCtx = isShort ? (j == 0 ? 3 : cf.band_type[j - 1][b]) : st.prev_bt[b];
            int t = cf.band_type[j][b];
            io.sym(st.bt[prevIn * 4 + prevCtx], t);
            cf.band_type[j][b] = (uint8_t)t;
            prevIn = t;
            if (t == BT_CODED || t == BT_NOISE) {
                int& pred = (t == BT_CODED) ? predSf : predNf;
                int& last = (t == BT_CODED) ? lastD : lastN;
                auto& models = (t == BT_CODED) ? st.sfd : st.nfd;
                int s = cf.sf[j][b] - pred + kSfDeltaMax;
                if (IO::kEncoder && (s < 0 || s > 2 * kSfDeltaMax)) throw std::logic_error("sf delta out of range");
                io.sym(models[sfdCtx(last)], s);
                int v = pred + s - kSfDeltaMax;
                if (v < 0 || v > 255) throw DecodeError("scale factor out of range");
                cf.sf[j][b] = (int16_t)v;
                last = s - kSfDeltaMax;
                pred = v;
            }
        }
        // ---- causal context arrays for this window
        const int16_t *p1, *p2;
        if (!isShort) {
            p1 = st.mem1;
            p2 = st.mem2;
        } else {
            auto down = [&](const int16_t* mem, int16_t* out) {
                for (int k = 0; k < kShortLen; k++) {
                    int m = kLMin;
                    for (int i = 0; i < 8; i++) m = std::max(m, (int)mem[8 * k + i]);
                    out[k] = (int16_t)(m <= kLMin ? kLMin : m - 6);
                }
            };
            if (j == 0) { down(st.mem1, p1buf); down(st.mem2, p2buf); p1 = p1buf; p2 = p2buf; }
            else if (j == 1) { down(st.mem1, p2buf); p1 = cur; p2 = p2buf; }
            else { p1 = cur + (j - 1) * kShortLen; p2 = cur + (j - 2) * kShortLen; }
        }
        double pos1 = ioPos(io);
        if (IO::kEncoder) {
            syntaxStats().side += pos1 - pos0;
            for (int b = 0; b < cf.max_band; b++) {
                int t = cf.band_type[j][b];
                (t == BT_CODED ? syntaxStats().coded : t == BT_NOISE ? syntaxStats().noise : syntaxStats().zero)++;
                if (t == BT_CODED) syntaxStats().ncoef += bl.edges[b + 1] - bl.edges[b];
            }
        }
        int16_t* cw = cur + j * kShortLen * (isShort ? 1 : 0);
        int16_t* qw = cf.q + (isShort ? j * kShortLen : 0);
        // ---- coefficients
        for (int b = 0; b < bl.nbands; b++) {
            int lo = bl.edges[b], hi = bl.edges[b + 1];
            int t = cf.band_type[j][b];
            if (t != BT_CODED) {
                int v = (t == BT_NOISE) ? cf.sf[j][b] : kLMin;
                for (int k = lo; k < hi; k++) { cw[k] = (int16_t)v; if (!IO::kEncoder) qw[k] = 0; }
                continue;
            }
            int sf = cf.sf[j][b];
            bool role = ef.pair && chIndex == 1 && (ef.ms_mode == 1 || (ef.ms_mode == 2 && ef.ms_flag[b]));
            for (int k = lo; k < hi; k++) {
                CoefContext ctx;
                buildContext(cw, p1, p2, k, nbins, sf, isShort, role, ctx);
                int q = qw[k];
                codeMagnitude(io, st, cc, ctx, q, sink);
                qw[k] = (int16_t)q;
                cw[k] = (int16_t)ellOf(q, sf);
            }
        }
        if (IO::kEncoder) syntaxStats().coef += ioPos(io) - pos1;
    }
    // ---- carry context to the next frame
    if (!isShort) {
        memcpy(st.mem2, st.mem1, sizeof(st.mem1));
        memcpy(st.mem1, cur, sizeof(cur));
        for (int b = 0; b < kMaxBands; b++) st.prev_bt[b] = b < bl.nbands ? cf.band_type[0][b] : 3;
    } else {
        auto up = [&](const int16_t* w, int16_t* mem) {
            for (int k = 0; k < kFrame; k++) {
                int v = w[k / 8];
                mem[k] = (int16_t)(v <= kLMin ? kLMin : v + 6);
            }
        };
        up(cur + 6 * kShortLen, st.mem2);
        up(cur + 7 * kShortLen, st.mem1);
        memset(st.prev_bt, 3, sizeof(st.prev_bt));
    }
}

template <class IO>
void codeElement(IO& io, ElementFrame& ef, ElementState& es, const CodingContext& cc, TokenSink* sink) {
    int w = ef.win;
    io.bits(w, 2);
    ef.win = (uint8_t)w;
    int nch = ef.pair ? 2 : 1;
    const int nb = (w == WIN_SHORT) ? shortBands().nbands : longBands().nbands;
    for (int c = 0; c < nch; c++) {
        ChannelFrame& cf = ef.ch[c];
        cf.win = (uint8_t)w;
        io.bits(cf.global_gain, 8);
        io.bits(cf.max_band, 6);
        io.bits(cf.nf_inband, 3);
        if (cf.max_band > nb) throw DecodeError("max_band out of range");
    }
    if (ef.pair) {
        io.bits(ef.ms_mode, 2);
        if (ef.ms_mode == 3) throw DecodeError("bad ms_mode");
        int mb = std::max(ef.ch[0].max_band, ef.ch[1].max_band);
        int prev = 0;
        for (int b = 0; b < nb; b++) {
            if (ef.ms_mode == 2 && b < mb) {
                int f = ef.ms_flag[b];
                io.sym(es.msflag[prev], f);
                ef.ms_flag[b] = (uint8_t)f;
                prev = f;
            } else {
                ef.ms_flag[b] = (uint8_t)(ef.ms_mode == 1);
            }
        }
    }
    for (int c = 0; c < nch; c++) codeChannel(io, ef.ch[c], es.ch[c], cc, ef, c, sink);
}

// Enhancement layer `layer` (1-based): ternary refinement of every coefficient of every coded band.
template <class IO>
void codeRefinement(IO& io, ElementFrame& ef, ElementState& es, int layer) {
    int nch = ef.pair ? 2 : 1;
    for (int c = 0; c < nch; c++) {
        ChannelFrame& cf = ef.ch[c];
        ChannelState& st = es.ch[c];
        bool isShort = cf.win == WIN_SHORT;
        const BandLayout& bl = isShort ? shortBands() : longBands();
        int nwin = isShort ? kNumShort : 1;
        for (int j = 0; j < nwin; j++) {
            for (int b = 0; b < cf.max_band; b++) {
                if (cf.band_type[j][b] != BT_CODED) continue;
                for (int k = bl.edges[b]; k < bl.edges[b + 1]; k++) {
                    int idx = (isShort ? j * kShortLen : 0) + k;
                    int m = std::abs(cf.q[idx]);
                    if (m > 2) m = 2;
                    int fpos = isShort ? k / 2 : k / 16;
                    int g = fpos < 8 ? 0 : (fpos < 24 ? 1 : 2);
                    int s = cf.ref[layer - 1][idx] + 1;
                    io.sym(st.ref[(layer - 1) * 9 + m * 3 + g], s);
                    cf.ref[layer - 1][idx] = (int8_t)(s - 1);
                }
            }
        }
    }
}

}  // namespace ancle
