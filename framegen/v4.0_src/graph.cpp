#include "v4_0/graph.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>

using namespace LSFG_4_0;

namespace {

    constexpr uint32_t kMaxLevels = 10;
    // The second motion estimate only refines the finest levels.
    constexpr uint32_t kRefinedLevels = 3;
    // Shader 401 writes this many pyramid levels, 402 the rest.
    constexpr uint32_t kFirstPyramidOutputs = 7;
    constexpr uint32_t kSecondPyramidOutputs = 3;

    constexpr ShaderLayout edge(uint8_t in, uint8_t out) {
        return { .edgeSampler = true, .inputs = in, .outputs = out };
    }
    constexpr ShaderLayout border(uint8_t in, uint8_t out) {
        return { .borderSampler = true, .inputs = in, .outputs = out };
    }
    constexpr ShaderLayout both(uint8_t in, uint8_t out) {
        return { .borderSampler = true, .edgeSampler = true, .inputs = in, .outputs = out };
    }
    constexpr ShaderLayout withConstants(ShaderLayout layout) {
        layout.constants = true;
        return layout;
    }

    constexpr std::array<ShaderLayout, kShaderCount> kLayouts{{
        withConstants(edge(1, 8)),  // 401 colour copy and pyramid
        edge(1, 3),                 // 402 rest of the pyramid
        both(4, 2),                 // 403 motion summary for the generation
        withConstants(both(13, 1)), // 404 generation
        both(9, 3),                 // 405 motion, matching
        border(3, 4),               // 406
        border(4, 4),               // 407
        border(4, 4),               // 408
        border(4, 4),               // 409
        both(5, 1),                 // 410 motion, result
        both(9, 4),                 // 411 refined motion, matching
        border(4, 4),               // 412
        border(4, 4),               // 413
        border(4, 4),               // 414
        both(5, 1),                 // 415 refined motion, result
        border(1, 2),               // 416 features
        border(2, 2),               // 417
        border(4, 2),               // 418
        border(2, 4),               // 419
        border(6, 4),               // 420
        border(4, 4),               // 421
        both(10, 2),                // 422 confidence, matching
        border(2, 2),               // 423
        border(2, 2),               // 424
        border(2, 2),               // 425
        both(4, 2),                 // 426 confidence, result
        border(4, 2),               // 427 overlay mask
        border(3, 2),               // 428
        border(2, 2),               // 429
        border(2, 2),               // 430
        border(2, 2),               // 431
        edge(4, 4),                 // 432 upsampling by two
    }};

    struct Size {
        uint32_t width;
        uint32_t height;
    };

    constexpr uint32_t ceilShift(uint32_t value, uint32_t shift) {
        return (value + (1U << shift) - 1U) >> shift;
    }

    constexpr uint32_t groups(uint32_t size, uint32_t groupSize) {
        return (size + groupSize - 1U) / groupSize;
    }

    using Refs = std::vector<ImageRef>;

    Refs concat(std::initializer_list<Refs> parts) {
        Refs all;
        for (const auto& part : parts)
            all.insert(all.end(), part.begin(), part.end());
        return all;
    }

    Refs range(const Refs& refs, size_t first, size_t count) {
        const auto begin = refs.begin() + static_cast<std::ptrdiff_t>(first);
        return { begin, begin + static_cast<std::ptrdiff_t>(count) };
    }

    class Builder {
    public:
        Builder(uint32_t width, uint32_t height, float flowScale, bool wideColor)
                : frame{width, height},
                  search{static_cast<uint32_t>(static_cast<float>(width) * flowScale),
                         static_cast<uint32_t>(static_cast<float>(height) * flowScale)} {
            // Halve until the shorter side of the next level would be a single texel.
            const uint32_t shorter = std::min(search.width, search.height);
            while (levels < kMaxLevels && ceilShift(shorter, levels + 2) >= 2)
                ++levels;
            if (levels < kRefinedLevels)
                throw std::invalid_argument("LSFG 4.0: the frames are too small for a motion search ("
                    + std::to_string(width) + "x" + std::to_string(height) + ")");
            createImages(wideColor);
        }

        Graph build() {
            graph.levels = levels;
            for (uint32_t slot = 0; slot < 2; ++slot) {
                current = slot;
                previous = 1 - slot;
                auto& passes = graph.slots.at(slot);
                target = &passes.frame;
                addPyramid();
                for (uint32_t i = levels; i-- > 0;)
                    addFeatures(i);
                target = &passes.overlay;
                addOverlay();
                target = &passes.flow;
                for (uint32_t i = levels; i-- > 0;)
                    addMotion(i);
                add(403, { refined.at(0)[0], refined.at(0)[1], confidence.at(0)[0][1], confidence.at(0)[1][1] },
                    summary, frame, 64, 64);
                target = &passes.generate;
                addGenerate();
            }
            return std::move(graph);
        }

