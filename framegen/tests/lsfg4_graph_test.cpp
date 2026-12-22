// Host test of the LSFG 4.0 pass graph (v4_0/graph.hpp): no GPU and no Lossless.dll needed.
//
//   lsfg4-graph-test                            check the graph at many sizes
//   lsfg4-graph-test --dump W H SCALE WIDE      print it, to compare with another trace
#include "v4_0/graph.hpp"
#include "v4_0/shader.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

using namespace LSFG_4_0;

namespace {

void require(bool value, const std::string& message) {
    if (!value) throw std::runtime_error(message);
}

const char* formatName(ImageFormat format) {
    switch (format) {
        case ImageFormat::Rgba8: return "RGBA8";
        case ImageFormat::R8: return "R8";
        case ImageFormat::R16f: return "R16F";
        case ImageFormat::Rg16f: return "RG16F";
        case ImageFormat::Rgba16f: return "RGBA16F";
    }
    return "?";
}

void printRefs(const std::vector<ImageRef>& refs) {
    for (size_t i = 0; i < refs.size(); ++i)
        if (refs[i] != kNone) std::printf(" %zu:%d", i, refs[i]);
}

void dump(const Graph& graph) {
    std::printf("levels %u\n", graph.levels);
    for (size_t i = 0; i < graph.images.size(); ++i) {
        const auto& image = graph.images[i];
        std::printf("image %zu %ux%u %s\n", i, image.width, image.height, formatName(image.format));
    }
    for (size_t slot = 0; slot < 2; ++slot) {
        const auto& passes = graph.slots[slot];
        constexpr std::array<const char*, 4> stages{ "frame", "overlay", "flow", "generate" };
        const auto list = [&](const std::vector<Pass>& all) {
            for (const auto& pass : all) {
                std::printf("%zu %s %u %ux%u wave %u in", slot, stages.at(static_cast<size_t>(pass.stage)),
                    pass.shader, pass.groupsX, pass.groupsY, pass.wave);
                printRefs(pass.inputs);
                std::printf(" out");
                printRefs(pass.outputs);
                std::printf("\n");
            }
        };
        list(passes.analysis);
        list(passes.generate);
    }
}

void check(uint32_t width, uint32_t height, float scale, bool wideColor) {
    const std::string name = std::to_string(width) + "x" + std::to_string(height) + " at "
        + std::to_string(scale) + ": ";
    const Graph graph = buildGraph(width, height, scale, wideColor);
    require(graph.levels >= 3 && graph.levels <= 10, name + "level count");
    for (const auto& image : graph.images)
        require(image.width > 0 && image.height > 0, name + "empty image");

    // A context has one descriptor pool of 4096 per type (core/descriptorpool.cpp) for both slots.
    size_t inputs = 0;
    size_t outputs = 0;
    std::set<uint32_t> used;
    std::set<ImageRef> writtenAnywhere;
    for (size_t slot = 0; slot < 2; ++slot) {
        const auto& passes = graph.slots[slot];
        std::set<ImageRef> written;
        std::map<ImageRef, Stage> writtenBy;
        std::set<ImageRef> waveReads;
        std::set<ImageRef> waveWrites;
        uint32_t wave = 0;
        for (const auto* list : { &passes.analysis, &passes.generate }) {
            for (const auto& pass : *list) {
                const auto where = name + "shader " + std::to_string(pass.shader) + ": ";
                const auto& layout = shaderLayout(pass.shader);
                used.insert(pass.shader);
                inputs += pass.inputs.size();
                outputs += pass.outputs.size();
                require(pass.inputs.size() == layout.inputs && pass.outputs.size() == layout.outputs,
                    where + "slot count");
                require(pass.groupsX > 0 && pass.groupsY > 0, where + "empty dispatch");
                require((pass.stage == Stage::Generate) == (list == &passes.generate), where + "stage");
                require(pass.wave >= wave, where + "not in the order of the waves");
                if (pass.wave != wave) {
                    wave = pass.wave;
                    waveReads.clear();
                    waveWrites.clear();
                }
                // Passes of one wave run side by side.
                for (const ImageRef ref : pass.inputs)
                    require(ref < 0 || !waveWrites.contains(ref), where + "reads what its wave writes");
                for (const ImageRef ref : pass.outputs)
                    require(ref < 0 || (!waveWrites.contains(ref) && !waveReads.contains(ref)),
                        where + "writes what its wave uses");
                waveReads.insert(pass.inputs.begin(), pass.inputs.end());
                waveWrites.insert(pass.outputs.begin(), pass.outputs.end());
                // The later stages can be left out.
                for (const ImageRef ref : pass.inputs)
                    require(!writtenBy.contains(ref) || writtenBy.at(ref) <= pass.stage,
                        where + "needs a later stage");
                for (const ImageRef ref : pass.outputs)
                    if (ref >= 0) writtenBy[ref] = pass.stage;
                for (const ImageRef ref : pass.inputs) {
                    if (ref == kNone) continue;
                    if (ref == kFrame) {
                        require(pass.stage == Stage::Frame, where + "real frame read after its own passes");
                        continue;
                    }
                    require(ref >= 0 && static_cast<size_t>(ref) < graph.images.size(), where + "input");
                    // Anything else would read what an earlier pair of frames left in a working image.
                    require(written.contains(ref) || graph.images[static_cast<size_t>(ref)].history,
                        where + "reads an image nothing wrote for this frame");
                }
                for (const ImageRef ref : pass.outputs) {
                    if (ref == kNone) continue;
                    if (ref == kOutput) {
                        require(list == &passes.generate, where + "output written too early");
                        continue;
                    }
                    require(ref >= 0 && static_cast<size_t>(ref) < graph.images.size(), where + "output");
                    // Only the overlay history may be read and written by one step of the graph, and
                    // never by the same pass.
                    for (const ImageRef in : pass.inputs)
                        require(in != ref, where + "reads and writes one image");
                    written.insert(ref);
                }
            }
        }
        // The longest chain: pyramid, features, then two chains of seven or six passes per level.
        require(wave <= 12 + 13 * graph.levels, name + "waits more often than the passes need");
        require(passes.generate.size() == 1, name + "one pass per generated frame");
        const auto& generate = passes.generate.front();
        // The current colour copy is this slot's, the previous one is the other slot's.
        const auto& other = graph.slots[1 - slot].generate.front();
        require(generate.inputs[0] == other.inputs[1] && generate.inputs[1] == other.inputs[0]
                && generate.inputs[0] != generate.inputs[1],
            name + "the slots do not alternate");
        writtenAnywhere.insert(written.begin(), written.end());
    }
    // The generation has six variants (one to three frames), the first frame one extra pass.
    require(inputs + 2 * 5 * 13 + 1 <= 4096 && outputs + 2 * 5 + 8 <= 4096, name + "descriptor pool");
    // 402 only exists for tall pyramids.
    require(used.size() == (graph.levels > 7 ? kShaderCount : kShaderCount - 1), name + "unused shader");
    // Every image has a writer; a few working images of the smallest sizes are never needed.
    for (size_t i = 0; i < graph.images.size(); ++i)
        if (graph.images[i].history)
            require(writtenAnywhere.contains(static_cast<ImageRef>(i)), name + "history without a writer");
    require(graph.images[0].format == (wideColor ? ImageFormat::Rgba16f : ImageFormat::Rgba8), name + "colour format");
}

// A SPIR-V header, a workgroup size and further instructions.
std::vector<uint8_t> module(uint32_t width, uint32_t height, const std::vector<uint32_t>& more) {
    std::vector<uint32_t> words{ 0x07230203, 0x00010300, 0, 10, 0, (6U << 16U) | 16U, 1, 17, width, height, 1 };
    words.insert(words.end(), more.begin(), more.end());
    std::vector<uint8_t> bytes(words.size() * sizeof(uint32_t));
    std::memcpy(bytes.data(), words.data(), bytes.size());
    return bytes;
}

void checkWorkgroups() {
    const std::vector<uint32_t> position{ (4U << 16U) | 71U, 2, 11, 28 };
    auto shader = module(8, 4, position);
    widenWorkgroup(shader);
    require(shader == module(8, 8, position), "workgroup not widened, or something else changed");

    const auto refused = [](std::vector<uint8_t> bytes, const std::string& what) {
        const auto before = bytes;
        try {
            widenWorkgroup(bytes);
        } catch (const std::invalid_argument&) {
            require(bytes == before, "changed a refused shader: " + what);
            return;
        }
        throw std::runtime_error("widened " + what);
    };
    refused(module(8, 8, position), "another size");
    refused(module(8, 4, { (4U << 16U) | 71U, 2, 11, 27 }), "a shader that knows its place in the group");
    refused(module(8, 4, { (4U << 16U) | 59U, 2, 3, 4 }), "a shader with group memory");
    refused(module(8, 4, { (4U << 16U) | 224U, 2, 2, 3 }), "a shader with a barrier");
    refused(module(8, 4, { 0 }), "a broken shader");
    refused({ 1, 2, 3 }, "no shader");
}

void requireThrows(uint32_t width, uint32_t height, float scale) {
    try {
        (void)buildGraph(width, height, scale, false);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("accepted " + std::to_string(width) + "x" + std::to_string(height));
}

}

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::strcmp(argv[1], "--dump") == 0) {
            dump(buildGraph(static_cast<uint32_t>(std::atoi(argv[2])), static_cast<uint32_t>(std::atoi(argv[3])),
                static_cast<float>(std::atof(argv[4])), std::atoi(argv[5]) != 0));
            return 0;
        }
        for (const auto& [width, height] : { std::pair{1920U, 1080U}, {1080U, 1920U}, {2400U, 1080U},
                {1280U, 720U}, {960U, 544U}, {853U, 481U}, {3840U, 2160U}, {7680U, 4320U}, {320U, 180U} })
            for (const float scale : { 0.25F, 0.3F, 0.5F, 0.7F, 1.0F })
                for (const bool wideColor : { false, true })
                    check(width, height, scale, wideColor);
        checkWorkgroups();
        // Known level counts: the shorter side is halved until the next level would be one texel.
        require(buildGraph(1920, 1080, 1.0F, false).levels == 9, "1080p levels");
        require(buildGraph(1280, 720, 0.25F, false).levels == 6, "720p at a quarter levels");
        require(buildGraph(7680, 4320, 1.0F, false).levels == 10, "level limit");
        requireThrows(16, 16, 0.25F);
        requireThrows(0, 1080, 1.0F);
        requireThrows(1920, 1080, 0.0F);
        requireThrows(1920, 1080, 1.5F);
        std::cout << "PASS: LSFG 4.0 pass graph\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
