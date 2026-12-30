// Vulkan compute back end for ANCLE synthesis (see ../synth.h and synth.comp).
//
// libvulkan is loaded at run time, so libancle has no link-time dependency on Vulkan and runs
// unchanged on machines without a GPU. Works with any Vulkan 1.0 driver: NVIDIA (Pascal and
// later on current drivers), AMD (RADV, AMDVLK), Intel (ANV, Gen9 and later) and Mesa's
// software llvmpipe.
#include "../synth.h"

#include <cmath>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "../codec.h"
#include "../dsp.h"

#if defined(ANCLE_HAVE_VULKAN)
#define VK_NO_PROTOTYPES
#include <dlfcn.h>
#include <vulkan/vulkan.h>

#include "synth_spv.inc"

namespace ancle {

namespace {

struct Vk {
    void* lib = nullptr;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
#define VKF(n) PFN_##n n = nullptr;
    VKF(vkCreateInstance) VKF(vkDestroyInstance) VKF(vkEnumeratePhysicalDevices)
    VKF(vkGetPhysicalDeviceProperties) VKF(vkGetPhysicalDeviceQueueFamilyProperties)
    VKF(vkGetPhysicalDeviceMemoryProperties) VKF(vkCreateDevice) VKF(vkGetDeviceProcAddr)
    VKF(vkDestroyDevice) VKF(vkGetDeviceQueue) VKF(vkCreateBuffer) VKF(vkDestroyBuffer)
    VKF(vkGetBufferMemoryRequirements) VKF(vkAllocateMemory) VKF(vkFreeMemory) VKF(vkBindBufferMemory)
    VKF(vkMapMemory) VKF(vkUnmapMemory) VKF(vkInvalidateMappedMemoryRanges) VKF(vkFlushMappedMemoryRanges)
    VKF(vkCreateShaderModule) VKF(vkDestroyShaderModule)
    VKF(vkCreateDescriptorSetLayout) VKF(vkDestroyDescriptorSetLayout) VKF(vkCreatePipelineLayout)
    VKF(vkDestroyPipelineLayout) VKF(vkCreateComputePipelines) VKF(vkDestroyPipeline)
    VKF(vkCreateDescriptorPool) VKF(vkDestroyDescriptorPool) VKF(vkAllocateDescriptorSets)
    VKF(vkUpdateDescriptorSets) VKF(vkCreateCommandPool) VKF(vkDestroyCommandPool)
    VKF(vkAllocateCommandBuffers) VKF(vkBeginCommandBuffer) VKF(vkEndCommandBuffer) VKF(vkResetCommandBuffer)
    VKF(vkCmdBindPipeline) VKF(vkCmdBindDescriptorSets) VKF(vkCmdPushConstants) VKF(vkCmdDispatch)
    VKF(vkCmdCopyBuffer) VKF(vkCmdPipelineBarrier) VKF(vkQueueSubmit) VKF(vkCreateFence) VKF(vkDestroyFence)
    VKF(vkWaitForFences) VKF(vkResetFences)
#undef VKF
};

bool loadLoader(Vk& v, std::string* why) {
    for (const char* n : {"libvulkan.so.1", "libvulkan.so"}) {
        v.lib = dlopen(n, RTLD_NOW | RTLD_LOCAL);
        if (v.lib) break;
    }
    if (!v.lib) { *why = "no Vulkan loader (libvulkan.so.1) installed"; return false; }
    v.getInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(v.lib, "vkGetInstanceProcAddr");
    if (!v.getInstanceProcAddr) { *why = "broken Vulkan loader"; return false; }
    v.vkCreateInstance = (PFN_vkCreateInstance)v.getInstanceProcAddr(nullptr, "vkCreateInstance");
    return v.vkCreateInstance != nullptr;
}

void loadInstance(Vk& v, VkInstance in) {
#define L(n) v.n = (PFN_##n)v.getInstanceProcAddr(in, #n);
    L(vkDestroyInstance) L(vkEnumeratePhysicalDevices) L(vkGetPhysicalDeviceProperties)
    L(vkGetPhysicalDeviceQueueFamilyProperties) L(vkGetPhysicalDeviceMemoryProperties) L(vkCreateDevice)
    L(vkGetDeviceProcAddr)
#undef L
}

void loadDevice(Vk& v, VkDevice d) {
#define L(n) v.n = (PFN_##n)v.vkGetDeviceProcAddr(d, #n);
    L(vkDestroyDevice) L(vkGetDeviceQueue) L(vkCreateBuffer) L(vkDestroyBuffer) L(vkGetBufferMemoryRequirements)
    L(vkAllocateMemory) L(vkFreeMemory) L(vkBindBufferMemory) L(vkMapMemory) L(vkUnmapMemory)
    L(vkInvalidateMappedMemoryRanges) L(vkFlushMappedMemoryRanges)
    L(vkCreateShaderModule) L(vkDestroyShaderModule) L(vkCreateDescriptorSetLayout)
    L(vkDestroyDescriptorSetLayout) L(vkCreatePipelineLayout) L(vkDestroyPipelineLayout)
    L(vkCreateComputePipelines) L(vkDestroyPipeline) L(vkCreateDescriptorPool) L(vkDestroyDescriptorPool)
    L(vkAllocateDescriptorSets) L(vkUpdateDescriptorSets) L(vkCreateCommandPool) L(vkDestroyCommandPool)
    L(vkAllocateCommandBuffers) L(vkBeginCommandBuffer) L(vkEndCommandBuffer) L(vkResetCommandBuffer)
    L(vkCmdBindPipeline) L(vkCmdBindDescriptorSets) L(vkCmdPushConstants) L(vkCmdDispatch) L(vkCmdCopyBuffer)
    L(vkCmdPipelineBarrier) L(vkQueueSubmit) L(vkCreateFence) L(vkDestroyFence) L(vkWaitForFences)
    L(vkResetFences)
#undef L
}

const char* typeName(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU (software)";
    default: return "other";
    }
}

VkInstance makeInstance(Vk& v, std::string* why) {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "libancle";
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    VkInstance in = VK_NULL_HANDLE;
    VkResult r = v.vkCreateInstance(&ci, nullptr, &in);
    if (r != VK_SUCCESS) { *why = "vkCreateInstance failed (" + std::to_string(r) + "): no Vulkan driver?"; return VK_NULL_HANDLE; }
    loadInstance(v, in);
    return in;
}

struct Buf {
    VkBuffer b = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void* map = nullptr;
    bool coherent = true;
};

class VulkanSynth : public SynthBackend {
public:
    ~VulkanSynth() override { destroy(); }

