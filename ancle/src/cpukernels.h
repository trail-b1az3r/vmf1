// CPU kernels for ANCLE-LM inference. Every kernel does the same integer arithmetic as the
// reference loops in tokenmodel.cpp, so all of them give bit-identical probabilities; only the
// speed differs. The best kernel for the running CPU is picked at run time, and ANCLE_CPU
// (generic, avx2, avxvnni, avx512) forces one for testing.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace ancle {

// One fully connected layer, laid out for SIMD: outputs in chunks of 16, inputs in pairs.
// w[((chunk * pairs + p) * 16 + g) * 2 + k] = weight of output chunk*16+g, input 2p+k
// (zero for padding). b holds the bias (plus the rounding term for hidden layers).
struct PackedLayer {
    int nin = 0, nout = 0, pairs = 0, chunks = 0;
    std::vector<int16_t> w;
    std::vector<int32_t> b;
    void pack(const int16_t* weights, const int32_t* bias, int nin, int nout, int32_t round);
    int16_t* wdata() { return w.data() + woff; }
    const int16_t* wdata() const { return w.data() + woff; }
    size_t woff = 0;  // offset that aligns wdata() to 64 bytes
};

enum class CpuKernel { Generic, Avx2, AvxVnni, Avx512 };

// in: x[pairs*2] int16 activations (padded with zeros). Hidden layers write
// min(max(acc, 0) >> 10, 255) as int16 into out16 (chunks*16 values); the output layer writes the
// raw int32 sums into out32.
using LayerFn = void (*)(const PackedLayer& L, const int16_t* x, int16_t* out16, int32_t* out32);

struct CpuKernels {
    CpuKernel kind = CpuKernel::Generic;
    LayerFn hidden = nullptr, output = nullptr;
};

const CpuKernels& cpuKernels();           // best for this CPU (or ANCLE_CPU)
CpuKernels cpuKernelsFor(CpuKernel k);    // a specific one; hidden == nullptr if unsupported
bool cpuSupports(CpuKernel k);
const char* cpuKernelName(CpuKernel k);

}  // namespace ancle
