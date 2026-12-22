#include <volk.h>
#include <vulkan/vulkan_core.h>

#include "v4_0/context.hpp"
#include "common/exception.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <utility>

#include <unistd.h>

using namespace LSFG;
using namespace LSFG_4_0;

namespace {

    /// What shaders 401 and 404 read. The Lossless.dll's layout.
    struct Constants {
        std::array<int32_t, 2> inputOffset{};
        uint32_t advancedColorKind{};
        uint32_t hdr{};
        float inverseFlowScale{};
        float timestamp{};
        std::array<uint32_t, 2> padding{};
    };
    static_assert(sizeof(Constants) == 32);

    uint64_t waitTimeoutNs() {
        constexpr uint64_t defaultMs = 250;
        constexpr uint64_t maxMs = 5000;
        const char* raw = std::getenv("LSFG_VK_WAIT_TIMEOUT_MS");
        char* end = nullptr;
        const unsigned long long parsed = raw == nullptr ? 0 : std::strtoull(raw, &end, 10);
        const bool valid = raw != nullptr && end != raw && *end == '\0' && parsed != 0;
        return (valid ? std::min<uint64_t>(parsed, maxMs) : defaultMs) * 1'000'000ULL;
    }

    VkFormat vulkanFormat(ImageFormat format) {
        switch (format) {
            case ImageFormat::Rgba8: return VK_FORMAT_R8G8B8A8_UNORM;
            case ImageFormat::R8: return VK_FORMAT_R8_UNORM;
            case ImageFormat::R16f: return VK_FORMAT_R16_SFLOAT;
            case ImageFormat::Rg16f: return VK_FORMAT_R16G16_SFLOAT;
            case ImageFormat::Rgba16f: return VK_FORMAT_R16G16B16A16_SFLOAT;
        }
        throw std::logic_error("LSFG 4.0: unknown image format");
    }

    struct Access {
        VkPipelineStageFlags2 stage;
        VkAccessFlags2 access;
        VkImageLayout layout;
        uint32_t queueFamily{VK_QUEUE_FAMILY_IGNORED};
    };

