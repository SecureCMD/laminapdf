// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Vulkan backend: one fixed compute shader (intloop.comp), specialised per loop shape with specialization
// constants. The Vulkan library is loaded at run time; without it (or without a GPU) nothing runs here.
#include "gpu/gpu.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace leyenda::gpu {
namespace {

const uint32_t kSpirv[] = {
#include "gpu/intloop_spv.inc"
};

constexpr int kSteps = 4, kSlots = 16, kState = 8, kFixed = 4, kNext = 8, kGroup = 64;

struct StepU {
    int32_t imm, m, magic, keyAt, add;
};
struct Push {
    StepU u[kSteps];
    int32_t fixedv[kFixed];
    uint32_t n, passes, base;
    int32_t pass0;
};
static_assert(sizeof(Push) <= 128, "push constants");

#define LP_VK_FUNCS(X)                                                                                         \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)                    \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice)   \
    X(vkGetDeviceProcAddr)
#define LP_VK_DEVICE_FUNCS(X)                                                                                  \
    X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkCreateShaderModule)         \
    X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateComputePipelines)                   \
    X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateBuffer)      \
    X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkBindBufferMemory) X(vkMapMemory)              \
    X(vkUnmapMemory) X(vkDestroyBuffer) X(vkFreeMemory) X(vkBeginCommandBuffer) X(vkEndCommandBuffer)      \
    X(vkResetCommandBuffer) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants)          \
    X(vkCmdDispatch) X(vkCmdPipelineBarrier) X(vkQueueSubmit) X(vkCreateFence) X(vkWaitForFences)          \
    X(vkResetFences)

struct Buf {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* map = nullptr;
    size_t size = 0;
};

struct Device {
    std::mutex mu;  // one job at a time; guards everything below
    bool ok = false, broken = false;
    void* lib = nullptr;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
#define LP_DECL(f) PFN_##f f = nullptr;
    LP_VK_FUNCS(LP_DECL)
    LP_VK_DEVICE_FUNCS(LP_DECL)
#undef LP_DECL
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0, memType = 0, maxGroups = 65535;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkShaderModule module = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    std::map<std::string, VkPipeline> pipes;
    Buf state, keys;
    std::vector<int32_t> keyCopy;  // the keys in 'keys'
    bool keysValid = false;

    void* sym(const char* name) const {
#ifdef _WIN32
        return lib ? reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name)) : nullptr;
#else
        return lib ? dlsym(lib, name) : nullptr;