    private:
        [[nodiscard]] Size level(uint32_t shift) const {
            return { ceilShift(search.width, shift), ceilShift(search.height, shift) };
        }

        ImageRef image(Size size, ImageFormat format, bool history = false) {
            graph.images.push_back({ size.width, size.height, format, history });
            return static_cast<ImageRef>(graph.images.size() - 1);
        }

        Refs images(size_t count, Size size, ImageFormat format, bool history = false) {
            Refs refs(count);
            for (auto& ref : refs)
                ref = image(size, format, history);
            return refs;
        }

        void createImages(bool wideColor) {
            colour = images(2, frame, wideColor ? ImageFormat::Rgba16f : ImageFormat::Rgba8, true);
            for (uint32_t i = 0; i < levels; ++i)
                pyramid.push_back(image(level(i), ImageFormat::Rgba8));
            for (auto& slot : detail)
                slot = images(2, level(1), ImageFormat::Rgba8, true);
            overlay = image(level(1), ImageFormat::R8);
            overlayHistory = image(level(1), ImageFormat::R16f, true);
            summary = images(2, level(2), ImageFormat::R16f);
            // Working images, one set per size, reused by every step that needs that size.
            for (uint32_t j = 0; j < levels + 2; ++j)
                work.push_back(images(j == 0 ? 6 : 8, level(j + 1), ImageFormat::Rgba8));
            for (uint32_t i = 0; i < levels; ++i) {
                const Size size = level(i + 2);
                features.push_back({ images(4, size, ImageFormat::Rgba8, true),
                                     images(4, size, ImageFormat::Rgba8, true) });
                motion.push_back({ image(size, ImageFormat::Rg16f), image(size, ImageFormat::Rg16f) });
                if (i < kRefinedLevels)
                    refined.push_back({ image(size, ImageFormat::Rg16f), image(size, ImageFormat::Rg16f) });
                confidence.push_back({ images(2, size, ImageFormat::R16f), images(2, size, ImageFormat::R16f) });
            }
        }

        // Adds a pass that covers `size` with groups of the given size. Fewer images than the shader
        // has slots leave the last ones empty.
        void add(uint32_t shader, Refs in, Refs out, Size size, uint32_t groupWidth, uint32_t groupHeight) {
            const auto& layout = shaderLayout(shader);
            if (in.size() > layout.inputs || out.size() > layout.outputs)
                throw std::logic_error("LSFG 4.0: too many images for shader " + std::to_string(shader));
            in.resize(layout.inputs, kNone);
            out.resize(layout.outputs, kNone);
            target->push_back({ shader, std::move(in), std::move(out),
                groups(size.width, groupWidth), groups(size.height, groupHeight) });
        }

        void addPyramid() {
            const uint32_t first = std::min(levels, kFirstPyramidOutputs);
            add(401, { kFrame }, concat({ { colour.at(current) }, range(pyramid, 0, first) }), frame, 64, 64);
            if (levels > kFirstPyramidOutputs) {
                static_assert(kFirstPyramidOutputs + kSecondPyramidOutputs == kMaxLevels);
                add(402, { pyramid.at(kFirstPyramidOutputs - 1) },
                    range(pyramid, first, levels - first), search, 512, 512);
            }
        }

        void addFeatures(uint32_t i) {
            const Size half = level(i + 1);
            const Size quarter = level(i + 2);
            const auto& wide = work.at(i);
            const auto& narrow = work.at(i + 1);
            // The finest level's features are also what the overlay mask compares, so they are kept.
            const Refs mid = i == 0 ? detail.at(current) : range(wide, 4, 2);

            add(416, { pyramid.at(i) }, range(wide, 0, 2), half, 8, 8);
            add(417, range(wide, 0, 2), range(wide, 2, 2), half, 8, 8);
            add(418, range(wide, 0, 4), mid, half, 8, 8);
            add(419, mid, range(narrow, 0, 4), quarter, 8, 8);
            add(420, concat({ mid, range(narrow, 0, 4) }), range(narrow, 4, 4), quarter, 8, 8);
            add(421, range(narrow, 4, 4), features.at(i).at(current), quarter, 8, 8);
        }

        void addOverlay() {
            const Size half = level(1);
            const Size quarter = level(2);
            const Refs a = range(work.at(1), 0, 2);
            const Refs b = range(work.at(1), 2, 2);
            const Refs start = range(work.at(0), 0, 2);

            add(427, concat({ detail.at(previous), detail.at(current) }), start, half, 8, 8);
            add(428, concat({ start, { overlayHistory } }), b, quarter, 8, 8);
            add(429, b, a, quarter, 8, 8);
            add(430, a, b, quarter, 8, 8);
            add(431, b, { overlay, overlayHistory }, half, 8, 8);
        }

