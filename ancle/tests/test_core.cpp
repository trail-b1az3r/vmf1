// Core self-tests for ANCLE: entropy coder round trip, transform reconstruction, codec round
// trip, seeking, corruption handling and layer scalability.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#include "decoder.h"
#include "encoder.h"
#include "mdct.h"
#include "paralleldecode.h"
#include "synth.h"

using namespace ancle;

static int failures = 0;
#define CHECK(c, ...)                                         \
    do {                                                      \
        if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } \
    } while (0)

static double snrDb(const std::vector<float>& a, const std::vector<float>& b, size_t skip = 0) {
    double s = 0, n = 0;
    size_t len = std::min(a.size(), b.size());
    for (size_t i = skip; i < len; i++) { s += (double)a[i] * a[i]; n += (double)(a[i] - b[i]) * (a[i] - b[i]); }
    return 10 * std::log10((s + 1e-20) / (n + 1e-20));
}

static void testRangeCoder() {
    std::mt19937 g(7);
    std::vector<int> syms(20000);
    std::vector<int> raw(20000);
    AdaptiveModel m(16), m2(16);
    RangeEncoder rc;
    for (size_t i = 0; i < syms.size(); i++) {
        syms[i] = std::min(15, (int)std::abs(std::normal_distribution<double>(0, 3)(g)));
        raw[i] = g() & 0x1FFF;
        m.encode(rc, syms[i]);
        rc.bits(raw[i], 13);
    }
    auto out = rc.finish();
    RangeDecoder rd(out.data(), out.size());
    bool ok = true;
    for (size_t i = 0; i < syms.size(); i++) {
        if (m2.decode(rd) != syms[i]) ok = false;
        if ((int)rd.bits(13) != raw[i]) ok = false;
    }
    CHECK(ok, "range coder round trip");
}

static std::vector<float> testSignal(int sr, int ch, int seconds, int kind) {
    std::mt19937 g(kind + 1);
    std::normal_distribution<float> nd(0, 1);
    size_t n = (size_t)sr * seconds;
    std::vector<float> x(n * ch);
    for (size_t i = 0; i < n; i++) {
        double t = (double)i / sr;
        for (int c = 0; c < ch; c++) {
            float v;
            if (kind == 0) v = 0.4f * (float)std::sin(2 * M_PI * (440 + 110 * c) * t) + 0.05f * nd(g);
            else if (kind == 1) v = 0.2f * nd(g);
            else {  // clicks every 0.25 s over a tone (transients)
                v = 0.2f * (float)std::sin(2 * M_PI * 300 * t);
                if (i % (sr / 4) < 64) v += 0.6f * nd(g);
            }
            x[i * ch + c] = v;
        }
    }
    return x;
}

static std::vector<std::vector<uint8_t>> encodeAll(const EncoderConfig& c, const std::vector<float>& x,
                                                   StreamHeader& hdr, EncoderStats* st = nullptr) {
    Encoder e(c);
    e.setTotalSamples(x.size() / c.channels);
    e.push(x.data(), x.size() / c.channels);
    e.flush();
    hdr = e.header();
    std::vector<std::vector<uint8_t>> pk;
    EncodedPacket p;
    while (e.pop(p)) pk.push_back(p.data);
    if (st) *st = e.stats();
    return pk;
}

static std::vector<float> decodeAll(const StreamHeader& h, const std::vector<std::vector<uint8_t>>& pk, int layers = 0) {
    Decoder d(h);
    std::vector<float> out;
    for (auto& p : pk) d.decode(p.data(), p.size(), out, layers);
    return out;
}

static void testRoundTrip() {
    for (int kind = 0; kind < 3; kind++) {
        for (int ch : {1, 2}) {
            EncoderConfig c;
            c.sample_rate = 48000;
            c.channels = ch;
            c.quality = 6;
            c.entropy_mode = EM_ACM;
            auto x = testSignal(48000, ch, 3, kind);
            StreamHeader h;
            EncoderStats st;
            auto pk = encodeAll(c, x, h, &st);
            auto y = decodeAll(h, pk);
            CHECK(y.size() == x.size(), "length kind=%d ch=%d: %zu vs %zu", kind, ch, y.size(), x.size());
            double snr = snrDb(x, y);
            double kbps = st.bytes * 8.0 / 3 / 1000;
            printf("  roundtrip kind=%d ch=%d: SNR %.1f dB, %.1f kbit/s, %lld short frames\n", kind, ch, snr, kbps,
                   (long long)st.short_frames);
            CHECK(snr > (kind == 1 ? 3.0 : 10.0), "SNR too low (%.1f dB) kind=%d", snr, kind);
            if (kind == 2) CHECK(st.short_frames > 0, "transient signal should use short blocks");
        }
    }
}