    bool init(int device, std::string* why) {
        if (!loadLoader(v_, why)) return false;
        inst_ = makeInstance(v_, why);
        if (!inst_) return false;
        uint32_t n = 0;
        v_.vkEnumeratePhysicalDevices(inst_, &n, nullptr);
        std::vector<VkPhysicalDevice> devs(n);
        v_.vkEnumeratePhysicalDevices(inst_, &n, devs.data());
        if (!n) { *why = "Vulkan found no GPU"; return false; }
        int pick = -1;
        if (device >= 0) {
            if (device >= (int)n) { *why = "no Vulkan device " + std::to_string(device); return false; }
            pick = device;
        } else {
            for (VkPhysicalDeviceType want : {VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
                                              VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU})
                for (uint32_t i = 0; i < n && pick < 0; i++) {
                    VkPhysicalDeviceProperties p;
                    v_.vkGetPhysicalDeviceProperties(devs[i], &p);
                    if (p.deviceType == want) pick = (int)i;
                }
            if (pick < 0) { *why = "only a software Vulkan device (pass a device number to use it)"; return false; }
        }
        phys_ = devs[pick];
        VkPhysicalDeviceProperties props;
        v_.vkGetPhysicalDeviceProperties(phys_, &props);
        name_ = std::string("vulkan ") + props.deviceName;
        if (props.limits.maxComputeSharedMemorySize < 12292) {
            *why = std::string(props.deviceName) + " has too little shared memory";
            return false;
        }
        uint32_t qn = 0;
        v_.vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qn);
        v_.vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, qf.data());
        qfam_ = UINT32_MAX;
        for (uint32_t i = 0; i < qn; i++)
            if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfam_ = i; break; }
        if (qfam_ == UINT32_MAX) { *why = "no compute queue"; return false; }
        float prio = 1.f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = qfam_;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        if (v_.vkCreateDevice(phys_, &dci, nullptr, &dev_) != VK_SUCCESS) { *why = "vkCreateDevice failed"; return false; }
        loadDevice(v_, dev_);
        v_.vkGetDeviceQueue(dev_, qfam_, 0, &queue_);
        v_.vkGetPhysicalDeviceMemoryProperties(phys_, &mem_);

        // Pipeline.
        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = sizeof(kSynthSpv);
        sm.pCode = kSynthSpv;
        VkShaderModule mod;
        if (v_.vkCreateShaderModule(dev_, &sm, nullptr, &mod) != VK_SUCCESS) { *why = "shader module"; return false; }
        VkDescriptorSetLayoutBinding b[4] = {};
        for (int i = 0; i < 4; i++) {
            b[i].binding = i;
            b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dl.bindingCount = 4;
        dl.pBindings = b;
        v_.vkCreateDescriptorSetLayout(dev_, &dl, nullptr, &dsl_);
        VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &dsl_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pr;
        v_.vkCreatePipelineLayout(dev_, &pl, nullptr, &layout_);
        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cp.stage.module = mod;
        cp.stage.pName = "main";
        cp.layout = layout_;
        VkResult pr2 = v_.vkCreateComputePipelines(dev_, VK_NULL_HANDLE, 1, &cp, nullptr, &pipe_);
        v_.vkDestroyShaderModule(dev_, mod, nullptr);
        if (pr2 != VK_SUCCESS) { *why = "compute pipeline failed (" + std::to_string(pr2) + ")"; return false; }
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = 1;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &ps;
        v_.vkCreateDescriptorPool(dev_, &dp, nullptr, &dpool_);
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        da.descriptorPool = dpool_;
        da.descriptorSetCount = 1;
        da.pSetLayouts = &dsl_;
        v_.vkAllocateDescriptorSets(dev_, &da, &dset_);
        VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpi.queueFamilyIndex = qfam_;
        v_.vkCreateCommandPool(dev_, &cpi, nullptr, &cpool_);
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ca.commandPool = cpool_;
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        v_.vkAllocateCommandBuffers(dev_, &ca, &cmd_);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        v_.vkCreateFence(dev_, &fi, nullptr, &fence_);

        // Constant tables.
        std::vector<float> tab(10768, 0.f);
        const double pi = 3.14159265358979323846;
        for (int i = 0; i <= 2048; i++) tab[i] = (float)std::cos(pi * i / 4096.0);
        for (int i = 0; i <= 256; i++) tab[2056 + i] = (float)std::cos(pi * i / 512.0);
        const Windows& W = windows();
        for (int t : {WIN_LONG, WIN_START, WIN_STOP}) W.longType(t, &tab[2320 + (size_t)t * 2048]);
        for (int n = 0; n < 2 * kShortLen; n++) tab[10512 + n] = W.shortw[n];
        if (!makeBuf(tab_, tab.size() * 4, false) || !makeBuf(stage_, tab.size() * 4, true)) { *why = "out of GPU memory"; return false; }
        std::memcpy(stage_.map, tab.data(), tab.size() * 4);
        flush(stage_);
        if (!submit([&](VkCommandBuffer c) {
                VkBufferCopy r{0, 0, tab.size() * 4};
                v_.vkCmdCopyBuffer(c, stage_.b, tab_.b, 1, &r);
            })) { *why = "GPU upload failed"; return false; }
        return true;
    }

    bool run(const float* spec, const uint8_t* win, size_t count, float* out, std::string* err) override {
        if (!count) return true;
        VkDeviceSize sIn = count * kFrame * 4, sWin = count * 4, sOut = count * kLongN * 4;
        if (spec_.size < sIn || out_.size < sOut) {
            // Grow (with headroom) and rebind.
            VkDeviceSize grow = 3 * count / 2 + 64;
            freeBuf(spec_); freeBuf(win_); freeBuf(out_); freeBuf(stage_); freeBuf(readback_);
            if (!makeBuf(spec_, grow * kFrame * 4, false) || !makeBuf(win_, grow * 4, false) ||
                !makeBuf(out_, grow * kLongN * 4, false) || !makeBuf(stage_, grow * (kFrame + 1) * 4, true) ||
                !makeBuf(readback_, grow * kLongN * 4, true, true)) {
                if (err) *err = "out of GPU memory";
                return false;
            }
            VkDescriptorBufferInfo bi[4] = {{spec_.b, 0, VK_WHOLE_SIZE}, {win_.b, 0, VK_WHOLE_SIZE},
                                            {out_.b, 0, VK_WHOLE_SIZE}, {tab_.b, 0, VK_WHOLE_SIZE}};
            VkWriteDescriptorSet wr[4] = {};
            for (int i = 0; i < 4; i++) {
                wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                wr[i].dstSet = dset_;
                wr[i].dstBinding = i;
                wr[i].descriptorCount = 1;
                wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                wr[i].pBufferInfo = &bi[i];
            }
            v_.vkUpdateDescriptorSets(dev_, 4, wr, 0, nullptr);
        }
        std::memcpy(stage_.map, spec, sIn);
        uint32_t* w = (uint32_t*)((char*)stage_.map + sIn);
        for (size_t i = 0; i < count; i++) w[i] = win[i];
        flush(stage_);
        bool ok = submit([&](VkCommandBuffer c) {
            VkBufferCopy r1{0, 0, sIn}, r2{sIn, 0, sWin};
            v_.vkCmdCopyBuffer(c, stage_.b, spec_.b, 1, &r1);
            v_.vkCmdCopyBuffer(c, stage_.b, win_.b, 1, &r2);
            barrier(c, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            v_.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_);
            v_.vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &dset_, 0, nullptr);
            for (size_t base = 0; base < count; base += 65535) {
                uint32_t b = (uint32_t)base, n = (uint32_t)std::min<size_t>(65535, count - base);
                v_.vkCmdPushConstants(c, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &b);
                v_.vkCmdDispatch(c, n, 1, 1);
            }
            barrier(c, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferCopy r3{0, 0, sOut};
            v_.vkCmdCopyBuffer(c, out_.b, readback_.b, 1, &r3);
            barrier(c, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_HOST_BIT);
        });
        if (!ok) { if (err) *err = "GPU job failed"; return false; }
        invalidate(readback_);
        std::memcpy(out, readback_.map, sOut);
        return true;
    }

    std::string name() const override { return name_; }

