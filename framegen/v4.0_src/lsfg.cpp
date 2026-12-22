#include <volk.h>
#include <vulkan/vulkan_core.h>

#include "lsfg_4_0.hpp"
#include "v4_0/context.hpp"
#include "v4_0/shader.hpp"
#include "common/exception.hpp"
#include "common/utils.hpp"
#include "core/commandpool.hpp"
#include "core/instance.hpp"
#include "pool/resourcepool.hpp"
#include "pool/shaderpool.hpp"

#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>

#include <unistd.h>

using namespace LSFG;

static_assert(LSFG_4_0::firstShader == LSFG_4_0::kFirstShader && LSFG_4_0::lastShader == LSFG_4_0::kLastShader);

namespace {

    struct Signature {
        DeviceIdentity identity;
        VkFormat sharedFormat;
        bool isHdr;
        float flowScale;
        uint64_t generationCount;

        bool operator==(const Signature&) const = default;
    };

    // Destroyed in reverse order: the contexts before the device, the device before the instance.
    struct Runtime {
        Signature signature;
        Core::Instance instance;
        Vulkan vk;
        std::map<int32_t, LSFG_4_0::Context> contexts;
        // Contexts to delete whose work did not finish in time.
        std::set<int32_t> retired;
    };

    std::optional<Runtime> runtime;
    int32_t nextId = 0;
    std::mutex runtimeMutex;

    // Deletes the retired contexts whose work has finished by now, and the runtime with the last one.
    void collectRetired() {
        if (!runtime.has_value() || runtime->retired.empty())
            return;
        std::erase_if(runtime->retired, [](int32_t id) {
            const auto it = runtime->contexts.find(id);
            if (it != runtime->contexts.end() && !it->second.waitForCompletion(runtime->vk))
                return false;
            runtime->contexts.erase(id);
            return true;
        });
        if (runtime->contexts.empty())
            runtime.reset();
    }

    Runtime& requireRuntime() {
        if (!runtime.has_value())
            throw LSFG::vulkan_error(VK_ERROR_INITIALIZATION_FAILED, "LSFG 4.0 not initialized");
        return *runtime;
    }

    std::vector<uint8_t> loadByName(
            const std::function<std::vector<uint8_t>(uint32_t)>& loader, const std::string& name) {
        for (uint32_t id = LSFG_4_0::kFirstShader; id <= LSFG_4_0::kLastShader; ++id) {
            if (LSFG_4_0::shaderName(id) != name)
                continue;
            auto spirv = loader(id);
            if (LSFG_4_0::widensWorkgroup(id))
                LSFG_4_0::widenWorkgroup(spirv);
            return spirv;
        }
        throw std::invalid_argument("LSFG 4.0: unknown shader " + name);
    }

}

void LSFG_4_0::initialize(const DeviceIdentity& identity, VkFormat sharedFormat,
        bool isHdr, float flowScale, uint64_t generationCount,
        const std::function<std::vector<uint8_t>(uint32_t)>& loader) {
    const std::scoped_lock lock(runtimeMutex);
    const Signature signature{ identity, sharedFormat, isHdr, flowScale, generationCount };

    collectRetired();
    if (runtime.has_value()) {
        if (runtime->signature == signature)
            return;
        if (!runtime->contexts.empty())
            throw std::runtime_error("Cannot reconfigure LSFG runtime while contexts are active");
        runtime.reset();
    }

    Core::Instance instance;
    Vulkan vk{
        .device{ instance, identity, sharedFormat },
        .generationCount = generationCount,
        .flowScale = flowScale,
        .isHdr = isHdr,
    };
    vk.commandPool = Core::CommandPool(vk.device);
    vk.resources = Pool::ResourcePool(isHdr, flowScale);
    vk.shaders = Pool::ShaderPool(
        [loader](const std::string& name) { return loadByName(loader, name); },
        vk.device.getDiagnostics().spirvTargetVersion);
    runtime.emplace(Runtime{
        .signature = signature,
        .instance = std::move(instance),
        .vk = std::move(vk),
        .contexts = {},
        .retired = {},
    });
}

BackendDiagnostics LSFG_4_0::getBackendDiagnostics() {
    const std::scoped_lock lock(runtimeMutex);
    return requireRuntime().vk.device.getDiagnostics();
}

#ifdef __ANDROID__
int32_t LSFG_4_0::createContextFromAHB(AHardwareBuffer* in0, AHardwareBuffer* in1,
        const std::vector<AHardwareBuffer*>& outN, VkExtent2D extent, VkFormat format) {
    const std::scoped_lock lock(runtimeMutex);
    auto& active = requireRuntime();
    if (outN.size() != active.vk.generationCount)
        throw std::invalid_argument("LSFG output-count mismatch: expected="
            + std::to_string(active.vk.generationCount) + " actual=" + std::to_string(outN.size()));

    const int32_t id = nextId;
    active.contexts.emplace(id, Context(active.vk, in0, in1, outN, extent, format));
    nextId = id == INT32_MAX ? 0 : id + 1;
    return id;
}

AndroidFrameSyncFds LSFG_4_0::presentContextExportSyncFd(int32_t id, int inSem, size_t generationCount) {
    const std::scoped_lock lock(runtimeMutex);
    if (!runtime.has_value() || !runtime->contexts.contains(id)) {
        if (inSem >= 0) ::close(inSem);
        throw LSFG::vulkan_error(VK_ERROR_UNKNOWN, "Context not found");
    }
    return runtime->contexts.at(id).present(runtime->vk, inSem, generationCount, true);
}
#endif

bool LSFG_4_0::waitContext(int32_t id, uint64_t timeoutNs) {
    const std::scoped_lock lock(runtimeMutex);
    if (!runtime.has_value())
        return false;
    const auto it = runtime->contexts.find(id);
    return it != runtime->contexts.end() && it->second.waitForLastPresent(runtime->vk, timeoutNs);
}

void LSFG_4_0::deleteContext(int32_t id) {
    const std::scoped_lock lock(runtimeMutex);
    if (!runtime.has_value() || !runtime->contexts.contains(id))
        return;
    runtime->retired.insert(id);
    collectRetired();
    if (runtime.has_value() && runtime->retired.contains(id))
        std::cerr << "lsfg-vk: framegen teardown timed out; retaining context resources for retry\n";
}

void LSFG_4_0::finalize() {
    const std::scoped_lock lock(runtimeMutex);
    if (!runtime.has_value())
        return;
    if (runtime->contexts.empty()) {
        runtime.reset();
        return;
    }
    for (const auto& [id, context] : runtime->contexts)
        runtime->retired.insert(id);
    collectRetired();
    if (runtime.has_value())
        std::cerr << "lsfg-vk: framegen finalize timed out; retaining Vulkan resources for retry\n";
}