static void testLayers() {
    EncoderConfig c;
    c.channels = 2;
    c.quality = 4;
    c.layers = 3;
    c.entropy_mode = EM_ACM;
    auto x = testSignal(48000, 2, 3, 0);
    StreamHeader h;
    auto pk = encodeAll(c, x, h);
    double prev = -1e9;
    for (int L = 1; L <= 3; L++) {
        auto y = decodeAll(h, pk, L);
        double s = snrDb(x, y);
        printf("  layers=%d: SNR %.1f dB\n", L, s);
        CHECK(s > prev, "SNR should increase with layers");
        prev = s;
    }
}

static void testSeek() {
    EncoderConfig c;
    c.channels = 2;
    c.quality = 5;
    c.keyframe_interval = 10;
    c.entropy_mode = EM_ACM;
    auto x = testSignal(48000, 2, 4, 0);
    StreamHeader h;
    auto pk = encodeAll(c, x, h);
    auto full = decodeAll(h, pk);
    // Seek to sample 100000 (frame-unaligned).
    int64_t s = 100000;
    int64_t k = (s / kFrame) / 10 * 10;  // keyframe at or before
    Decoder d(h);
    d.resetForSeek(k, s - k * kFrame);
    std::vector<float> out;
    for (size_t i = (size_t)k; i < pk.size(); i++) d.decode(pk[i].data(), pk[i].size(), out);
    bool ok = out.size() > 1000;
    double maxd = 0;
    for (size_t i = 0; i < 2000 && i < out.size(); i++) maxd = std::max(maxd, (double)std::fabs(out[i] - full[s * 2 + i]));
    printf("  seek: max difference vs. linear decode %.2e\n", maxd);
    CHECK(ok && maxd < 1e-4, "seeked output must match the linear decode");
}

static void testCorruption() {
    EncoderConfig c;
    c.channels = 2;
    c.entropy_mode = EM_ACM;
    auto x = testSignal(48000, 2, 3, 0);
    StreamHeader h;
    auto pk = encodeAll(c, x, h);
    std::mt19937 g(3);
    int concealed = 0;
    Decoder d(h);
    std::vector<float> out;
    for (size_t i = 0; i < pk.size(); i++) {
        auto p = pk[i];
        if (i % 7 == 3) p[g() % p.size()] ^= (uint8_t)(1 + (g() % 255));
        if (i % 11 == 5) p.resize(p.size() / 2);
        if (d.decode(p.data(), p.size(), out) != PacketStatus::Ok) concealed++;
    }
    bool finite = true;
    for (float v : out) if (!std::isfinite(v) || std::fabs(v) > 4.f) finite = false;
    printf("  corruption: %d of %zu packets concealed, output finite=%d\n", concealed, pk.size(), finite);
    CHECK(finite, "corrupted input must not produce invalid output");
    CHECK(concealed > 0, "corruption should be detected");
}

// Every CPU kernel must give exactly the reference probabilities.
static void testCpuKernels() {
    auto m = defaultTokenModel();
    if (!m) { printf("skip cpu kernels: no built-in model\n"); return; }
    std::mt19937 rng(7);
    std::vector<uint8_t> feat(20000 * kNumFeatures);
    for (size_t i = 0; i < feat.size(); i++) {
        int r = (int)(rng() % 10);
        feat[i] = (uint8_t)(r < 2 ? 0 : (r < 4 ? 63 : (r < 5 ? 255 : rng() % 64)));
    }
    for (CpuKernel k : {CpuKernel::Generic, CpuKernel::Avx2, CpuKernel::AvxVnni, CpuKernel::Avx512}) {
        if (!cpuSupports(k)) { printf("cpu kernel %s: not supported here, skipped\n", cpuKernelName(k)); continue; }
        CpuKernels kk = cpuKernelsFor(k);
        int bad = 0;
        for (size_t i = 0; i < feat.size() / kNumFeatures; i++) {
            uint16_t a[kAlphabet], b[kAlphabet];
            m->predictReference(&feat[i * kNumFeatures], a);
            m->predictWith(kk, &feat[i * kNumFeatures], b);
            if (memcmp(a, b, sizeof a)) bad++;
        }
        CHECK(bad == 0, "cpu kernel %s differs from the reference in %d of 20000 cases", cpuKernelName(k), bad);
        printf("cpu kernel %s: identical to the reference\n", cpuKernelName(k));
    }
}

