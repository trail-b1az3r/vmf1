// MDCT / IMDCT via a DCT-IV computed with an N/4-point complex FFT.
#pragma once
#include <complex>
#include <vector>

namespace ancle {

class Mdct {
public:
    // n = window length (2048 for long blocks, 256 for short blocks); produces n/2 coefficients.
    explicit Mdct(int n);
    int size() const { return n_; }
    // in: n windowed time samples. out: n/2 coefficients (orthonormal scaling).
    void forward(const float* in, float* out);
    // in: n/2 coefficients. out: n time samples (to be windowed and overlap-added).
    void inverse(const float* in, float* out);

private:
    void dct4(const float* in, float* out);  // length m = n/2, orthonormal
    void fft(std::complex<double>* a);       // length m/2, in place
    int n_, m_;
    std::vector<std::complex<double>> tw_pre_, tw_post_, roots_, buf_;
    std::vector<int> rev_;
    std::vector<float> z_, y_;
};

}  // namespace ancle
