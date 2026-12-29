// Near-lossless analysis: how many low bits of a block can be rounded away while the rounding
// noise stays under the masking threshold everywhere in the block.
//
// Rounding to multiples of 2^k adds noise of power (2^k)^2 / 12 per sample, spread evenly over
// frequency. For each 2048-sample segment (Hann window, hop 1024) and channel, the signal's
// energy per critical band gives a masking threshold (Bark spreading, -27 dB/Bark towards lower
// and -12 dB/Bark towards higher frequencies, minus a safety offset that shrinks with the level),
// floored by the absolute threshold of hearing at a playback level where full scale is 100 dB SPL.
// k is the largest value whose noise stays under the threshold in every band of every segment.
#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

#include "anle.h"

namespace anle {

namespace {

constexpr int N = 2048;

void fft(std::vector<std::complex<double>>& a) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = -2 * M_PI / (double)len;
        std::complex<double> wl(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < n; i += len) {
            std::complex<double> w(1);
            for (size_t k = 0; k < len / 2; k++) {
                auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

double bark(double f) { return 13.0 * std::atan(0.00076 * f) + 3.5 * std::atan((f / 7500.0) * (f / 7500.0)); }

double athDb(double f) {  // Terhardt, dB SPL
    f = std::max(f, 20.0) / 1000.0;
    return 3.64 * std::pow(f, -0.8) - 6.5 * std::exp(-0.6 * (f - 3.3) * (f - 3.3)) + 1e-3 * std::pow(f, 4);
}

struct Bands {
    std::vector<int> lo, hi;    // bin ranges
    std::vector<double> z, ath; // centre in Bark, ATH energy for a full-scale reference
};

Bands makeBands(uint32_t fs, double sumW2, double fullScale) {
    Bands b;
    const double binHz = (double)fs / N;
    int k = 1;
    while (k < N / 2) {
        double z0 = bark(k * binHz);
        int e = k + 1;
        while (e < N / 2 && bark(e * binHz) - z0 < 0.5) e++;
        b.lo.push_back(k);
        b.hi.push_back(e);
        double fc = (k + e) * 0.5 * binHz;
        b.z.push_back(bark(fc));
        // A sine at the threshold of hearing: amplitude relative to full scale (100 dB SPL).
        double amin = 1e9;
        for (int i = k; i < e; i++) amin = std::min(amin, athDb((i + 0.5) * binHz));
        double A = fullScale * std::pow(10.0, (amin - 100.0) / 20.0);
        b.ath.push_back(N * A * A / 4.0 * sumW2);
        k = e;
    }
    return b;
}

}  // namespace

int maskedRoundBits(const Header& h, const int32_t* pcm, int frames, int level) {
    if (level <= 0 || frames < N) return 0;
    const int C = h.channels;
    std::vector<double> win(N);
    double sumW2 = 0;
    for (int i = 0; i < N; i++) {
        win[i] = 0.5 - 0.5 * std::cos(2 * M_PI * (i + 0.5) / N);
        sumW2 += win[i] * win[i];
    }
    const double fullScale = std::ldexp(1.0, h.bits - 1);
    static thread_local std::vector<Bands> cache;
    static thread_local std::vector<uint32_t> cacheKey;
    Bands* B = nullptr;
    uint32_t key = h.sample_rate * 64u + (uint32_t)h.bits;
    for (size_t i = 0; i < cacheKey.size(); i++)
        if (cacheKey[i] == key) B = &cache[i];
    if (!B) {
        cache.push_back(makeBands(h.sample_rate, sumW2, fullScale));
        cacheKey.push_back(key);
        B = &cache.back();
    }
    const int nb = (int)B->z.size();
    const double offsetDb = 26.0 - 1.2 * std::min(9, level);  // level 9: 15.2 dB below the masker
    const double off = std::pow(10.0, -offsetDb / 10.0);
    double minRatio = 1e300;  // min over bands of threshold / noise-per-unit
    std::vector<std::complex<double>> X(N);
    std::vector<double> E(nb), T(nb);
    for (int c = 0; c < C; c++) {
        for (int start = 0; start + N <= frames; start += N / 2) {
            for (int i = 0; i < N; i++) X[i] = (double)pcm[(size_t)(start + i) * C + c] * win[i];
            fft(X);
            for (int b = 0; b < nb; b++) {
                double s = 0;
                for (int k = B->lo[b]; k < B->hi[b]; k++) s += std::norm(X[k]);
                E[b] = s;
            }
            for (int i = 0; i < nb; i++) {
                double t = 0;
                for (int j = 0; j < nb; j++) {
                    double dz = B->z[i] - B->z[j];
                    double att = dz >= 0 ? -12.0 * dz : 27.0 * dz;  // dB
                    if (att < -60) continue;
                    t = std::max(t, E[j] * std::pow(10.0, att / 10.0));
                }
                T[i] = std::max(t * off, B->ath[i]);
                // noise in band i for unit step: nbins * sumW2 / 12
                double unit = (B->hi[i] - B->lo[i]) * sumW2 / 12.0;
                minRatio = std::min(minRatio, T[i] / unit);
            }
        }
    }
    if (!(minRatio > 1.0)) return 0;
    // (2^k)^2 <= minRatio
    int k = (int)std::floor(0.5 * std::log2(minRatio));
    return std::max(0, std::min(k, h.bits - 4));
}

}  // namespace anle
