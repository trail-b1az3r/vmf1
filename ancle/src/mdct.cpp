#include "mdct.h"

#include <cmath>

namespace ancle {

static const double kPi = 3.14159265358979323846;

Mdct::Mdct(int n) : n_(n), m_(n / 2) {
    int h = m_ / 2;  // FFT length
    tw_pre_.resize(h);
    tw_post_.resize(h);
    for (int i = 0; i < h; i++) {
        tw_pre_[i] = std::polar(1.0, -kPi * i / m_);
        tw_post_[i] = std::polar(1.0, -kPi * (i + 0.25) / m_);
    }
    roots_.resize(h);
    for (int i = 0; i < h; i++) roots_[i] = std::polar(1.0, -2.0 * kPi * i / h);
    rev_.resize(h);
    int bits = 0;
    while ((1 << bits) < h) bits++;
    for (int i = 0; i < h; i++) {
        int r = 0;
        for (int b = 0; b < bits; b++) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
        rev_[i] = r;
    }
    buf_.resize(h);
    z_.resize(m_);
    y_.resize(m_);
}

void Mdct::fft(std::complex<double>* a) {
    int h = m_ / 2;
    for (int i = 0; i < h; i++) if (i < rev_[i]) std::swap(a[i], a[rev_[i]]);
    for (int len = 2; len <= h; len <<= 1) {
        int step = h / len;
        for (int i = 0; i < h; i += len) {
            for (int j = 0; j < len / 2; j++) {
                std::complex<double> w = roots_[j * step];
                std::complex<double> u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
            }
        }
    }
}

// Orthonormal DCT-IV: X[k] = sqrt(2/M) * sum z[n] cos(pi/M (n+1/2)(k+1/2)).
void Mdct::dct4(const float* in, float* out) {
    int M = m_, h = M / 2;
    for (int i = 0; i < h; i++) {
        buf_[i] = std::complex<double>(in[2 * i], in[M - 1 - 2 * i]) * tw_pre_[i];
    }
    fft(buf_.data());
    double scale = std::sqrt(2.0 / M);
    for (int k = 0; k < h; k++) {
        std::complex<double> c = buf_[k] * tw_post_[k];
        out[2 * k] = (float)(c.real() * scale);
        out[M - 1 - 2 * k] = (float)(-c.imag() * scale);
    }
}

void Mdct::forward(const float* x, float* out) {
    int N = n_, N4 = N / 4;
    for (int n = 0; n < N4; n++) z_[n] = -x[3 * N4 - 1 - n] - x[3 * N4 + n];
    for (int n = N4; n < 2 * N4; n++) z_[n] = x[n - N4] - x[3 * N4 - 1 - n];
    dct4(z_.data(), out);
}

void Mdct::inverse(const float* in, float* y) {
    int N = n_, N4 = N / 4;
    dct4(in, z_.data());
    for (int n = 0; n < N; n++) y[n] = 0.f;
    for (int n = 0; n < N4; n++) {
        y[3 * N4 - 1 - n] -= z_[n];
        y[3 * N4 + n] -= z_[n];
    }
    for (int n = N4; n < 2 * N4; n++) {
        y[n - N4] += z_[n];
        y[3 * N4 - 1 - n] -= z_[n];
    }
}

}  // namespace ancle
