// ANCLE-LM inference: integer-only, bit-exact on every platform.
#include <cstdio>
#include <cstring>

#include "codec.h"
#include "tables.inc"

namespace ancle {

namespace {
#include "default_model.inc"  // kDefaultModel[] / kDefaultModelSize (may be empty)
}

bool TokenModel::load(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> buf;
    uint8_t tmp[65536];
    size_t r;
    while ((r = fread(tmp, 1, sizeof(tmp), f)) > 0) buf.insert(buf.end(), tmp, tmp + r);
    fclose(f);
    return loadFromMemory(buf.data(), buf.size());
}

bool TokenModel::loadFromMemory(const uint8_t* p, size_t n) {
    if (n < 12 || memcmp(p, "ANLM", 4) != 0 || p[4] != 1) return false;
    size_t i = 5;
    auto u8 = [&]() -> uint32_t { return i < n ? p[i++] : 0; };
    auto u16 = [&]() -> uint32_t { uint32_t a = u8(); return a | u8() << 8; };
    nin_ = (int)u8();
    h1_ = (int)u16();
    h2_ = (int)u16();
    nout_ = (int)u8();
    size_t nl = u8();
    name_.assign((const char*)p + i, i + nl <= n ? nl : 0);
    i += nl;
    if (nin_ != kNumFeatures || nout_ != kAlphabet || h1_ < 1 || h1_ > 1024 || h2_ < 1 || h2_ > 1024) return false;
    size_t need = 2 * ((size_t)h1_ * nin_ + (size_t)h2_ * h1_ + (size_t)nout_ * h2_) + 4 * ((size_t)h1_ + h2_ + nout_);
    if (i + need != n) return false;
    auto rd16 = [&](std::vector<int16_t>& v, size_t cnt) {
        v.resize(cnt);
        for (size_t k = 0; k < cnt; k++) { v[k] = (int16_t)(p[i] | p[i + 1] << 8); i += 2; }
    };
    auto rd32 = [&](std::vector<int32_t>& v, size_t cnt) {
        v.resize(cnt);
        for (size_t k = 0; k < cnt; k++) {
            v[k] = (int32_t)((uint32_t)p[i] | (uint32_t)p[i + 1] << 8 | (uint32_t)p[i + 2] << 16 | (uint32_t)p[i + 3] << 24);
            i += 4;
        }
    };
    rd16(w1_, (size_t)h1_ * nin_); rd32(b1_, h1_);
    rd16(w2_, (size_t)h2_ * h1_); rd32(b2_, h2_);
    rd16(w3_, (size_t)nout_ * h2_); rd32(b3_, nout_);
    p1_.pack(w1_.data(), b1_.data(), nin_, h1_, 512);
    p2_.pack(w2_.data(), b2_.data(), h1_, h2_, 512);
    p3_.pack(w3_.data(), b3_.data(), h2_, nout_, 0);
    uint8_t h[32];
    sha256(p, n, h);
    memcpy(hash_.data(), h, 16);
    return true;
}

namespace {
// Integer softmax: lookup-table exponent, then frequencies that sum to exactly 32768.
void softmaxToFreq(const int32_t* acc3, int nout_, uint16_t* freq) {
    int32_t mx = INT32_MIN;
    for (int o = 0; o < nout_; o++) if (acc3[o] > mx) mx = acc3[o];
    uint32_t e[kAlphabet];
    uint64_t sum = 0;
    for (int o = 0; o < nout_; o++) {
        int64_t d = ((int64_t)mx - acc3[o]) >> 9;
        e[o] = d < 512 ? kExpT[d] : 0;
        sum += e[o];
    }
    const uint32_t avail = 32768 - kAlphabet;
    uint32_t tot = 0;
    int best = 0;
    for (int o = 0; o < nout_; o++) {
        freq[o] = (uint16_t)(1 + (uint32_t)(((uint64_t)e[o] * avail) / sum));
        tot += freq[o];
        if (e[o] > e[best]) best = o;
    }
    freq[best] = (uint16_t)(freq[best] + (32768 - tot));
}
}  // namespace

void TokenModel::predictReference(const uint8_t* x, uint16_t* freq) const {
    // Activations fit in int16 (0..255), so these dot products vectorise to multiply-add
    // instructions; the arithmetic is identical to the reference definition.
    alignas(32) int16_t xin[16], h1[1024], h2[1024];
    int32_t acc3[kAlphabet];
    for (int i = 0; i < nin_; i++) xin[i] = x[i];
    for (int j = 0; j < h1_; j++) {
        const int16_t* w = &w1_[(size_t)j * nin_];
        int32_t a = 0;
        for (int i = 0; i < nin_; i++) a += (int32_t)w[i] * xin[i];
        a += b1_[j] + 512;
        int32_t v = a < 0 ? 0 : (a >> 10);
        h1[j] = (int16_t)(v > 255 ? 255 : v);
    }
    for (int j = 0; j < h2_; j++) {
        const int16_t* w = &w2_[(size_t)j * h1_];
        int32_t a = 0;
        for (int i = 0; i < h1_; i++) a += (int32_t)w[i] * h1[i];
        a += b2_[j] + 512;
        int32_t v = a < 0 ? 0 : (a >> 10);
        h2[j] = (int16_t)(v > 255 ? 255 : v);
    }
    int32_t mx = INT32_MIN;
    for (int o = 0; o < nout_; o++) {
        const int16_t* w = &w3_[(size_t)o * h2_];
        int32_t a = 0;
        for (int i = 0; i < h2_; i++) a += (int32_t)w[i] * h2[i];
        a += b3_[o];
        acc3[o] = a;
        if (a > mx) mx = a;
    }
    softmaxToFreq(acc3, nout_, freq);
}

void TokenModel::predictWith(const CpuKernels& k, const uint8_t* x, uint16_t* freq) const {
    // The plain loops are the fastest portable version (the compiler vectorises them).
    if (k.kind == CpuKernel::Generic || !k.hidden) { predictReference(x, freq); return; }
    alignas(64) int16_t xin[1056], h1[1056], h2[1056];
    alignas(64) int32_t acc3[1056];
    for (int i = 0; i < p1_.pairs * 2; i++) xin[i] = i < nin_ ? x[i] : 0;
    k.hidden(p1_, xin, h1, nullptr);
    k.hidden(p2_, h1, h2, nullptr);
    k.output(p3_, h2, nullptr, acc3);
    softmaxToFreq(acc3, nout_, freq);
}

void TokenModel::predict(const uint8_t* x, uint16_t* freq) const { predictWith(cpuKernels(), x, freq); }

std::shared_ptr<const TokenModel> defaultTokenModel() {
    static std::shared_ptr<const TokenModel> m = [] {
        std::shared_ptr<TokenModel> t;
        if (kDefaultModelSize > 0) {
            t = std::make_shared<TokenModel>();
            if (!t->loadFromMemory(kDefaultModel, kDefaultModelSize)) t.reset();
        }
        return std::shared_ptr<const TokenModel>(t);
    }();
    return m;
}

}  // namespace ancle