    constexpr Access kShaderRead{ VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL };
    constexpr Access kShaderWrite{ VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL };
    constexpr Access kCopyRead{ VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    constexpr Access kCopyWrite{ VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL };
    // The contents do not matter. All commands: also what an earlier present still does with the image.
    constexpr Access kDiscard{ VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, VK_IMAGE_LAYOUT_UNDEFINED };
    // The host's side of a shared buffer. All commands: chains with the wait for the host's semaphore.
    constexpr Access kHost{ VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, VK_IMAGE_LAYOUT_GENERAL,
        VK_QUEUE_FAMILY_EXTERNAL };

    Access onQueue(Access access, uint32_t queueFamily) {
        access.queueFamily = queueFamily;
        return access;
    }

    VkImageMemoryBarrier2 transition(const Core::Image& image, const Access& from, const Access& to) {
        return {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = from.stage,
            .srcAccessMask = from.access,
            .dstStageMask = to.stage,
            .dstAccessMask = to.access,
            .oldLayout = from.layout,
            .newLayout = to.layout,
            .srcQueueFamilyIndex = from.queueFamily,
            .dstQueueFamilyIndex = to.queueFamily,
            .image = image.handle(),
            .subresourceRange = {
                .aspectMask = image.getAspectFlags(), .levelCount = 1, .layerCount = 1,
            },
        };
    }

    void emit(const Core::CommandBuffer& buffer, const std::vector<VkImageMemoryBarrier2>& barriers) {
        const VkDependencyInfo info{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = static_cast<uint32_t>(barriers.size()),
            .pImageMemoryBarriers = barriers.data(),
        };
        Utils::cmdPipelineBarrier2(buffer.handle(), &info);
    }

    void copy(const Core::CommandBuffer& buffer, const Core::Image& from, const Core::Image& to) {
        const VkExtent2D extent = from.getExtent();
        const VkImageCopy region{
            .srcSubresource = { .aspectMask = from.getAspectFlags(), .layerCount = 1 },
            .dstSubresource = { .aspectMask = to.getAspectFlags(), .layerCount = 1 },
            .extent = { extent.width, extent.height, 1 },
        };
        vkCmdCopyImage(buffer.handle(), from.handle(), kCopyRead.layout,
            to.handle(), kCopyWrite.layout, 1, &region);
    }

    /// Records passes with a barrier only where one needs what another did. The graph's images all stay
    /// in the general layout, so one memory barrier covers any number of them.
    class PassRecorder {
    public:
        PassRecorder(const Core::CommandBuffer& buffer, size_t imageCount)
            : buffer(buffer), read(imageCount), written(imageCount) {
            // Earlier command buffers may have used anything.
            barrier();
        }

        template<typename Step>
        void run(const std::vector<Step>& steps) {
            for (const auto& step : steps)
                run(step);
        }

        template<typename Step>
        void run(const Step& step) {
            const Pass& pass = *step.pass;
            const bool afterWrite = std::ranges::any_of(pass.inputs,
                [this](ImageRef ref) { return ref >= 0 && written.at(index(ref)); });
            const bool afterUse = std::ranges::any_of(pass.outputs,
                [this](ImageRef ref) { return ref >= 0 && (written.at(index(ref)) || read.at(index(ref))); });
            if (afterWrite || afterUse)
                barrier();

            step.pipeline.bind(buffer);
            step.descriptors.bind(buffer, step.pipeline);
            buffer.dispatch(pass.groupsX, pass.groupsY, 1);

            for (const ImageRef ref : pass.inputs)
                if (ref >= 0) read.at(index(ref)) = true;
            for (const ImageRef ref : pass.outputs)
                if (ref >= 0) written.at(index(ref)) = true;
        }
    private:
        static size_t index(ImageRef ref) { return static_cast<size_t>(ref); }

        void barrier() {
            const VkMemoryBarrier2 memory{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
            };
            const VkDependencyInfo info{
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .memoryBarrierCount = 1,
                .pMemoryBarriers = &memory,
            };
            Utils::cmdPipelineBarrier2(buffer.handle(), &info);
            std::fill(read.begin(), read.end(), false);
            std::fill(written.begin(), written.end(), false);
        }

        const Core::CommandBuffer& buffer;
        std::vector<bool> read;
        std::vector<bool> written;
    };

}

std::string LSFG_4_0::shaderName(uint32_t shader) {
    return "lsfg4/" + std::to_string(shader);
}

Context::Context(Vulkan& vk, const std::array<Core::Image, 2>& inputs,
        const std::vector<Core::Image>& outputs)
        : inputs(inputs), outputs(outputs) {
    this->build(vk);
}

#ifdef __ANDROID__
Context::Context(Vulkan& vk, AHardwareBuffer* in0, AHardwareBuffer* in1,
        const std::vector<AHardwareBuffer*>& outN, VkExtent2D extent, VkFormat format) {
    const auto mode = vk.device.getAhbTransportMode();
    if (mode == AhbTransportMode::Unsupported)
        throw LSFG::vulkan_error(VK_ERROR_FORMAT_NOT_SUPPORTED,
            "No compatible AHardwareBuffer transport path for framegen format");

    const auto import = [&](AHardwareBuffer* buffer, VkImageUsageFlags usage) {
        return Core::Image(vk.device, extent, format, usage, VK_IMAGE_ASPECT_COLOR_BIT, buffer);
    };
    const std::array<AHardwareBuffer*, 2> in{ in0, in1 };
    if (LSFG::ahbInputCopyRequired(mode)) {
        for (size_t i = 0; i < in.size(); ++i) {
            this->sharedInputs.push_back(import(in.at(i), VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
            this->inputs.at(i) = Core::Image(vk.device, extent, format,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        }
    } else {
        for (size_t i = 0; i < in.size(); ++i)
            this->inputs.at(i) = import(in.at(i), VK_IMAGE_USAGE_SAMPLED_BIT);
    }
    for (auto* buffer : outN) {
        if (LSFG::ahbOutputCopyRequired(mode)) {
            this->sharedOutputs.push_back(import(buffer, VK_IMAGE_USAGE_TRANSFER_DST_BIT));
            this->outputs.emplace_back(vk.device, extent, format,
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        } else {
            this->outputs.push_back(import(buffer, VK_IMAGE_USAGE_STORAGE_BIT));
        }
    }
    this->build(vk);
}
#endif

void Context::build(Vulkan& vk) {
    const VkExtent2D extent = this->inputs.at(0).getExtent();
    this->graph = buildGraph(extent.width, extent.height, vk.flowScale,
        this->inputs.at(0).getFormat() == VK_FORMAT_R16G16B16A16_SFLOAT);

    // recordInitialization() clears the history.
    for (const auto& desc : this->graph.images)
        this->images.emplace_back(vk.device, VkExtent2D{ desc.width, desc.height }, vulkanFormat(desc.format),
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    this->emptyInput = Core::Image(vk.device, { 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    this->descriptorPool = Core::DescriptorPool(vk.device);
    this->borderSampler = vk.resources.getSampler(vk.device, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER);
    this->edgeSampler = vk.resources.getSampler(vk.device, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);

    const auto constants = [&vk](float timestamp) {
        const Constants data{
            .advancedColorKind = vk.isHdr ? 2U : 0U,
            .hdr = vk.isHdr ? 1U : 0U,
            .inverseFlowScale = 1.0F / vk.flowScale,
            .timestamp = timestamp,
        };
        return Core::Buffer(vk.device, data, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    };
    this->frameConstants = constants(0.0F);
    for (size_t count = 1; count <= this->outputs.size(); ++count) {
        auto& row = this->generateConstants.emplace_back();
        for (size_t i = 0; i < count; ++i)
            row.push_back(constants(static_cast<float>(i + 1) / static_cast<float>(count + 1)));
    }

    for (size_t slot = 0; slot < 2; ++slot) {
        const auto& passes = this->graph.slots.at(slot);
        auto& steps = this->slots.at(slot);
        steps.frame = this->makeSteps(vk, passes.frame, slot);
        steps.overlay = this->makeSteps(vk, passes.overlay, slot);
        steps.flow = this->makeSteps(vk, passes.flow, slot);
        for (const auto& constantsRow : this->generateConstants) {
            auto& row = steps.generate.emplace_back();
            for (size_t i = 0; i < constantsRow.size(); ++i)
                row.push_back(this->makeStep(vk, passes.generate.front(), nullptr,
                    &this->outputs.at(i), &constantsRow.at(i)));
        }
    }
    this->seed = this->slots.at(1).frame;
    this->seed.front() = this->makeStep(vk, *this->seed.front().pass,
        &this->inputs.at(0), nullptr, &this->frameConstants);

    for (auto& batch : this->batches) {
        batch.done = Core::Fence(vk.device);
        batch.generation.resize(this->outputs.size());
        batch.outSemaphores.resize(this->outputs.size());
    }
}

std::vector<Context::Step> Context::makeSteps(Vulkan& vk, const std::vector<Pass>& passes, size_t slot) {
    std::vector<Step> steps;
    steps.reserve(passes.size());
    for (const auto& pass : passes)
        steps.push_back(this->makeStep(vk, pass, &this->inputs.at(slot), nullptr, &this->frameConstants));
    return steps;
}

Context::Step Context::makeStep(Vulkan& vk, const Pass& pass, const Core::Image* frame,
        const Core::Image* output, const Core::Buffer* constants) {
    const auto& layout = shaderLayout(pass.shader);
    std::vector<std::pair<size_t, VkDescriptorType>> bindings;
    if (layout.constants)
        bindings.emplace_back(1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    if (layout.borderSampler || layout.edgeSampler)
        bindings.emplace_back((layout.borderSampler ? 1 : 0) + (layout.edgeSampler ? 1 : 0),
            VK_DESCRIPTOR_TYPE_SAMPLER);
    bindings.emplace_back(layout.inputs, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    bindings.emplace_back(layout.outputs, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);

    const std::string name = shaderName(pass.shader);
    const auto shader = vk.shaders.getShader(vk.device, name, bindings);
    Step step{
        .pass = &pass,
        .pipeline = vk.shaders.getPipeline(vk.device, name),
        .descriptors = Core::DescriptorSet(vk.device, this->descriptorPool, shader),
    };

    auto update = step.descriptors.update(vk.device);
    if (layout.constants)
        update.add(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, *constants);
    if (layout.borderSampler)
        update.add(VK_DESCRIPTOR_TYPE_SAMPLER, this->borderSampler);
    if (layout.edgeSampler)
        update.add(VK_DESCRIPTOR_TYPE_SAMPLER, this->edgeSampler);
    for (const ImageRef ref : pass.inputs) {
        // An image of zeros reads like the dll's unbound slot, whether or not the driver has null
        // descriptors: no shader asks for the size of an input that can be missing.
        const auto& image = ref == kNone ? this->emptyInput
            : ref == kFrame ? *frame : this->images.at(static_cast<size_t>(ref));
        update.add(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, image);
    }
    for (const ImageRef ref : pass.outputs) {
        if (ref == kNone)
            update.add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        else
            update.add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                ref == kOutput ? *output : this->images.at(static_cast<size_t>(ref)));
    }
    update.build();
    return step;
}

// Every image to the general layout, all zeros. Zero is what the dll's history starts from.
void Context::recordInitialization(const Core::CommandBuffer& buffer) {
    std::vector<Core::Image> cleared = this->images;
    cleared.push_back(this->emptyInput);

    std::vector<VkImageMemoryBarrier2> barriers;
    barriers.reserve(cleared.size());
    for (const auto& image : cleared)
        barriers.push_back(transition(image, kDiscard, kCopyWrite));
    emit(buffer, barriers);

    const VkClearColorValue zero{};
    for (const auto& image : cleared) {
        const VkImageSubresourceRange range{
            .aspectMask = image.getAspectFlags(), .levelCount = 1, .layerCount = 1,
        };
        vkCmdClearColorImage(buffer.handle(), image.handle(), kCopyWrite.layout, &zero, 1, &range);
    }

    constexpr Access anyShaderUse{ VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL };
    barriers.clear();
    for (const auto& image : cleared)
        barriers.push_back(transition(image, kCopyWrite, anyShaderUse));
    emit(buffer, barriers);
}

void Context::recordAcquireInput(Vulkan& vk, const Core::CommandBuffer& buffer, size_t slot) {
    const uint32_t family = vk.device.getComputeFamilyIdx();
    const auto& local = this->inputs.at(slot);
    if (!this->sharedInputs.empty()) {
        const auto& shared = this->sharedInputs.at(slot);
        emit(buffer, { transition(shared, kHost, onQueue(kCopyRead, family)),
                       transition(local, kDiscard, kCopyWrite) });
        copy(buffer, shared, local);
        emit(buffer, { transition(local, kCopyWrite, kShaderRead),
                       transition(shared, onQueue(kCopyRead, family), kHost) });
    } else if (local.isExternalShared()) {
        emit(buffer, { transition(local, kHost, onQueue(kShaderRead, family)) });
    }
}

void Context::recordReleaseInput(Vulkan& vk, const Core::CommandBuffer& buffer, size_t slot) {
    const auto& local = this->inputs.at(slot);
    if (local.isExternalShared())
        emit(buffer, { transition(local, onQueue(kShaderRead, vk.device.getComputeFamilyIdx()), kHost) });
}

void Context::recordAcquireOutput(Vulkan& vk, const Core::CommandBuffer& buffer, size_t index) {
    const auto& local = this->outputs.at(index);
    if (!this->sharedOutputs.empty())
        emit(buffer, { transition(local, kDiscard, kShaderWrite) });
    else if (local.isExternalShared())
        emit(buffer, { transition(local, kHost, onQueue(kShaderWrite, vk.device.getComputeFamilyIdx())) });
}

void Context::recordReleaseOutput(Vulkan& vk, const Core::CommandBuffer& buffer, size_t index) {
    const uint32_t family = vk.device.getComputeFamilyIdx();
    const auto& local = this->outputs.at(index);
    if (!this->sharedOutputs.empty()) {
        const auto& shared = this->sharedOutputs.at(index);
        emit(buffer, { transition(local, kShaderWrite, kCopyRead),
                       transition(shared, kHost, onQueue(kCopyWrite, family)) });
        copy(buffer, local, shared);
        emit(buffer, { transition(shared, onQueue(kCopyWrite, family), kHost) });
    } else if (local.isExternalShared()) {
        emit(buffer, { transition(local, onQueue(kShaderWrite, family), kHost) });
    }
}

LSFG::AndroidFrameSyncFds Context::present(Vulkan& vk, int inSem, size_t count, bool exportSyncFds) {
    // First of all, so that the sync file is owned whatever fails after this.
    std::vector<Core::Semaphore> waits;
    if (inSem >= 0)
        waits.emplace_back(vk.device, inSem, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT);
    if (count > this->outputs.size())
        throw std::invalid_argument("LSFG 4.0: more generated frames than output images");

    auto& batch = this->batches.at(this->frameIndex % this->batches.size());
    if (batch.pending) {
        if (!batch.done.wait(vk.device, waitTimeoutNs()))
            throw LSFG::vulkan_error(VK_TIMEOUT, "Fence wait timed out");
        batch.pending = false;
    }
    batch.inSemaphores = waits;

    LSFG::AndroidFrameSyncFds sync{};
    bool exporting = exportSyncFds;
    if (exporting) {
        try {
            constexpr auto type = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            for (size_t i = 0; i < count; ++i)
                batch.outSemaphores.at(i) = Core::Semaphore(vk.device, type);
            batch.completeSemaphore = Core::Semaphore(vk.device, type);
        } catch (const std::exception& e) {
            std::cerr << "lsfg-vk: LSFG 4.0 SYNC_FD setup failed: " << e.what()
                      << "; using bounded host fallback\n";
            exporting = false;
        }
    }

    // The real frame: everything but the generated frames, which only differ in their time.
    const size_t slot = this->frameIndex % 2;
    const auto& steps = this->slots.at(slot);
    batch.analysis = Core::CommandBuffer(vk.device, vk.commandPool);
    batch.analysis.begin();
    if (this->frameIndex == 0)
        this->recordInitialization(batch.analysis);
    this->recordAcquireInput(vk, batch.analysis, slot);
    {
        PassRecorder passes(batch.analysis, this->images.size());
        // Nothing came before the first frame: it is its own predecessor, so what is generated is that
        // frame (the overlay mask finds all of it still).
        if (this->frameIndex == 0)
            passes.run(this->seed);
        passes.run(steps.frame);
        passes.run(steps.overlay);
        if (count > 0)
            passes.run(steps.flow);
    }
    this->recordReleaseInput(vk, batch.analysis, slot);
    batch.analysis.end();

    for (size_t i = 0; i < count; ++i) {
        auto& buffer = batch.generation.at(i);
        buffer = Core::CommandBuffer(vk.device, vk.commandPool);
        buffer.begin();
        this->recordAcquireOutput(vk, buffer, i);
        PassRecorder(buffer, this->images.size()).run(steps.generate.at(count - 1).at(i));
        this->recordReleaseOutput(vk, buffer, i);
        buffer.end();
    }

    // One queue: the barriers order the submissions, and the fence of the last covers all of them.
    batch.done.reset(vk.device);
    const VkQueue queue = vk.device.getComputeQueue();
    for (size_t i = 0; i <= count; ++i) {
        const bool last = i == count;
        std::vector<Core::Semaphore> signals;
        if (exporting && i > 0)
            signals.push_back(batch.outSemaphores.at(i - 1));
        if (exporting && last)
            signals.push_back(batch.completeSemaphore);
        auto& buffer = i == 0 ? batch.analysis : batch.generation.at(i - 1);
        buffer.submit(queue, last ? std::optional(batch.done) : std::nullopt,
            i == 0 ? waits : std::vector<Core::Semaphore>{}, std::nullopt, signals, std::nullopt);
    }
    batch.pending = true;
    this->frameIndex++;

    if (exporting) {
        constexpr auto type = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        try {
            for (size_t i = 0; i < count; ++i)
                sync.outputReadyFds.push_back(batch.outSemaphores.at(i).exportFd(vk.device, type));
            sync.batchCompleteFd = batch.completeSemaphore.exportFd(vk.device, type);
            sync.gpuDependenciesExported = true;
        } catch (const std::exception& e) {
            for (const int fd : sync.outputReadyFds)
                if (fd >= 0) ::close(fd);
            sync = {};
            std::cerr << "lsfg-vk: LSFG 4.0 SYNC_FD export failed: " << e.what()
                      << "; using bounded host fallback\n";
        }
    }
    if (exportSyncFds && !sync.gpuDependenciesExported) {
        if (!batch.done.wait(vk.device, waitTimeoutNs()))
            throw LSFG::vulkan_error(VK_TIMEOUT, "Framegen output fallback wait timed out");
        batch.pending = false;
        sync.hostWaitFallback = true;
    }
    return sync;
}

bool Context::waitForLastPresent(Vulkan& vk, uint64_t timeoutNs) {
    if (this->frameIndex == 0)
        return true;
    auto& batch = this->batches.at((this->frameIndex - 1) % this->batches.size());
    if (batch.pending && !batch.done.wait(vk.device, timeoutNs))
        return false;
    batch.pending = false;
    return true;
}

bool Context::waitForCompletion(Vulkan& vk) {
    for (auto& batch : this->batches) {
        if (batch.pending && !batch.done.wait(vk.device, waitTimeoutNs()))
            return false;
        batch.pending = false;
    }
    return true;
}
