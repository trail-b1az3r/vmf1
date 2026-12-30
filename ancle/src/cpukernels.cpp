// CPU kernels for ANCLE-LM inference (see cpukernels.h).
#include "cpukernels.h"

#include <cstring>

#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#define ANCLE_X86 1
#include <immintrin.h>
#endif

namespace ancle {

void PackedLayer::pack(const int16_t* weights, const int32_t* bias, int nin_, int nout_, int32_t round) {
    nin = nin_;
    nout = nout_;
    pairs = (nin + 1) / 2;
    chunks = (nout + 15) / 16;
    w.assign((size_t)chunks * pairs * 32 + 32, 0);
    woff = (64 - ((uintptr_t)w.data() & 63)) / 2 % 32;
    int16_t* d = wdata();
    for (int c = 0; c < chunks; c++)
        for (int p = 0; p < pairs; p++)
            for (int g = 0; g < 16; g++)
                for (int k = 0; k < 2; k++) {
                    int o = c * 16 + g, i = 2 * p + k;
                    d[(((size_t)c * pairs + p) * 16 + g) * 2 + k] = (o < nout && i < nin) ? weights[(size_t)o * nin + i] : 0;
                }
    b.assign((size_t)chunks * 16, 0);
    for (int o = 0; o < nout; o++) b[o] = bias[o] + round;
}

namespace {

inline int16_t act(int32_t a) {
    int32_t v = a < 0 ? 0 : (a >> 10);
    return (int16_t)(v > 255 ? 255 : v);
}

void genericLayer(const PackedLayer& L, const int16_t* x, int16_t* out16, int32_t* out32) {
    const int16_t* w = L.wdata();
    for (int c = 0; c < L.chunks; c++) {
        int32_t acc[16];
        for (int g = 0; g < 16; g++) acc[g] = L.b[c * 16 + g];
        for (int p = 0; p < L.pairs; p++) {
            const int16_t* wp = w + ((size_t)c * L.pairs + p) * 32;
            int32_t x0 = x[2 * p], x1 = x[2 * p + 1];
            for (int g = 0; g < 16; g++) acc[g] += (int32_t)wp[2 * g] * x0 + (int32_t)wp[2 * g + 1] * x1;
        }
        for (int g = 0; g < 16; g++) {
            if (out16) out16[c * 16 + g] = act(acc[g]);
            else out32[c * 16 + g] = acc[g];
        }
    }
}

#ifdef ANCLE_X86
__attribute__((target("avx2"))) void avx2Layer(const PackedLayer& L, const int16_t* x, int16_t* out16,
                                                int32_t* out32) {
    const int16_t* w = L.wdata();
    int32_t xp[512];
    std::memcpy(xp, x, (size_t)L.pairs * 4);
    const __m256i zero = _mm256_setzero_si256(), cap = _mm256_set1_epi32(255);
    for (int c = 0; c < L.chunks; c++) {
        __m256i a0 = _mm256_loadu_si256((const __m256i*)&L.b[c * 16]);
        __m256i a1 = _mm256_loadu_si256((const __m256i*)&L.b[c * 16 + 8]);
        const int16_t* wp = w + (size_t)c * L.pairs * 32;
        for (int p = 0; p < L.pairs; p++, wp += 32) {
            __m256i xv = _mm256_set1_epi32(xp[p]);
            a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(_mm256_loadu_si256((const __m256i*)wp), xv));
            a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(_mm256_loadu_si256((const __m256i*)(wp + 16)), xv));
        }
        if (out16) {
            a0 = _mm256_min_epi32(_mm256_srai_epi32(_mm256_max_epi32(a0, zero), 10), cap);
            a1 = _mm256_min_epi32(_mm256_srai_epi32(_mm256_max_epi32(a1, zero), 10), cap);
            __m256i pk = _mm256_permute4x64_epi64(_mm256_packus_epi32(a0, a1), 0xD8);
            _mm256_storeu_si256((__m256i*)(out16 + c * 16), pk);
        } else {
            _mm256_storeu_si256((__m256i*)(out32 + c * 16), a0);
            _mm256_storeu_si256((__m256i*)(out32 + c * 16 + 8), a1);
        }
    }
}

__attribute__((target("avx2,avxvnni"))) void avxVnniLayer(const PackedLayer& L, const int16_t* x,
                                                           int16_t* out16, int32_t* out32) {
    const int16_t* w = L.wdata();
    int32_t xp[512];
    std::memcpy(xp, x, (size_t)L.pairs * 4);
    const __m256i zero = _mm256_setzero_si256(), cap = _mm256_set1_epi32(255);
    for (int c = 0; c < L.chunks; c++) {
        __m256i a0 = _mm256_loadu_si256((const __m256i*)&L.b[c * 16]);
        __m256i a1 = _mm256_loadu_si256((const __m256i*)&L.b[c * 16 + 8]);
        const int16_t* wp = w + (size_t)c * L.pairs * 32;
        for (int p = 0; p < L.pairs; p++, wp += 32) {
            __m256i xv = _mm256_set1_epi32(xp[p]);
            a0 = _mm256_dpwssd_avx_epi32(a0, _mm256_loadu_si256((const __m256i*)wp), xv);
            a1 = _mm256_dpwssd_avx_epi32(a1, _mm256_loadu_si256((const __m256i*)(wp + 16)), xv);
        }
        if (out16) {
            a0 = _mm256_min_epi32(_mm256_srai_epi32(_mm256_max_epi32(a0, zero), 10), cap);
            a1 = _mm256_min_epi32(_mm256_srai_epi32(_mm256_max_epi32(a1, zero), 10), cap);
            __m256i pk = _mm256_permute4x64_epi64(_mm256_packus_epi32(a0, a1), 0xD8);
            _mm256_storeu_si256((__m256i*)(out16 + c * 16), pk);
        } else {
            _mm256_storeu_si256((__m256i*)(out32 + c * 16), a0);
            _mm256_storeu_si256((__m256i*)(out32 + c * 16 + 8), a1);
        }
    }
}