        // One level of the motion search, coarse to fine. Direction 0 looks from the previous frame to
        // the current one, direction 1 the other way round.
        void addMotion(uint32_t i) {
            const Size size = level(i + 2);
            const Size half = level(i + 3);
            const auto& near = work.at(i + 1);
            const auto& far = work.at(i + 2);
            const Refs farA = range(far, 0, 4);
            const Refs farB = range(far, 4, 4);
            const Refs near4 = range(near, 0, 4);

            const auto& pair = features.at(i);
            const std::array<Refs, 2> matched{
                concat({ pair.at(previous), pair.at(current) }),
                concat({ pair.at(current), pair.at(previous) }),
            };
            const bool coarsest = i + 1 == levels;

            for (size_t dir = 0; dir < 2; ++dir) {
                const ImageRef coarser = coarsest ? kNone : motion.at(i + 1).at(dir);
                addFlow(405, concat({ matched.at(dir), { coarser } }), range(near, 0, 3), size);
                addFlow(406, range(near, 0, 3), farA, half);
                addFlow(407, farA, farB, half);
                addFlow(408, farB, farA, half);
                addFlow(409, farA, farB, half);
                addFlow(432, farB, near4, size);
                addFlow(410, concat({ near4, { coarser } }), { motion.at(i).at(dir) }, size);
            }

            const bool refine = i < kRefinedLevels;
            for (size_t dir = 0; refine && dir < 2; ++dir) {
                const ImageRef coarser = i + 1 == kRefinedLevels ? kNone : refined.at(i + 1).at(dir);
                addFlow(411, concat({ matched.at(dir), { coarser } }), near4, size);
                addFlow(412, near4, farA, half);
                addFlow(413, farA, farB, half);
                addFlow(414, farB, farA, half);
                addFlow(432, farA, near4, size);
                addFlow(415, concat({ near4, { coarser } }), { refined.at(i).at(dir) }, size);
            }

            const Refs near2 = range(near, 0, 2);
            const Refs far01 = range(far, 0, 2);
            const Refs far23 = range(far, 2, 2);
            for (size_t dir = 0; dir < 2; ++dir) {
                addFlow(422, concat({ matched.at(dir),
                    { motion.at(i).at(dir), refine ? refined.at(i).at(dir) : kNone } }), near2, size);
                addFlow(423, near2, far01, half);
                addFlow(424, far01, far23, half);
                addFlow(425, far23, far01, half);
                addFlow(432, far01, near2, size);
                addFlow(426, coarsest ? near2 : concat({ near2, confidence.at(i + 1).at(dir) }),
                    confidence.at(i).at(dir), size);
            }
        }

        void addFlow(uint32_t shader, Refs in, Refs out, Size size) {
            add(shader, std::move(in), std::move(out), size, 8, 4);
        }

        void addGenerate() {
            const auto& conf = confidence.at(0);
            add(404, { colour.at(previous), colour.at(current),
                       motion.at(0)[0], motion.at(0)[1], refined.at(0)[0], refined.at(0)[1],
                       conf[0][0], conf[1][0], conf[0][1], conf[1][1],
                       summary[0], summary[1], overlay },
                { kOutput }, frame, 16, 16);
        }

        Size frame;
        Size search;
        uint32_t levels{0};
        uint32_t current{0};
        uint32_t previous{1};
        Graph graph;
        std::vector<Pass>* target{nullptr};

        Refs colour;                                      // by slot
        Refs pyramid;                                     // by level
        std::array<Refs, 2> detail;                       // by slot
        ImageRef overlay{kNone};
        ImageRef overlayHistory{kNone};
        Refs summary;
        std::vector<Refs> work;                           // by size
        std::vector<std::array<Refs, 2>> features;        // by level, slot
        std::vector<std::array<ImageRef, 2>> motion;      // by level, direction
        std::vector<std::array<ImageRef, 2>> refined;     // by level, direction
        std::vector<std::array<Refs, 2>> confidence;      // by level, direction
    };

}

const ShaderLayout& LSFG_4_0::shaderLayout(uint32_t shader) {
    if (shader < kFirstShader || shader > kLastShader)
        throw std::out_of_range("LSFG 4.0: no shader " + std::to_string(shader));
    return kLayouts.at(shader - kFirstShader);
}

Graph LSFG_4_0::buildGraph(uint32_t width, uint32_t height, float flowScale, bool wideColor) {
    if (!(flowScale > 0.0F && flowScale <= 1.0F))
        throw std::invalid_argument("LSFG 4.0: flow scale outside 0..1");
    return Builder(width, height, flowScale, wideColor).build();
}
