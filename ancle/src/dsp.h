// Windows and helpers shared by the encoder and the decoder.
#pragma once
#include <cmath>
#include <vector>

#include "codec.h"
#include "mdct.h"

namespace ancle {

struct Windows {
    float longw[kLongN];
    float shortw[2 * kShortLen];
    Windows() {
        const double pi = 3.14159265358979323846;
        for (int n = 0; n < kLongN; n++) longw[n] = (float)std::sin(pi * (n + 0.5) / kLongN);
        for (int n = 0; n < 2 * kShortLen; n++) shortw[n] = (float)std::sin(pi * (n + 0.5) / (2 * kShortLen));
    }
    // Full 2048-sample window for a long-type block (LONG, START, STOP).
    void longType(int seq, float* w) const {
        bool leftShort = (seq == WIN_STOP || seq == WIN_SHORT);
        bool rightShort = (seq == WIN_START || seq == WIN_SHORT);
        for (int n = 0; n < kFrame; n++) {
            if (!leftShort) w[n] = longw[n];
            else if (n < 448) w[n] = 0.f;
            else if (n < 576) w[n] = shortw[n - 448];
            else w[n] = 1.f;
        }
        for (int n = kFrame; n < kLongN; n++) {
            if (!rightShort) w[n] = longw[n];
            else if (n < 1472) w[n] = 1.f;
            else if (n < 1600) w[n] = shortw[n - 1472 + kShortLen];
            else w[n] = 0.f;
        }
    }
};

const Windows& windows();

inline double stepOf(int sf) { return std::pow(2.0, (sf - kSfOffset) / 4.0); }

// |q|^(4/3) table (floating point; only used for reconstruction, not for entropy coding).
const std::vector<float>& pow43();

struct Lcg {
    uint32_t s = 0x12345678u;
    float next() {  // uniform in [-1, 1)
        s = s * 1664525u + 1013904223u;
        return (float)((int32_t)s) * (1.0f / 2147483648.0f);
    }
};

}  // namespace ancle
