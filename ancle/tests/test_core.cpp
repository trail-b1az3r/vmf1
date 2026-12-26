// Core self-tests for ANCLE: entropy coder round trip, transform reconstruction, codec round
// trip, seeking, corruption handling and layer scalability.
#include <cmath>
#include <cstdio>
#include <random>

#include "decoder.h"
#include "encoder.h"
#include "mdct.h"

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

int main() {
    testRangeCoder();
    testRoundTrip();
    testLayers();
    testSeek();
    testCorruption();
    printf(failures ? "%d FAILED\n" : "all tests passed\n", failures);
    return failures ? 1 : 0;
}
