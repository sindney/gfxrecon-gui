#define VK_NO_PROTOTYPES
#include <vulkan/vk_layer.h>
#include <android/log.h>
#include <unistd.h>
#include <chrono>
#include <atomic>
#include <fstream>
#include <mutex>
#include <sstream>
#include <cstdio>
#include "pipeline.hpp"
#ifndef VK_LAYER_EXPORT
#define VK_LAYER_EXPORT __attribute__((visibility("default")))
#endif

namespace {
using namespace live;
using Clock = std::chrono::steady_clock;
// Pipeline handles (and even VkDevice objects) can be recycled in one process.
std::atomic<uint64_t> nextPipelineId{0};
struct Row {
    uint64_t id = 0, draws = 0, last = 0;
    std::unique_ptr<Recipe> recipe;
    std::unordered_map<std::string, VkPipeline> variants;
};
struct Bound {
    VkPipeline original;
    bool edited;
};
struct Device {
    VkDevice device;
    PFN_vkGetDeviceProcAddr next;
    std::unordered_map<VkPipeline, Row> pipes;
    std::unordered_map<VkShaderModule, std::shared_ptr<Shader>> shaders;
    std::unordered_map<VkCommandBuffer, Bound> bound;
    std::mutex mutex;
    std::string dir, nonce, mode = "reset", error;
    uint32_t variantCount = 0;
    uint64_t frames = 0, ack = 0, binds = 0, switches = 0, hits = 0, failures = 0, draws = 0;
    VkPipeline selected{}, replacement{};
    uint32_t color = 0;
    Clock::time_point updated{};
    template <class F> F fn(const char* name) const { return reinterpret_cast<F>(next(device, name)); }
    void init() {
        std::ifstream cmd("/proc/self/cmdline");
        std::string pkg;
        std::getline(cmd, pkg, '\0');
        if (pkg.empty() ||
            pkg.find_first_not_of("0123456789._abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") !=
                std::string::npos)
            return;
        dir = "/data/data/" + pkg + "/cache/gfxrecon-vk-live/";
        std::ifstream(dir + "session") >> nonce;
        if (nonce.size() != 32 || nonce.find_first_not_of("0123456789abcdef") != std::string::npos)
            nonce.clear();
        __android_log_print(ANDROID_LOG_INFO, "GFXRECON_VK", "device initialized, session=%s",
                            nonce.empty() ? "unavailable" : "bound");
    }
    void control() {
        uint64_t seq, id;
        std::string op, session;
        uint32_t rgb;
        std::ifstream f(dir + "request");
        if (!(f >> session >> seq >> id >> op >> rgb) || session != nonce || seq <= ack) return;
        ack = seq;
        error.clear();
        if (op == "reset") {
            selected = {};
            replacement = {};
            mode = op;
            return;
        }
        if (selected) {
            error = "rule_conflict";
            return;
        }
        for (auto& [handle, row] : pipes)
            if (row.id == id && row.recipe) {
                if ((op == "uv" || op == "uv_density") && !row.recipe->uv()) {
                    error = "uv_missing";
                    return;
                }
                const std::string key = op + ":" + std::to_string(rgb);
                auto it = row.variants.find(key);
                VkPipeline other{};
                if (it != row.variants.end())
                    other = it->second;
                else {
                    // Never evict a variant that could be referenced by a recorded command buffer.
                    if (variantCount >= 64 || row.variants.size() >= 12) {
                        error = "variant_limit";
                        return;
                    }
                    other = row.recipe->create(device, next, op, rgb);
                    if (!other) {
                        error = "build_failed";
                        ++failures;
                        return;
                    }
                    row.variants.emplace(key, other);
                    ++variantCount;
                }
                selected = handle;
                replacement = other;
                mode = op;
                color = rgb;
                return;
            }
        error = "stale_pipeline";
    }
    void snapshot() {
        ++frames;
        const auto now = Clock::now();
        if (nonce.empty() || now - updated < std::chrono::milliseconds(200)) return;
        updated = now;
        control();
        std::ostringstream s;
        s << R"({"protocol":1,"nonce":")" << nonce << R"(","pid":)" << getpid() << R"(,"frame":)" << frames
          << R"(,"ack":)" << ack << R"(,"error":")" << error << R"(","mode":")" << mode << R"(","rgb":)"
          << color << R"(,"selected":)" << (selected ? pipes.at(selected).id : 0)
          << R"(,"counters":{"binds_original":)" << binds << R"(,"binds_replacement":)" << switches
          << R"(,"draws_replacement":)" << hits << R"(,"draws_recorded":)" << draws << R"(,"build_failures":)"
          << failures << R"(},"pipelines":[)";
        bool first = true;
        for (const auto& [key, r] : pipes) {
            if (!r.draws) continue;
            if (!first) s << ',';
            first = false;
            s << '[' << r.id << ',' << r.draws << ',' << r.last << ',' << (r.recipe ? 1 : 0) << ','
              << (r.recipe && r.recipe->uv() ? 1 : 0) << ']';
        }
        s << "]}";
        std::ofstream out(dir + "status.tmp");
        out << s.str();
        out.close();
        if (out) std::rename((dir + "status.tmp").c_str(), (dir + "status").c_str());
    }
};
std::mutex dispatchMutex;
PFN_vkGetInstanceProcAddr nextI{};
VkInstance instance{};
std::unordered_map<void*, std::shared_ptr<Device>> devices;
template <class T> void* key(T handle) { return *reinterpret_cast<void**>(handle); }
template <class T> auto get(T h) {
    std::lock_guard<std::mutex> lock(dispatchMutex);
    auto it = devices.find(key(h));
    // Dispatchable children use their device's dispatch key. Never
    // substitute a different device if the loader gives us an unknown key.
    return it != devices.end() ? it->second : nullptr;
}
template <class T> T* link(const void* head, VkStructureType type) {
    for (auto* p = (const VkBaseInStructure*)head; p; p = p->pNext)
        if (p->sType == type && ((T*)p)->function == VK_LAYER_LINK_INFO) return (T*)p;
    return nullptr;
}
VkResult VKAPI_CALL createInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* alloc,
                                   VkInstance* out) {
    auto ci = link<VkLayerInstanceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);
    if (!ci || !ci->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    auto next = ci->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    ci->u.pLayerInfo = ci->u.pLayerInfo->pNext;
    auto fn = (PFN_vkCreateInstance)next(nullptr, "vkCreateInstance");
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    auto result = fn(info, alloc, out);
    if (result == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        nextI = next;
        instance = *out;
    }
    return result;
}
VkResult VKAPI_CALL createDevice(VkPhysicalDevice gpu, const VkDeviceCreateInfo* info,
                                 const VkAllocationCallbacks* alloc, VkDevice* out) {
    auto ci = link<VkLayerDeviceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);
    if (!ci || !ci->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    auto n = ci->u.pLayerInfo;
    ci->u.pLayerInfo = n->pNext;
    VkInstance parent;
    {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        parent = instance;
    }
    auto fn = (PFN_vkCreateDevice)n->pfnNextGetInstanceProcAddr(parent, "vkCreateDevice");
    auto next = n->pfnNextGetDeviceProcAddr;
    if (!fn || !next) return VK_ERROR_INITIALIZATION_FAILED;
    auto result = fn(gpu, info, alloc, out);
    if (result == VK_SUCCESS) {
        auto d = std::make_shared<Device>();
        d->device = *out;
        d->next = next;
        std::lock_guard<std::mutex> lock(dispatchMutex);
        if (devices.empty()) d->init();
        devices[key(*out)] = d;
    }
    return result;
}
#define NEXT(name) d->fn<PFN_vk##name>("vk" #name)
void VKAPI_CALL destroyDevice(VkDevice dev, const VkAllocationCallbacks* a) {
    auto d = get(dev);
    if (!d) return;
    {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        devices.erase(key(dev));
    }
    for (auto& [_, r] : d->pipes)
        for (auto& v : r.variants)
            NEXT(DestroyPipeline)(dev, v.second, nullptr);
    NEXT(DestroyDevice)(dev, a);
}
VkResult VKAPI_CALL shader(VkDevice dev, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* a,
                           VkShaderModule* out) {
    auto d = get(dev);
    if (!d) return VK_ERROR_DEVICE_LOST;
    auto result = NEXT(CreateShaderModule)(dev, info, a, out);
    if (result == VK_SUCCESS && !d->nonce.empty() && info->codeSize <= 4 * 1024 * 1024 &&
        info->codeSize % 4 == 0 && !info->pNext) {
        auto record = std::make_shared<Shader>();
        record->code.assign(info->pCode, info->pCode + info->codeSize / 4);
        record->outputs = inspect(record->code);
        std::lock_guard<std::mutex> lock(d->mutex);
        d->shaders[*out] = record;
    }
    return result;
}
void VKAPI_CALL dropShader(VkDevice dev, VkShaderModule m, const VkAllocationCallbacks* a) {
    auto d = get(dev);
    if (!d) return;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        d->shaders.erase(m);
    }
    NEXT(DestroyShaderModule)(dev, m, a);
}
VkResult VKAPI_CALL createPipes(VkDevice dev, VkPipelineCache cache, uint32_t count,
                                const VkGraphicsPipelineCreateInfo* info, const VkAllocationCallbacks* a,
                                VkPipeline* out) {
    auto d = get(dev);
    if (!d) return VK_ERROR_DEVICE_LOST;
    auto result = NEXT(CreateGraphicsPipelines)(dev, cache, count, info, a, out);
    if (result != VK_SUCCESS || d->nonce.empty()) return result;
    std::lock_guard<std::mutex> lock(d->mutex);
    for (uint32_t i = 0; i < count; i++)
        if (out[i] && d->pipes.size() < 4096) {
            auto& r = d->pipes[out[i]];
            r.id = ++nextPipelineId;
            auto recipe = std::make_unique<Recipe>();
            if (recipe->save(info[i], d->shaders)) r.recipe = std::move(recipe);
        }
    return result;
}
void VKAPI_CALL destroyPipe(VkDevice dev, VkPipeline handle, const VkAllocationCallbacks* a) {
    auto d = get(dev);
    if (!d) return;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        if (handle && handle == d->selected) {
            d->selected = {};
            d->replacement = {};
            d->mode = "reset";
            d->error = "target_destroyed";
        }
        auto it = d->pipes.find(handle);
        if (it != d->pipes.end()) {
            for (auto& v : it->second.variants)
                NEXT(DestroyPipeline)(dev, v.second, nullptr);
            d->variantCount -= it->second.variants.size();
            d->pipes.erase(it);
        }
    }
    NEXT(DestroyPipeline)(dev, handle, a);
}
#define DROP_PARENT(type, name, field)                                                                       \
    void VKAPI_CALL name(VkDevice dev, Vk##type handle, const VkAllocationCallbacks* a) {                    \
        auto d = get(dev);                                                                                   \
        if (!d) return;                                                                                      \
        {                                                                                                    \
            std::lock_guard<std::mutex> lock(d->mutex);                                                      \
            for (auto& row : d->pipes)                                                                       \
                if (row.second.recipe && row.second.recipe->ci.field == handle) row.second.recipe.reset();   \
        }                                                                                                    \
        NEXT(Destroy##type)(dev, handle, a);                                                                 \
    }
DROP_PARENT(PipelineLayout, dropLayout, layout)
DROP_PARENT(RenderPass, dropPass, renderPass)
VkResult VKAPI_CALL begin(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info) {
    auto d = get(cmd);
    if (!d) return VK_ERROR_DEVICE_LOST;
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        d->bound.erase(cmd);
    }
    return NEXT(BeginCommandBuffer)(cmd, info);
}
void VKAPI_CALL bind(VkCommandBuffer cmd, VkPipelineBindPoint type, VkPipeline handle) {
    auto d = get(cmd);
    if (!d) return;
    if (type == VK_PIPELINE_BIND_POINT_GRAPHICS && !d->nonce.empty()) {
        std::lock_guard<std::mutex> lock(d->mutex);
        bool swap = d->selected == handle && d->replacement;
        // Commands from a destroyed pool are no longer usable. Bound the
        // tracking table even if command buffers are never reused.
        if (d->bound.size() < 16384 || d->bound.count(cmd)) d->bound[cmd] = {handle, swap};
        if (swap) {
            handle = d->replacement;
            ++d->switches;
        } else
            ++d->binds;
    }
    NEXT(CmdBindPipeline)(cmd, type, handle);
}
inline void record(Device& d, VkCommandBuffer cmd) {
    std::lock_guard<std::mutex> lock(d.mutex);
    auto b = d.bound.find(cmd);
    if (b == d.bound.end()) return;
    auto row = d.pipes.find(b->second.original);
    if (row == d.pipes.end()) return;
    ++row->second.draws;
    row->second.last = d.frames + 1;
    ++d.draws;
    if (b->second.edited) ++d.hits;
}
void VKAPI_CALL draw(VkCommandBuffer cmd, uint32_t count, uint32_t inst, uint32_t start, uint32_t first) {
    auto d = get(cmd);
    if (!d) return;
    record(*d, cmd);
    NEXT(CmdDraw)(cmd, count, inst, start, first);
}
void VKAPI_CALL indexed(VkCommandBuffer cmd, uint32_t count, uint32_t inst, uint32_t start, int32_t offset,
                        uint32_t first) {
    auto d = get(cmd);
    if (!d) return;
    record(*d, cmd);
    NEXT(CmdDrawIndexed)(cmd, count, inst, start, offset, first);
}
#define INDIRECT(name, fn)                                                                                   \
    void VKAPI_CALL name(VkCommandBuffer cmd, VkBuffer buf, VkDeviceSize offset, uint32_t count,             \
                         uint32_t stride) {                                                                  \
        auto d = get(cmd);                                                                                   \
        if (!d) return;                                                                                      \
        record(*d, cmd);                                                                                     \
        NEXT(fn)(cmd, buf, offset, count, stride);                                                           \
    }