private:
    template <class F>
    bool submit(F record) {
        v_.vkResetCommandBuffer(cmd_, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        v_.vkBeginCommandBuffer(cmd_, &bi);
        record(cmd_);
        v_.vkEndCommandBuffer(cmd_);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd_;
        v_.vkResetFences(dev_, 1, &fence_);
        if (v_.vkQueueSubmit(queue_, 1, &si, fence_) != VK_SUCCESS) return false;
        return v_.vkWaitForFences(dev_, 1, &fence_, VK_TRUE, 60ull * 1000000000ull) == VK_SUCCESS;
    }

    void barrier(VkCommandBuffer c, VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags s1, VkPipelineStageFlags s2) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = src;
        mb.dstAccessMask = dst;
        v_.vkCmdPipelineBarrier(c, s1, s2, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }

    int memType(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags nice) {
        for (int pass = 0; pass < 2; pass++)
            for (uint32_t i = 0; i < mem_.memoryTypeCount; i++) {
                VkMemoryPropertyFlags f = mem_.memoryTypes[i].propertyFlags;
                if ((bits & (1u << i)) && (f & want) == want && (pass || (f & nice) == nice)) return (int)i;
            }
        return -1;
    }

    bool makeBuf(Buf& b, VkDeviceSize size, bool host, bool cached = false) {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size = size;
        ci.usage = host ? (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)
                        : (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        if (v_.vkCreateBuffer(dev_, &ci, nullptr, &b.b) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        v_.vkGetBufferMemoryRequirements(dev_, b.b, &mr);
        int t = host ? memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                               cached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                     : memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (t < 0) t = memType(mr.memoryTypeBits, 0, 0);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = (uint32_t)t;
        if (v_.vkAllocateMemory(dev_, &ai, nullptr, &b.m) != VK_SUCCESS) { v_.vkDestroyBuffer(dev_, b.b, nullptr); b.b = VK_NULL_HANDLE; return false; }
        v_.vkBindBufferMemory(dev_, b.b, b.m, 0);
        b.size = size;
        b.coherent = (mem_.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        if (host && v_.vkMapMemory(dev_, b.m, 0, VK_WHOLE_SIZE, 0, &b.map) != VK_SUCCESS) return false;
        return true;
    }

    void flush(Buf& b) {
        if (b.coherent) return;
        VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        r.memory = b.m;
        r.size = VK_WHOLE_SIZE;
        v_.vkFlushMappedMemoryRanges(dev_, 1, &r);
    }
    void invalidate(Buf& b) {
        if (b.coherent) return;
        VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        r.memory = b.m;
        r.size = VK_WHOLE_SIZE;
        v_.vkInvalidateMappedMemoryRanges(dev_, 1, &r);
    }

    void freeBuf(Buf& b) {
        if (!dev_) return;
        if (b.map) v_.vkUnmapMemory(dev_, b.m);
        if (b.b) v_.vkDestroyBuffer(dev_, b.b, nullptr);
        if (b.m) v_.vkFreeMemory(dev_, b.m, nullptr);
        b = Buf();
    }

    void destroy() {
        if (dev_) {
            freeBuf(spec_); freeBuf(win_); freeBuf(out_); freeBuf(tab_); freeBuf(stage_); freeBuf(readback_);
            if (fence_) v_.vkDestroyFence(dev_, fence_, nullptr);
            if (cpool_) v_.vkDestroyCommandPool(dev_, cpool_, nullptr);
            if (dpool_) v_.vkDestroyDescriptorPool(dev_, dpool_, nullptr);
            if (pipe_) v_.vkDestroyPipeline(dev_, pipe_, nullptr);
            if (layout_) v_.vkDestroyPipelineLayout(dev_, layout_, nullptr);
            if (dsl_) v_.vkDestroyDescriptorSetLayout(dev_, dsl_, nullptr);
            v_.vkDestroyDevice(dev_, nullptr);
        }
        if (inst_) v_.vkDestroyInstance(inst_, nullptr);
        if (v_.lib) dlclose(v_.lib);
        dev_ = VK_NULL_HANDLE;
        inst_ = VK_NULL_HANDLE;
        v_.lib = nullptr;
    }

    Vk v_;
    VkInstance inst_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t qfam_ = 0;
    VkPhysicalDeviceMemoryProperties mem_{};
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    VkDescriptorPool dpool_ = VK_NULL_HANDLE;
    VkDescriptorSet dset_ = VK_NULL_HANDLE;
    VkCommandPool cpool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    Buf spec_, win_, out_, tab_, stage_, readback_;
    std::string name_;
};

}  // namespace

std::unique_ptr<SynthBackend> makeVulkanSynth(int device, std::string* why) {
    auto s = std::make_unique<VulkanSynth>();
    std::string w;
    if (!s->init(device, &w)) {
        if (why) *why = w;
        return nullptr;
    }
    return s;
}

std::string listVulkanDevices() {
    Vk v;
    std::string why;
    if (!loadLoader(v, &why)) return "  none: " + why + "\n";
    VkInstance in = makeInstance(v, &why);
    if (!in) { dlclose(v.lib); return "  none: " + why + "\n"; }
    uint32_t n = 0;
    v.vkEnumeratePhysicalDevices(in, &n, nullptr);
    std::vector<VkPhysicalDevice> d(n);
    v.vkEnumeratePhysicalDevices(in, &n, d.data());
    std::string s;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        v.vkGetPhysicalDeviceProperties(d[i], &p);
        s += "  " + std::to_string(i) + ": " + p.deviceName + " (" + typeName(p.deviceType) + ", Vulkan " +
             std::to_string(VK_VERSION_MAJOR(p.apiVersion)) + "." + std::to_string(VK_VERSION_MINOR(p.apiVersion)) + ")\n";
    }
    if (!n) s = "  none: Vulkan found no GPU\n";
    v.vkDestroyInstance(in, nullptr);
    dlclose(v.lib);
    return s;
}

}  // namespace ancle

#else  // built without Vulkan headers

namespace ancle {
std::unique_ptr<SynthBackend> makeVulkanSynth(int, std::string* why) {
    if (why) *why = "libancle was built without Vulkan support (install the Vulkan headers and rebuild)";
    return nullptr;
}
std::string listVulkanDevices() { return "  none: libancle was built without Vulkan support\n"; }
}  // namespace ancle

#endif
