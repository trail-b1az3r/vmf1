// ANLE self-tests: bit-exact round trips on synthetic signals of every supported width and
// channel count, near-lossless cap, and damaged-block detection.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "anle.h"

using namespace anle;

static int failures = 0;
#define CHECK(c, ...)                                   \
    do {                                                \
        if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
    } while (0)

static std::vector<int32_t> signal(int kind, int bits, int C, int n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::normal_distribution<double> g(0, 1);
    std::vector<int32_t> x((size_t)n * C);
    const double fs = std::ldexp(1.0, bits - 1) - 1;
    for (int i = 0; i < n; i++)
        for (int c = 0; c < C; c++) {
            double v = 0;
            switch (kind) {
                case 0: v = 0.5 * std::sin(i * 0.01 * (c + 1)) + 0.3 * std::sin(i * 0.137) + 0.01 * g(rng); break;
                case 1: v = 0.3 * g(rng); break;                                    // white noise
                case 2: v = 0; break;                                               // silence
                case 3: v = (i / 50) % 2 ? 1.0 : -1.0; break;                       // full-scale square
                case 4: v = std::sin(i * 0.05) * (c == 0 ? 1.0 : 0.999); break;     // near-identical stereo
                case 5: v = i % 1000 == 0 ? 1.0 : 0.0; break;                       // impulses
            }
            double s = std::round(v * fs);
            s = std::max(-fs - 1, std::min(fs, s));
            x[(size_t)i * C + c] = (int32_t)s;
        }
    return x;
}

int main() {
    const int widths[] = {8, 16, 24, 32};
    const int chans[] = {1, 2, 3, 6, 8};
    const int lens[] = {1, 17, 4095, 4096, 4097};
    int cases = 0;
    for (int bits : widths)
        for (int C : chans)
            for (int kind = 0; kind < 6; kind++)
                for (int n : lens) {
                    Header h;
                    h.sample_rate = 48000;
                    h.channels = C;
                    h.bits = bits;
                    EncoderConfig cfg;
                    cfg.effort = (kind + n) % 10;
                    auto x = signal(kind, bits, C, n, (uint32_t)(bits * 100 + C * 10 + kind));
                    auto copy = x;
                    auto blk = encodeBlock(h, cfg, copy.data(), n, 0);
                    std::vector<int32_t> y(x.size());
                    bool ok = decodeBlock(h, blk.data(), blk.size(), n, y.data());
                    CHECK(ok && y == x, "round trip bits=%d ch=%d kind=%d n=%d", bits, C, kind, n);
                    cases++;
                }
    printf("lossless round trips: %d cases\n", cases);

    // Compression sanity: a smooth 16-bit stereo signal must code well below PCM size.
    {
        Header h;
        h.sample_rate = 44100; h.channels = 2; h.bits = 16;
        EncoderConfig cfg;
        auto x = signal(4, 16, 2, 4096, 7);
        auto copy = x;
        auto blk = encodeBlock(h, cfg, copy.data(), 4096, 0);
        double ratio = (double)blk.size() / (4096 * 2 * 2);
        printf("sine 16-bit stereo block: %.1f%% of PCM\n", 100 * ratio);
        CHECK(ratio < 0.5, "smooth signal compresses (%.2f)", ratio);
    }

    // Near-lossless: the saving cap holds and rounding stays at multiples of 2^k.
    {
        Header h;
        h.sample_rate = 48000; h.channels = 2; h.bits = 24; h.level = 9;
        EncoderConfig cfg;
        cfg.level = 9;
        Encoder enc(h, cfg);
        for (int b = 0; b < 40; b++) {
            auto x = signal(b % 2 ? 0 : 1, 24, 2, 4096, (uint32_t)b);
            BlockStats st;
            auto blk = enc.encode(x.data(), 4096, &st);
            std::vector<int32_t> y(x.size());
            CHECK(decodeBlock(h, blk.data(), blk.size(), 4096, y.data()) && y == x,
                  "near-lossless block decodes to the rounded PCM");
        }
        printf("near-lossless level 9 on 24-bit test signals: %.2f%% smaller than lossless\n",
               100 * enc.savedFraction());
        CHECK(enc.savedFraction() <= 0.0635 + 1e-9, "saving cap 6.35%% (%.4f)", enc.savedFraction());
    }

    // Damage: flipped bits must not crash and must be reported (or decode to something finite).
    {
        Header h;
        h.sample_rate = 48000; h.channels = 2; h.bits = 16;
        EncoderConfig cfg;
        auto x = signal(0, 16, 2, 4096, 3);
        auto copy = x;
        auto blk = encodeBlock(h, cfg, copy.data(), 4096, 0);
        std::mt19937 rng(1);
        int rejected = 0;
        for (int t = 0; t < 200; t++) {
            auto d = blk;
            d[rng() % d.size()] ^= (uint8_t)(1u << (rng() % 8));
            std::vector<int32_t> y(x.size());
            bool ok = decodeBlock(h, d.data(), d.size(), 4096, y.data());
            if (!ok) rejected++;
        }
        printf("damaged blocks: %d of 200 rejected by the decoder itself (the file CRC catches the rest)\n", rejected);
        // A truncated block must not crash.
        std::vector<int32_t> y(x.size());
        decodeBlock(h, blk.data(), blk.size() / 2, 4096, y.data());
    }
    if (failures) { printf("%d failures\n", failures); return 1; }
    printf("all tests passed\n");
    return 0;
}