INDIRECT(indirect, CmdDrawIndirect)
INDIRECT(indexedIndirect, CmdDrawIndexedIndirect)
VkResult VKAPI_CALL present(VkQueue q, const VkPresentInfoKHR* info) {
    auto d = get(q);
    if (!d) return VK_ERROR_DEVICE_LOST;
    const auto result = NEXT(QueuePresentKHR)(q, info);
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
        std::lock_guard<std::mutex> lock(d->mutex);
        d->snapshot();
    }
    return result;
}
#define HOOK(symbol, handler)                                                                                \
    if (!std::strcmp(name, "vk" #symbol)) return (PFN_vkVoidFunction)handler
PFN_vkVoidFunction hook(const char* name) {
    HOOK(DestroyDevice, destroyDevice);
    HOOK(CreateGraphicsPipelines, createPipes);
    HOOK(DestroyPipeline, destroyPipe);
    HOOK(DestroyPipelineLayout, dropLayout);
    HOOK(DestroyRenderPass, dropPass);
    HOOK(CreateShaderModule, shader);
    HOOK(DestroyShaderModule, dropShader);
    HOOK(CmdBindPipeline, bind);
    HOOK(BeginCommandBuffer, begin);
    HOOK(CmdDraw, draw);
    HOOK(CmdDrawIndexed, indexed);
    HOOK(CmdDrawIndirect, indirect);
    HOOK(CmdDrawIndexedIndirect, indexedIndirect);
    HOOK(QueuePresentKHR, present);
    return nullptr;
}
PFN_vkVoidFunction VKAPI_CALL gdpa(VkDevice dev, const char* name) {
    HOOK(GetDeviceProcAddr, gdpa);
    if (!dev) return nullptr;
    auto d = get(dev);
    if (!d) return nullptr;
    auto next = d->next(dev, name);
    auto fn = hook(name);
    return next && fn ? fn : next;
}
PFN_vkVoidFunction VKAPI_CALL gipa(VkInstance i, const char* name) {
    HOOK(GetInstanceProcAddr, gipa);
    HOOK(GetDeviceProcAddr, gdpa);
    HOOK(CreateInstance, createInstance);
    HOOK(CreateDevice, createDevice);
    if (auto h = hook(name)) return h;
    PFN_vkGetInstanceProcAddr next;
    {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        next = nextI;
    }
    return next ? next(i, name) : nullptr;
}
} // namespace
#include "loader-exports.inc"
