#pragma once

#include "common/utils.hpp"
#include "core/buffer.hpp"
#include "core/commandbuffer.hpp"
#include "core/descriptorpool.hpp"
#include "core/descriptorset.hpp"
#include "core/fence.hpp"
#include "core/image.hpp"
#include "core/pipeline.hpp"
#include "core/sampler.hpp"
#include "core/semaphore.hpp"
#include "lsfg_backend.hpp"
#include "v4_0/graph.hpp"

#include <vulkan/vulkan_core.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#ifdef __ANDROID__
struct AHardwareBuffer;
#endif

namespace LSFG_4_0 {

    /// The pool name of a shader; the runtime's loader turns it back into the dll id.
    std::string shaderName(uint32_t shader);

    ///
    /// The LSFG 4.0 images and passes for one pair of input images and a set of output images.
    ///
    /// Vulkan::flowScale is the user-visible scale here (0.25 to 1), not its inverse as in 3.1.
    ///
    class Context {
    public:
        ///
        /// Create a context over images of this device, in VK_IMAGE_LAYOUT_GENERAL whenever present()
        /// is called: the inputs with sampled usage, the outputs with storage usage.
        ///
        /// @throws LSFG::vulkan_error if Vulkan objects fail to initialize.
        /// @throws std::invalid_argument if the frames are too small.
        ///
        Context(LSFG::Vulkan& vk, const std::array<LSFG::Core::Image, 2>& inputs,
            const std::vector<LSFG::Core::Image>& outputs);

#ifdef __ANDROID__
        /// Create a context over AHardwareBuffers shared with the host.
        Context(LSFG::Vulkan& vk, AHardwareBuffer* in0, AHardwareBuffer* in1,
            const std::vector<AHardwareBuffer*>& outN, VkExtent2D extent, VkFormat format);
#endif

        ///
        /// Take the next real frame (the inputs alternate, starting with the first) and generate
        /// frames between it and the one before.
        ///
        /// @param inSem Sync file to wait for before reading the frame; -1 for none. The call owns it,
        ///     also when it throws.
        /// @param count Generated frames, 0 to only take the frame into the history.
        /// @param exportSyncFds Return sync files; if that fails, wait for the GPU instead.
        ///
        /// @throws LSFG::vulkan_error if the context fails to present.
        ///
        LSFG::AndroidFrameSyncFds present(LSFG::Vulkan& vk, int inSem, size_t count, bool exportSyncFds);

        /// Wait for the last present. Returns false when the timeout expires.
        [[nodiscard]] bool waitForLastPresent(LSFG::Vulkan& vk, uint64_t timeoutNs);

        /// Wait for everything submitted, at most LSFG_VK_WAIT_TIMEOUT_MS per present.
        [[nodiscard]] bool waitForCompletion(LSFG::Vulkan& vk);

        Context(const Context&) = delete;
        Context& operator=(const Context&) = delete;
        Context(Context&&) = default;
        Context& operator=(Context&&) = default;
        ~Context() = default;
    private:
        /// A pass of the graph with its Vulkan objects.
        struct Step {
            const Pass* pass{nullptr};
            LSFG::Core::Pipeline pipeline;
            LSFG::Core::DescriptorSet descriptors;
        };

        struct SlotSteps {
            std::vector<Step> frame, overlay, flow;
            /// [generated frames of the present - 1][generated frame]
            std::vector<std::vector<Step>> generate;
        };

        /// The objects of one present, reused after eight more.
        struct Batch {
            LSFG::Core::CommandBuffer analysis;
            std::vector<LSFG::Core::CommandBuffer> generation;
            std::vector<LSFG::Core::Semaphore> inSemaphores;
            std::vector<LSFG::Core::Semaphore> outSemaphores;
            LSFG::Core::Semaphore completeSemaphore;
            LSFG::Core::Fence done; ///< signaled by the last submission
            bool pending{false};
        };

        void build(LSFG::Vulkan& vk);
        Step makeStep(LSFG::Vulkan& vk, const Pass& pass, const LSFG::Core::Image* frame,
            const LSFG::Core::Image* output, const LSFG::Core::Buffer* constants);
        std::vector<Step> makeSteps(LSFG::Vulkan& vk, const std::vector<Pass>& passes, size_t slot);
        void recordInitialization(const LSFG::Core::CommandBuffer& buffer);
        void recordAcquireInput(LSFG::Vulkan& vk, const LSFG::Core::CommandBuffer& buffer, size_t slot);
        void recordReleaseInput(LSFG::Vulkan& vk, const LSFG::Core::CommandBuffer& buffer, size_t slot);
        void recordAcquireOutput(LSFG::Vulkan& vk, const LSFG::Core::CommandBuffer& buffer, size_t index);
        void recordReleaseOutput(LSFG::Vulkan& vk, const LSFG::Core::CommandBuffer& buffer, size_t index);

        std::array<LSFG::Core::Image, 2> inputs;
        std::vector<LSFG::Core::Image> outputs;
        // The host's buffers when the driver cannot use them in shaders directly; else empty.
        std::vector<LSFG::Core::Image> sharedInputs;
        std::vector<LSFG::Core::Image> sharedOutputs;

        Graph graph;
        std::vector<LSFG::Core::Image> images; ///< of the graph
        LSFG::Core::Image emptyInput;          ///< zeros, for inputs a pass has no image for
        // Descriptor sets are freed into their pool, which each of them keeps alive.
        LSFG::Core::DescriptorPool descriptorPool;
        LSFG::Core::Sampler borderSampler;
        LSFG::Core::Sampler edgeSampler;
        LSFG::Core::Buffer frameConstants;
        /// [generated frames of the present - 1][generated frame]
        std::vector<std::vector<LSFG::Core::Buffer>> generateConstants;
        std::array<SlotSteps, 2> slots;
        /// Slot 1's frame passes on the first input: the history before the first frame.
        std::vector<Step> seed;

        std::array<Batch, 8> batches;
        uint64_t frameIndex{0};
    };

}
