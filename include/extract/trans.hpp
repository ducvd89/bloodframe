#pragma once

#include <cstdint>
#include <vector>

namespace Extract {

    ///
    /// Translate DXBC bytecode to SPIR-V bytecode.
    ///
    /// @param bytecode The DXBC bytecode to translate.
    /// @param halfPrecision Run what the shader marks as min16float in 16 bits. The SPIR-V then needs the
    ///     shaderFloat16 device feature. Shaders without such marks come out the same either way.
    /// @return The translated SPIR-V bytecode.
    ///
    std::vector<uint8_t> translateShader(std::vector<uint8_t> bytecode, bool halfPrecision = false);

}