#endif
    }

    bool open() {
#ifdef _WIN32
        lib = LoadLibraryA("vulkan-1.dll");
#elif defined(__ANDROID__)
        lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#else
        lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#endif
        if (!lib) return false;
        getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(sym("vkGetInstanceProcAddr"));
        if (!getInstanceProcAddr) return false;
        auto createInstance =
            reinterpret_cast<PFN_vkCreateInstance>(getInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!createInstance) return false;
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "LeyendaPDF";
        app.pEngineName = "LeyendaPDF";
        app.apiVersion = VK_API_VERSION_1_0;
        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app;
        if (createInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
#define LP_LOAD(f)                                                                             \
    f = reinterpret_cast<PFN_##f>(getInstanceProcAddr(instance, #f));                          \
    if (!f) return false;
        LP_VK_FUNCS(LP_LOAD)
#undef LP_LOAD
        return pickDevice() && makeDevice();
    }

    bool pickDevice() {
        uint32_t n = 0;
        if (vkEnumeratePhysicalDevices(instance, &n, nullptr) != VK_SUCCESS || n == 0) return false;
        std::vector<VkPhysicalDevice> all(n);
        if (vkEnumeratePhysicalDevices(instance, &n, all.data()) < 0) return false;
        int best = -1;
        for (VkPhysicalDevice pd : all) {
            VkPhysicalDeviceProperties pr;
            vkGetPhysicalDeviceProperties(pd, &pr);
            // A software rasteriser runs on the CPU, which already does this work.
            if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
            uint32_t nq = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
            std::vector<VkQueueFamilyProperties> qs(nq);
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qs.data());
            uint32_t fam = UINT32_MAX;
            for (uint32_t i = 0; i < nq && fam == UINT32_MAX; ++i)
                if (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) fam = i;
            if (fam == UINT32_MAX) continue;
            VkPhysicalDeviceMemoryProperties mp;
            vkGetPhysicalDeviceMemoryProperties(pd, &mp);
            int mt = -1, mscore = -1;
            for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
                const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
                if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || !(f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) continue;
                const int sc = ((f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? 2 : 0) +
                               ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? 1 : 0);
                if (sc > mscore) mscore = sc, mt = int(i);
            }
            if (mt < 0) continue;
            const int score = pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                              : pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                                                                                        : 1;
            if (score > best) {
                best = score, phys = pd, family = fam, memType = uint32_t(mt);
                maxGroups = std::min<uint32_t>(pr.limits.maxComputeWorkGroupCount[0], 65535);
            }
        }
        return best >= 0;
    }

    bool makeDevice() {
        const float prio = 1;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        if (vkCreateDevice(phys, &dci, nullptr, &dev) != VK_SUCCESS) return false;
#define LP_LOAD(f)                                                                             \
    f = reinterpret_cast<PFN_##f>(vkGetDeviceProcAddr(dev, #f));                               \
    if (!f) return false;
        LP_VK_DEVICE_FUNCS(LP_LOAD)
#undef LP_LOAD
        vkGetDeviceQueue(dev, family, 0, &queue);
        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family;
        if (vkCreateCommandPool(dev, &pci, nullptr, &pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo cai{};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(dev, &cai, &cmd) != VK_SUCCESS) return false;
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(dev, &fci, nullptr, &fence) != VK_SUCCESS) return false;
        VkShaderModuleCreateInfo smi{};
        smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smi.codeSize = sizeof kSpirv;
        smi.pCode = kSpirv;
        if (vkCreateShaderModule(dev, &smi, nullptr, &module) != VK_SUCCESS) return false;
        VkDescriptorSetLayoutBinding b[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            b[i].binding = i;
            b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dli{};
        dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dli.bindingCount = 2;
        dli.pBindings = b;
        if (vkCreateDescriptorSetLayout(dev, &dli, nullptr, &dsl) != VK_SUCCESS) return false;
        VkPushConstantRange pr{};
        pr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        pr.size = sizeof(Push);
        VkPipelineLayoutCreateInfo pli{};
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &dsl;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        if (vkCreatePipelineLayout(dev, &pli, nullptr, &layout) != VK_SUCCESS) return false;
        VkDescriptorPoolSize ps{};
        ps.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        ps.descriptorCount = 2;
        VkDescriptorPoolCreateInfo dpi{};
        dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpi.maxSets = 1;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &ps;
        if (vkCreateDescriptorPool(dev, &dpi, nullptr, &dpool) != VK_SUCCESS) return false;
        VkDescriptorSetAllocateInfo dai{};
        dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dai.descriptorPool = dpool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &dsl;
        return vkAllocateDescriptorSets(dev, &dai, &set) == VK_SUCCESS;
    }

    // b holds at least size bytes, mapped (contents lost when it grows; grown set then).
    bool reserve(Buf& b, size_t size, bool& grown) {
        if (b.size >= size) return true;
        grown = true;
        if (b.buf) {
            vkUnmapMemory(dev, b.mem);
            vkDestroyBuffer(dev, b.buf, nullptr);
            vkFreeMemory(dev, b.mem, nullptr);
            b = Buf{};
        }
        size = std::max<size_t>(size + size / 4, 4096);
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = size;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(dev, &bci, nullptr, &b.buf) != VK_SUCCESS) return false;
        VkMemoryRequirements rq;
        vkGetBufferMemoryRequirements(dev, b.buf, &rq);
        if (!(rq.memoryTypeBits & (1u << memType))) return false;
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = rq.size;
        mai.memoryTypeIndex = memType;
        if (vkAllocateMemory(dev, &mai, nullptr, &b.mem) != VK_SUCCESS) {
            vkDestroyBuffer(dev, b.buf, nullptr);
            b = Buf{};
            return false;
        }
        if (vkBindBufferMemory(dev, b.buf, b.mem, 0) != VK_SUCCESS ||
            vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map) != VK_SUCCESS) {
            vkDestroyBuffer(dev, b.buf, nullptr);
            vkFreeMemory(dev, b.mem, nullptr);
            b = Buf{};
            return false;
        }
        b.size = size;
        return true;
    }

    VkPipeline pipeline(const int32_t (&cv)[90]) {
        const std::string key(reinterpret_cast<const char*>(cv), sizeof cv);
        if (auto it = pipes.find(key); it != pipes.end()) return it->second;
        std::vector<VkSpecializationMapEntry> me;
        auto add = [&](uint32_t id) { me.push_back({id, uint32_t(id * sizeof(int32_t)), sizeof(int32_t)}); };
        for (uint32_t i = 0; i < 4; ++i) add(i);
        for (uint32_t i = 0; i < kSteps; ++i)
            for (uint32_t j = 0; j < 8; ++j) add(10 + 10 * i + j);
        for (uint32_t k = 0; k < kState; ++k) add(50 + k);
        for (uint32_t k = 0; k < kFixed; ++k) add(60 + k);
        for (uint32_t k = 0; k < kNext; ++k) add(70 + k), add(80 + k);
        VkSpecializationInfo si{};
        si.mapEntryCount = uint32_t(me.size());
        si.pMapEntries = me.data();
        si.dataSize = sizeof cv;
        si.pData = cv;
        VkComputePipelineCreateInfo cpi{};
        cpi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpi.stage.module = module;
        cpi.stage.pName = "main";
        cpi.stage.pSpecializationInfo = &si;
        cpi.layout = layout;
        VkPipeline p = VK_NULL_HANDLE;
        if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
        pipes.emplace(key, p);
        return p;
    }

    // Records and runs one command buffer: f(cmd) records the work.
    template <class F>
    bool submit(F&& f) {
        if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS) return false;
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return false;
        f(cmd);
        if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return false;
        VkSubmitInfo sub{};
        sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        sub.commandBufferCount = 1;
        sub.pCommandBuffers = &cmd;
        if (vkResetFences(dev, 1, &fence) != VK_SUCCESS || vkQueueSubmit(queue, 1, &sub, fence) != VK_SUCCESS)
            return false;
        return vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    }
};