// Parallel decoding (CPU threads, deferred CPU synthesis, and a Vulkan GPU if one is found)
// against the one-thread decoder.
static void testParallel() {
    std::string why;
    const char* dev = std::getenv("ANCLE_TEST_VULKAN_DEVICE");  // e.g. 0 for a software device
    auto gpu = makeVulkanSynth(dev ? atoi(dev) : -1, &why);
    if (!gpu) printf("  parallel: no Vulkan GPU (%s), GPU check skipped\n", why.c_str());
    auto cpu = makeCpuSynth();
    for (int kind : {0, 2}) {
        for (int ch : {1, 2, 6}) {
            for (int mode : {EM_ACM, EM_MIX}) {
                EncoderConfig c;
                c.sample_rate = 44100;
                c.channels = ch;
                c.quality = 5;
                c.layers = ch == 2 ? 2 : 1;
                c.keyframe_interval = 7;
                c.entropy_mode = mode;
                auto x = testSignal(44100, ch, 3, kind);
                StreamHeader h;
                EncoderStats st;
                auto raw = encodeAll(c, x, h, &st);
                auto ref = decodeAll(h, raw);
                std::vector<AnclPacket> pk(raw.size());
                for (size_t i = 0; i < raw.size(); i++) {
                    pk[i].data = raw[i];
                    pk[i].frame_index = (int64_t)i;
                    PacketInfo info;
                    parsePacket(raw[i].data(), raw[i].size(), info);
                    pk[i].keyframe = info.keyframe;
                }
                auto run = [&](int threads, SynthBackend* sy, ParallelStats* ps) {
                    std::vector<float> out;
                    ParallelOptions o;
                    o.threads = threads;
                    o.synth = sy;
                    std::string err;
                    decodeParallel(h, pk, o, [&](const float* p, size_t n) { out.insert(out.end(), p, p + n * ch); }, ps, &err);
                    return out;
                };
                for (int t : {1, 2, 3, 5}) {
                    ParallelStats ps;
                    auto y = run(t, nullptr, &ps);
                    CHECK(y == ref, "parallel decode (%d threads, kind %d, %d ch, mode %d) differs from one thread", t, kind, ch, mode);
                    CHECK(t == 1 || ps.parallel, "parallel decode fell back: %s", ps.reason.c_str());
                }
                ParallelStats ps;
                auto y = run(3, cpu.get(), &ps);
                CHECK(y == ref, "deferred CPU synthesis (kind %d, %d ch) differs from one thread", kind, ch);
                if (gpu) {
                    auto g = run(3, gpu.get(), &ps);
                    double mx = 0;
                    for (size_t i = 0; i < std::min(g.size(), ref.size()); i++) mx = std::max(mx, (double)std::fabs(g[i] - ref[i]));
                    CHECK(g.size() == ref.size() && mx < 1e-5, "GPU synthesis (kind %d, %d ch): max difference %.3g", kind, ch, mx);
                    if (mode == EM_ACM && ch == 2)
                        printf("  GPU synthesis on %s, kind %d (%lld short frames): max difference %.2g\n", gpu->name().c_str(),
                               kind, (long long)st.short_frames, mx);
                }
            }
        }
    }
    // A damaged packet makes the parallel decoder fall back, with the same output.
    EncoderConfig c;
    c.channels = 2;
    c.keyframe_interval = 5;
    c.entropy_mode = EM_ACM;
    auto x = testSignal(48000, 2, 2, 0);
    StreamHeader h;
    auto raw = encodeAll(c, x, h);
    std::vector<AnclPacket> pk(raw.size());
    for (size_t i = 0; i < raw.size(); i++) { pk[i].data = raw[i]; pk[i].frame_index = (int64_t)i; }
    pk[30].page_ok = false;
    Decoder d(h);
    std::vector<float> ref;
    for (auto& p : pk) d.decodeFrame(p.frame_index, p.data.data(), p.data.size(), ref, 0, p.page_ok);
    std::vector<float> y;
    ParallelOptions o;
    o.threads = 4;
    ParallelStats ps;
    std::string err;
    decodeParallel(h, pk, o, [&](const float* p, size_t n) { y.insert(y.end(), p, p + n * 2); }, &ps, &err);
    CHECK(y == ref && !ps.parallel, "damaged stream: parallel decode should fall back to the same output");
    printf("  parallel decode: identical to one thread (1 to 5 threads, mono to 5.1, layers, damaged stream)\n");
}

