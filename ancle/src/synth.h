// Synthesis back ends: windowed inverse MDCT of many blocks at once.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace ancle {

class SynthBackend {
public:
    virtual ~SynthBackend() = default;
    // For each of `count` items: spec = kFrame coefficients (8 short windows of kShortLen for
    // WIN_SHORT), win = window type. Writes kLongN windowed time samples per item to out.
    virtual bool run(const float* spec, const uint8_t* win, size_t count, float* out, std::string* err) = 0;
    virtual std::string name() const = 0;
};

// The reference: the same arithmetic as the serial decoder, so its output is bit-identical.
std::unique_ptr<SynthBackend> makeCpuSynth();
// Vulkan compute (NVIDIA, AMD and Intel GPUs). Returns nullptr and sets *why if no usable GPU
// or Vulkan driver is found, or if libancle was built without Vulkan support. `device` picks a
// GPU by index (-1: the first discrete GPU, else the first GPU).
std::unique_ptr<SynthBackend> makeVulkanSynth(int device, std::string* why);
// One line per Vulkan GPU ("0: NVIDIA GeForce GTX 1080 (discrete)"), or the reason there are none.
std::string listVulkanDevices();

}  // namespace ancle