std::atomic<bool> gEnabled{true};

// Never destroyed: the driver may still run at exit.
Device& device() {
    static Device* d = new Device;
    static std::once_flag once;
    std::call_once(once, [] { d->ok = d->open(); });
    return *d;
}

}  // namespace

bool available() {
    if (!gEnabled.load(std::memory_order_relaxed)) return false;
    Device& d = device();
    return d.ok && !d.broken;
}

void setEnabled(bool on) { gEnabled.store(on, std::memory_order_relaxed); }

bool runIntLoop(const IntLoop& L, int32_t* st, size_t n) {
    if (!available() || n == 0 || n > (1u << 30) || L.steps.size() > kSteps || L.state.size() > kState ||
        L.fixed.size() > kFixed || L.next.size() > kNext || L.state.empty())
        return false;
    for (const IntStep& s : L.steps) {
        if (s.d >= kSlots || s.a >= kSlots || s.b >= kSlots || s.c >= kSlots) return false;
        if (s.keyAt >= 0 && (size_t(s.keyAt) + L.passes > L.nkeys)) return false;
    }
    for (uint16_t s : L.state) if (s >= kSlots) return false;
    for (const auto& f : L.fixed) if (f.first >= kSlots) return false;
    for (const auto& x : L.next) if (x.first >= kSlots || x.second >= kSlots) return false;
    Device& D = device();
    std::lock_guard<std::mutex> lk(D.mu);
    if (D.broken) return false;
    int32_t cv[90] = {};
    cv[0] = int32_t(L.steps.size()), cv[1] = int32_t(L.state.size()), cv[2] = int32_t(L.fixed.size()),
    cv[3] = int32_t(L.next.size());
    for (size_t i = 0; i < L.steps.size(); ++i) {
        const IntStep& s = L.steps[i];
        int32_t* c = cv + 10 + 10 * i;
        c[0] = s.op.kind, c[1] = s.op.mod, c[2] = s.op.c, c[3] = s.a, c[4] = s.b, c[5] = s.c, c[6] = s.d, c[7] = s.keyAt >= 0;
    }
    for (size_t k = 0; k < L.state.size(); ++k) cv[50 + k] = L.state[k];
    for (size_t k = 0; k < L.fixed.size(); ++k) cv[60 + k] = L.fixed[k].first;
    for (size_t k = 0; k < L.next.size(); ++k) cv[70 + k] = L.next[k].first, cv[80 + k] = L.next[k].second;
    const VkPipeline pipe = D.pipeline(cv);
    if (!pipe) return false;
    const size_t bytes = L.state.size() * n * sizeof(int32_t);
    if (L.passes == 0) return true;
    bool grown = false;
    if (!D.reserve(D.state, bytes, grown)) return false;
    const size_t nk = std::max<size_t>(L.nkeys, 1);
    if (!D.keysValid || D.keyCopy.size() != L.nkeys ||
        (L.nkeys && std::memcmp(D.keyCopy.data(), L.keys, L.nkeys * sizeof(int32_t)) != 0)) {
        D.keysValid = false;
        if (!D.reserve(D.keys, nk * sizeof(int32_t), grown)) return false;
        if (L.nkeys) std::memcpy(D.keys.map, L.keys, L.nkeys * sizeof(int32_t));
        D.keyCopy.assign(L.keys, L.keys + L.nkeys);
        D.keysValid = true;
    }
    if (grown) {
        VkDescriptorBufferInfo bi[2] = {{D.state.buf, 0, VK_WHOLE_SIZE}, {D.keys.buf, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet w[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = D.set;
            w[i].dstBinding = i;
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w[i].pBufferInfo = &bi[i];
        }
        D.vkUpdateDescriptorSets(D.dev, 2, w, 0, nullptr);
    }
    std::memcpy(D.state.map, st, bytes);
    Push pc{};
    for (size_t i = 0; i < L.steps.size(); ++i) {
        const IntStep& s = L.steps[i];
        pc.u[i] = {s.op.imm, s.op.m, s.op.magic, s.keyAt < 0 ? 0 : s.keyAt, s.add};
    }
    for (size_t k = 0; k < L.fixed.size(); ++k) pc.fixedv[k] = L.fixed[k].second;
    pc.n = uint32_t(n);
    // Each submission kept short (drivers stop long ones): the state stays in the buffer between them.
    const double perPass = double(n) * double(std::max<size_t>(L.steps.size(), 1));
    const uint32_t chunk = uint32_t(std::clamp(2e8 / perPass, 1.0, double(std::max<uint32_t>(L.passes, 1))));
    const uint64_t lanesPer = uint64_t(D.maxGroups) * kGroup;
    for (uint32_t p0 = 0; p0 < L.passes; p0 += chunk) {
        pc.pass0 = int32_t(p0);
        pc.passes = std::min(chunk, L.passes - p0);
        const bool ok = D.submit([&](VkCommandBuffer cb) {
            D.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            D.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, D.layout, 0, 1, &D.set, 0, nullptr);
            for (uint64_t b = 0; b < n; b += lanesPer) {
                pc.base = uint32_t(b);
                D.vkCmdPushConstants(cb, D.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                const uint64_t lanes = std::min<uint64_t>(lanesPer, n - b);
                D.vkCmdDispatch(cb, uint32_t((lanes + kGroup - 1) / kGroup), 1, 1);
            }
            VkMemoryBarrier mb{};
            mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            // For the host, and for the next submission's passes.
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            D.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                                   nullptr, 0, nullptr);
        });
        if (!ok) {
            D.broken = true;  // a lost device stays lost: the CPU does the work from now on
            return false;
        }
    }
    std::memcpy(st, D.state.map, bytes);
    return true;
}

}  // namespace leyenda::gpu