__attribute__((target("avx512f,avx512bw,avx512vnni"))) void avx512Layer(const PackedLayer& L, const int16_t* x,
                                                                         int16_t* out16, int32_t* out32) {
    const int16_t* w = L.wdata();
    int32_t xp[512];
    std::memcpy(xp, x, (size_t)L.pairs * 4);
    const __m512i zero = _mm512_setzero_si512(), cap = _mm512_set1_epi32(255);
    for (int c = 0; c < L.chunks; c++) {
        __m512i a = _mm512_loadu_si512((const void*)&L.b[c * 16]);
        const int16_t* wp = w + (size_t)c * L.pairs * 32;
        for (int p = 0; p < L.pairs; p++, wp += 32)
            a = _mm512_dpwssd_epi32(a, _mm512_loadu_si512((const void*)wp), _mm512_set1_epi32(xp[p]));
        if (out16) {
            a = _mm512_min_epi32(_mm512_srai_epi32(_mm512_max_epi32(a, zero), 10), cap);
            _mm256_storeu_si256((__m256i*)(out16 + c * 16), _mm512_cvtepi32_epi16(a));
        } else {
            _mm512_storeu_si512((void*)(out32 + c * 16), a);
        }
    }
}
#endif

void genericHidden(const PackedLayer& L, const int16_t* x, int16_t* o, int32_t*) { genericLayer(L, x, o, nullptr); }
void genericOutput(const PackedLayer& L, const int16_t* x, int16_t*, int32_t* o) { genericLayer(L, x, nullptr, o); }
#ifdef ANCLE_X86
void avx2Hidden(const PackedLayer& L, const int16_t* x, int16_t* o, int32_t*) { avx2Layer(L, x, o, nullptr); }
void avx2Output(const PackedLayer& L, const int16_t* x, int16_t*, int32_t* o) { avx2Layer(L, x, nullptr, o); }
void vnniHidden(const PackedLayer& L, const int16_t* x, int16_t* o, int32_t*) { avxVnniLayer(L, x, o, nullptr); }
void vnniOutput(const PackedLayer& L, const int16_t* x, int16_t*, int32_t* o) { avxVnniLayer(L, x, nullptr, o); }
void z512Hidden(const PackedLayer& L, const int16_t* x, int16_t* o, int32_t*) { avx512Layer(L, x, o, nullptr); }
void z512Output(const PackedLayer& L, const int16_t* x, int16_t*, int32_t* o) { avx512Layer(L, x, nullptr, o); }
#endif

}  // namespace

bool cpuSupports(CpuKernel k) {
    switch (k) {
    case CpuKernel::Generic: return true;
#ifdef ANCLE_X86
    case CpuKernel::Avx2: return __builtin_cpu_supports("avx2");
    case CpuKernel::AvxVnni: return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("avxvnni");
    case CpuKernel::Avx512:
        return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
               __builtin_cpu_supports("avx512vnni");
#endif
    default: return false;
    }
}

const char* cpuKernelName(CpuKernel k) {
    switch (k) {
    case CpuKernel::Avx2: return "avx2";
    case CpuKernel::AvxVnni: return "avxvnni";
    case CpuKernel::Avx512: return "avx512";
    default: return "generic";
    }
}

CpuKernels cpuKernelsFor(CpuKernel k) {
    CpuKernels r;
    r.kind = k;
    if (!cpuSupports(k)) return r;
    switch (k) {
#ifdef ANCLE_X86
    case CpuKernel::Avx2: r.hidden = avx2Hidden; r.output = avx2Output; break;
    case CpuKernel::AvxVnni: r.hidden = vnniHidden; r.output = vnniOutput; break;
    case CpuKernel::Avx512: r.hidden = z512Hidden; r.output = z512Output; break;
#endif
    default: r.kind = CpuKernel::Generic; r.hidden = genericHidden; r.output = genericOutput; break;
    }
    return r;
}

const CpuKernels& cpuKernels() {
    static const CpuKernels k = [] {
        const char* env = std::getenv("ANCLE_CPU");
        if (env && *env) {
            for (CpuKernel c : {CpuKernel::Generic, CpuKernel::Avx2, CpuKernel::AvxVnni, CpuKernel::Avx512})
                if (std::string(env) == cpuKernelName(c) && cpuSupports(c)) return cpuKernelsFor(c);
        }
        for (CpuKernel c : {CpuKernel::Avx512, CpuKernel::AvxVnni, CpuKernel::Avx2})
            if (cpuSupports(c)) return cpuKernelsFor(c);
        return cpuKernelsFor(CpuKernel::Generic);
    }();
    return k;
}

}  // namespace ancle
