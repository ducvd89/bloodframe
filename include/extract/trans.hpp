#pragma once

#include <cstdint>
#include <vector>

namespace Extract {

    ///
    /// Translate DXBC bytecode to SPIR-V bytecode.
    ///
    /// @param bytecode The DXBC bytecode to translate.
    /// @return The translated SPIR-V bytecode.
    ///
    std::vector<uint8_t> translateShader(std::vector<uint8_t> bytecode);

    ///
    /// Translate DXBC bytecode to SPIR-V bytecode, with what the shader marks as min16float in 16 bits.
    ///
    /// The SPIR-V needs the shaderFloat16 device feature. A shader without such marks comes out the same
    /// as from translateShader().
    ///
    /// @param bytecode The DXBC bytecode to translate.
    /// @return The translated SPIR-V bytecode.
    ///
    std::vector<uint8_t> translateShaderMin16(std::vector<uint8_t> bytecode);

}
