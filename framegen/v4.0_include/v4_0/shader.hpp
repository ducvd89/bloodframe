#pragma once

// Bloodframe: what the LSFG 4.0 shaders get changed for mobile GPUs. Neither changes what they compute.

#include <cstdint>
#include <vector>

namespace LSFG_4_0 {

    ///
    /// Whether the graph dispatches a shader in 8x8 workgroups although the dll has it in 8x4.
    ///
    /// The motion shaders are the dll's only ones in groups of 32. An Adreno runs at least 64
    /// invocations at once and does not fill up with another group, so half of it would idle.
    ///
    bool widensWorkgroup(uint32_t shader);

    ///
    /// Make the 8x4 workgroups of a SPIR-V compute shader 8x8.
    ///
    /// @throws std::invalid_argument if they are not 8x4, or if the shader could tell the difference: it
    ///     may only know its position in the whole dispatch, and share nothing within a group.
    ///
    void widenWorkgroup(std::vector<uint8_t>& spirv);

}