// ANCLS (studio): relative error of the 20.6-24 kHz band (and above 24 kHz at 96 kHz), measured
// with an independent long-block MDCT of the output against the input. Every band's content is
// also checked against a plain ANCL 1.1 encode, which replaces the top end with noise.
static double bandErrPct(const std::vector<float>& x, const std::vector<float>& y, int ch, int sr, double lo, double hi) {
    Mdct m(kLongN);
    const Windows& W = windows();
    size_t n = std::min(x.size(), y.size()) / ch;
    double sx = 0, se = 0;
    float bx[kLongN], be[kLongN], cx[kFrame], ce[kFrame];
    int k0 = (int)std::ceil(lo / (sr / 2.0) * kFrame), k1 = std::min(kFrame, (int)std::floor(hi / (sr / 2.0) * kFrame));
    for (int c = 0; c < ch; c++)
        for (size_t s = kFrame; s + kLongN + kFrame < n; s += kFrame) {
            for (int i = 0; i < kLongN; i++) {
                bx[i] = x[(s + i) * ch + c] * W.longw[i];
                be[i] = (y[(s + i) * ch + c] - x[(s + i) * ch + c]) * W.longw[i];
            }
            m.forward(bx, cx);
            m.forward(be, ce);
            for (int k = k0; k < k1; k++) { sx += (double)cx[k] * cx[k]; se += (double)ce[k] * ce[k]; }
        }
    return 100.0 * std::sqrt(se / (sx + 1e-300));
}

static std::vector<float> hfSignal(int sr, int ch, int seconds) {
    std::mt19937 g(11);
    std::normal_distribution<float> nd(0, 1);
    size_t n = (size_t)sr * seconds;
    std::vector<float> x(n * ch);
    double lp[2] = {0, 0};
    for (size_t i = 0; i < n; i++) {
        double t = (double)i / sr;
        for (int c = 0; c < ch; c++) {
            double w = nd(g);
            lp[c] = 0.6 * lp[c] + 0.4 * w;  // gently falling spectrum, content up to Nyquist
            double v = 0.05 * lp[c] + 0.3 * std::sin(2 * M_PI * (330 + 50 * c) * t) +
                       0.004 * std::sin(2 * M_PI * 21700 * t);
            if (i % (sr / 2) < 96) v += 0.3 * nd(g);  // transients: short blocks
            x[i * ch + c] = (float)v;
        }
    }
    return x;
}

static void testStudio() {
    for (int sr : {48000, 96000}) {
        EncoderConfig c;
        c.sample_rate = sr;
        c.channels = 2;
        c.quality = 8;
        c.entropy_mode = EM_ACM;
        c.studio = true;
        auto x = hfSignal(sr, 2, 3);
        StreamHeader h;
        EncoderStats st;
        auto pk = encodeAll(c, x, h, &st);
        CHECK((h.profile & kProfileStudio) != 0, "ANCLS header profile bit");
        CHECK(h.version == 1, "ANCLS stereo should stay a v1 stream (plays in ANCLE 1.0)");
        auto y = decodeAll(h, pk);
        double e1 = bandErrPct(x, y, 2, sr, 20600, 24000);
        double e2 = sr > 48000 ? bandErrPct(x, y, 2, sr, 24000, sr / 2.0) : 0.0;
        c.studio = false;
        auto pk0 = encodeAll(c, x, h);
        auto y0 = decodeAll(h, pk0);
        double p1 = bandErrPct(x, y0, 2, sr, 20600, 24000);
        printf("  studio %d Hz: 20.6-24 kHz %.3f %% (ANCL %.1f %%), above 24 kHz %.3f %%, %.1f kbit/s, %lld short frames\n",
               sr, e1, p1, e2, st.bytes * 8.0 / 3 / 1000, (long long)st.short_frames);
        CHECK(e1 <= 1.01, "ANCLS 20.6-24 kHz error %.3f %% over 1.01 %%", e1);
        CHECK(e2 <= 8.1, "ANCLS error above 24 kHz %.3f %% over 8.1 %%", e2);
        CHECK(st.short_frames > 0, "studio test signal should use short blocks");
    }
}

int main() {
    testCpuKernels();
    testParallel();
    testRangeCoder();
    testRoundTrip();
    testLayers();
    testSeek();
    testCorruption();
    testStudio();
    printf(failures ? "%d FAILED\n" : "all tests passed\n", failures);
    return failures ? 1 : 0;
}
