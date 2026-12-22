#pragma once

// Bloodframe: the pass graph of LSFG 4.0 as plain data, without Vulkan.
//
// It says which shader of the Lossless.dll runs when, on which images, and how large its dispatch is.
// The order, sizes and formats were worked out by observing what the dll's own LSFG 4.0 code creates and
// dispatches. context.cpp runs the graph; tests/lsfg4_graph_test.cpp checks it without a GPU.

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace LSFG_4_0 {

    /// The first and last RCDATA id of the LSFG 4.0 shaders in the Lossless.dll.
    constexpr uint32_t kFirstShader = 401;
    constexpr uint32_t kLastShader = 432;
    constexpr size_t kShaderCount = kLastShader - kFirstShader + 1;

    /// What a shader binds, in binding order: constant buffer, samplers, inputs, outputs.
    struct ShaderLayout {
        bool constants{false};     ///< one uniform buffer
        bool borderSampler{false}; ///< linear, transparent black outside the image
        bool edgeSampler{false};   ///< linear, clamped to the edge
        uint8_t inputs{0};         ///< sampled images
        uint8_t outputs{0};        ///< storage images
    };

    /// The layout of a shader by its dll id (kFirstShader .. kLastShader).
    const ShaderLayout& shaderLayout(uint32_t shader);

    enum class ImageFormat : uint8_t { Rgba8, R8, R16f, Rg16f, Rgba16f };

    struct ImageDesc {
        uint32_t width{};
        uint32_t height{};
        ImageFormat format{};
        bool history{false}; ///< read in a later frame than the one that wrote it

        bool operator==(const ImageDesc&) const = default;
    };

    /// An index into Graph::images, or one of these.
    using ImageRef = int32_t;
    constexpr ImageRef kNone = -1;   ///< nothing bound: reads are zero, writes are dropped
    constexpr ImageRef kFrame = -2;  ///< the host's new real frame
    constexpr ImageRef kOutput = -3; ///< the host's generated frame

    struct Pass {
        uint32_t shader{};
        std::vector<ImageRef> inputs;
        std::vector<ImageRef> outputs;
        uint32_t groupsX{};
        uint32_t groupsY{};
    };

    /// The passes with one of the two history slots as the current one. Real frames alternate between
    /// the slots, so the other slot always holds the previous frame.
    struct SlotPasses {
        std::vector<Pass> frame;    ///< per real frame: its colour copy, pyramid and features
        std::vector<Pass> overlay;  ///< per real frame: the mask of still overlays (it has a history)
        std::vector<Pass> flow;     ///< per pair of real frames: motion both ways
        std::vector<Pass> generate; ///< per generated frame: the only passes that depend on its time
    };

    struct Graph {
        uint32_t levels{}; ///< pyramid levels of the motion search
        std::vector<ImageDesc> images;
        std::array<SlotPasses, 2> slots; ///< by the slot of the current frame
    };

    ///
    /// Build the graph.
    ///
    /// @param width Width of the frames.
    /// @param height Height of the frames.
    /// @param flowScale Resolution of the motion search relative to the frames, 0.25 to 1.
    /// @param wideColor The frames are RGBA16F, so their copies are too.
    ///
    /// @throws std::invalid_argument if the frames are too small for a motion search.
    ///
    Graph buildGraph(uint32_t width, uint32_t height, float flowScale, bool wideColor);

}
