#include "v4_0/shader.hpp"

#include <cstddef>
#include <cstring>
#include <optional>
#include <stdexcept>

namespace {

    // From the SPIR-V specification; the framegen has no copy of its header.
    constexpr uint32_t kMagic = 0x07230203;
    constexpr size_t kHeaderWords = 5;
    constexpr uint32_t kOpExecutionMode = 16;
    constexpr uint32_t kOpVariable = 59;
    constexpr uint32_t kOpDecorate = 71;
    constexpr uint32_t kOpMemberDecorate = 72;
    constexpr uint32_t kOpControlBarrier = 224;
    constexpr uint32_t kModeLocalSize = 17;
    constexpr uint32_t kDecorationBuiltIn = 11;
    constexpr uint32_t kBuiltInGlobalInvocationId = 28;
    constexpr uint32_t kStorageWorkgroup = 4;

    uint32_t wordAt(const std::vector<uint8_t>& spirv, size_t index) {
        uint32_t word{};
        std::memcpy(&word, spirv.data() + index * sizeof(word), sizeof(word));
        return word;
    }

}

bool LSFG_4_0::widensWorkgroup(uint32_t shader) {
    return (shader >= 405 && shader <= 415) || (shader >= 422 && shader <= 426) || shader == 432;
}

void LSFG_4_0::widenWorkgroup(std::vector<uint8_t>& spirv) {
    const size_t words = spirv.size() / sizeof(uint32_t);
    if (spirv.size() % sizeof(uint32_t) != 0 || words < kHeaderWords || wordAt(spirv, 0) != kMagic)
        throw std::invalid_argument("LSFG 4.0: not a SPIR-V shader");

    std::optional<size_t> height;
    for (size_t i = kHeaderWords; i < words;) {
        const uint32_t opcode = wordAt(spirv, i) & 0xFFFFU;
        const size_t length = wordAt(spirv, i) >> 16U;
        if (length == 0 || length > words - i)
            throw std::invalid_argument("LSFG 4.0: broken SPIR-V shader");
        const auto operand = [&](size_t index) { return index < length ? wordAt(spirv, i + index) : 0; };

        if (opcode == kOpExecutionMode && operand(2) == kModeLocalSize) {
            if (length != 6 || operand(3) != 8 || operand(4) != 4 || operand(5) != 1 || height.has_value())
                throw std::invalid_argument("LSFG 4.0: unexpected workgroup size");
            height = i + 4;
        }
        const bool otherBuiltIn =
            (opcode == kOpDecorate && operand(2) == kDecorationBuiltIn && operand(3) != kBuiltInGlobalInvocationId)
            || (opcode == kOpMemberDecorate && operand(3) == kDecorationBuiltIn);
        if (otherBuiltIn || opcode == kOpControlBarrier
                || (opcode == kOpVariable && operand(3) == kStorageWorkgroup))
            throw std::invalid_argument("LSFG 4.0: shader depends on its workgroup size");
        i += length;
    }
    if (!height.has_value())
        throw std::invalid_argument("LSFG 4.0: no workgroup size");
    const uint32_t eight = 8;
    std::memcpy(spirv.data() + *height * sizeof(eight), &eight, sizeof(eight));
}
