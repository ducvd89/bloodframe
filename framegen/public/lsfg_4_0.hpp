#pragma once

#include <vulkan/vulkan_core.h>
#include "lsfg_backend.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#ifdef __ANDROID__
struct AHardwareBuffer;
#endif

/// Bloodframe: Lossless Scaling Frame Generation 4.0 (Lossless Scaling 3.3 and newer).
///
/// One runtime at a time; every call is serialized. After the last context was deleted the runtime is
/// gone and initialize() starts it again.
namespace LSFG_4_0 {

    /// The Lossless.dll resource ids of the shaders: all of these, as DXBC.
    constexpr uint32_t firstShader = 401;
    constexpr uint32_t lastShader = 432;

    ///
    /// Initialize the LSFG 4.0 runtime.
    ///
    /// @param identity The physical device and driver to use.
    /// @param sharedFormat The format of the images shared with the host.
    /// @param isHdr Whether the images are in HDR format.
    /// @param flowScale Resolution of the motion search relative to the frames, 0.25 to 1. (The 3.1
    ///     runtimes take the inverse.)
    /// @param generationCount Number of output images of every context.
    /// @param loader Function to load the SPIR-V of a shader by its Lossless.dll id (firstShader to lastShader).
    ///
    /// @throws LSFG::vulkan_error if Vulkan objects fail to initialize.
    ///
    __attribute__((visibility("default")))
    void initialize(const LSFG::DeviceIdentity& identity, VkFormat sharedFormat,
        bool isHdr, float flowScale, uint64_t generationCount,
        const std::function<std::vector<uint8_t>(uint32_t)>& loader);

    /// Return immutable capability/provenance diagnostics for the selected backend.
    __attribute__((visibility("default")))
    LSFG::BackendDiagnostics getBackendDiagnostics();

#ifdef __ANDROID__
    ///
    /// Create a context over AHardwareBuffers. Real frames go to in0 and in1 in turn, in0 first.
    ///
    /// @return A unique identifier for the created context.
    ///
    /// @throws LSFG::vulkan_error if the context cannot be created.
    /// @throws std::invalid_argument if the frames are too small.
    ///
    __attribute__((visibility("default")))
    int32_t createContextFromAHB(
        AHardwareBuffer* in0, AHardwareBuffer* in1,
        const std::vector<AHardwareBuffer*>& outN,
        VkExtent2D extent, VkFormat format);

    ///
    /// Hand the next real frame to a context and generate frames between it and the one before.
    ///
    /// @param id Unique identifier of the context to present.
    /// @param inSem Sync file to wait for before reading the frame, or -1. The call owns it.
    /// @param generationCount Generated frames; 0 only takes the frame into the history.
    /// @return Sync files for the outputs and the whole batch, or none if the call waited instead.
    ///
    /// @throws LSFG::vulkan_error if the context cannot be presented.
    ///
    __attribute__((visibility("default")))
    LSFG::AndroidFrameSyncFds presentContextExportSyncFd(
        int32_t id, int inSem, size_t generationCount);
#endif

    /// Wait for the most recent present of a context. Returns false when the timeout expires.
    __attribute__((visibility("default")))
    bool waitContext(int32_t id, uint64_t timeoutNs);

    /// Delete a context.
    __attribute__((visibility("default")))
    void deleteContext(int32_t id);

    /// Deinitialize the runtime.
    __attribute__((visibility("default")))
    void finalize();

}
