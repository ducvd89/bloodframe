#include "v4_0/graph.hpp"

#include <algorithm>
#include <map>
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
                passes.clear();
                virtuals.clear();
                stage = Stage::Frame;
                addPyramid();
                for (uint32_t i = levels; i-- > 0;)
                    addFeatures(i);
                stage = Stage::Overlay;
                addOverlay();
                stage = Stage::Flow;
                for (uint32_t i = levels; i-- > 0;)
                    addMotion(i);
                summary = transients(2, level(2), ImageFormat::R16f);
                add(403, { refined.at(0)[0], refined.at(0)[1], confidence.at(0)[0][1], confidence.at(0)[1][1] },
                    summary, frame, 64, 64);
                stage = Stage::Generate;
                addGenerate();
                schedule();
                assignImages();
                const auto generate = std::ranges::find(passes, Stage::Generate, &Pass::stage);
                graph.slots.at(slot) = { { passes.begin(), generate }, { generate, passes.end() } };
            }
            return std::move(graph);
        }

    private:
        [[nodiscard]] Size level(uint32_t shift) const {
            return { ceilShift(search.width, shift), ceilShift(search.height, shift) };
        }

        // An image that keeps its contents until a later frame.
        ImageRef history(Size size, ImageFormat format) {
            graph.images.push_back({ size.width, size.height, format, true });
            return static_cast<ImageRef>(graph.images.size() - 1);
        }

        Refs histories(size_t count, Size size, ImageFormat format) {
            Refs refs(count);
            for (auto& ref : refs)
                ref = history(size, format);
            return refs;
        }

        // What one pass hands to others of the same frame. assignImages() finds an image for it.
        Refs transients(size_t count, Size size, ImageFormat format = ImageFormat::Rgba8) {
            Refs refs(count);
            for (auto& ref : refs) {
                virtuals.push_back({ { size.width, size.height, format, false } });
                ref = kFirstVirtual + static_cast<ImageRef>(virtuals.size() - 1);
            }
            return refs;
        }

        void createImages(bool wideColor) {
            colour = histories(2, frame, wideColor ? ImageFormat::Rgba16f : ImageFormat::Rgba8);
            for (auto& slot : detail)
                slot = histories(2, level(1), ImageFormat::Rgba8);
            overlayHistory = history(level(1), ImageFormat::R16f);
            for (uint32_t i = 0; i < levels; ++i)
                features.push_back({ histories(4, level(i + 2), ImageFormat::Rgba8),
                                     histories(4, level(i + 2), ImageFormat::Rgba8) });
            motion.resize(levels);
            refined.resize(kRefinedLevels);
            confidence.resize(levels);
        }

        // Puts every pass into the first wave after everything it needs, and sorts by wave.
        void schedule() {
            std::map<ImageRef, uint32_t> written;
            std::map<ImageRef, uint32_t> used;
            uint32_t last = 0;
            for (auto& pass : passes) {
                if (pass.stage == Stage::Generate) {
                    pass.wave = last + 1;
                    continue;
                }
                uint32_t after = 0;
                for (const ImageRef ref : pass.inputs)
                    if (ref >= 0 && written.contains(ref)) after = std::max(after, written.at(ref));
                for (const ImageRef ref : pass.outputs)
                    if (ref >= 0 && used.contains(ref)) after = std::max(after, used.at(ref));
                pass.wave = after + 1;
                last = std::max(last, pass.wave);
                for (const ImageRef ref : pass.inputs)
                    if (ref >= 0) used[ref] = std::max(used[ref], pass.wave);
                for (const ImageRef ref : pass.outputs)
                    if (ref >= 0) used[ref] = written[ref] = pass.wave;
            }
            std::ranges::stable_sort(passes, {}, &Pass::wave);
        }

        // Gives the transients images, reusing one once the waves that need it are over. Both slots get
        // the same images: only one of them runs at a time.
        void assignImages() {
            for (const auto& pass : passes)
                for (const auto* refs : { &pass.inputs, &pass.outputs })
                    for (const ImageRef ref : *refs)
                        if (ref >= kFirstVirtual) virtualImage(ref).lastWave = pass.wave;

            // By image: the last wave that needs what is in it now.
            std::vector<uint32_t> busyUntil(graph.images.size(), 0);
            for (auto& pass : passes) {
                for (ImageRef& ref : pass.outputs) {
                    if (ref < kFirstVirtual) continue;
                    auto& wanted = virtualImage(ref);
                    size_t i = 0;
                    while (i < graph.images.size() && (graph.images.at(i) != wanted.desc || busyUntil.at(i) >= pass.wave))
                        ++i;
                    if (i == graph.images.size()) {
                        graph.images.push_back(wanted.desc);
                        busyUntil.push_back(0);
                    }
                    // Also what nothing reads must not share the image with its own wave.
                    busyUntil.at(i) = std::max(wanted.lastWave, pass.wave);
                    wanted.image = static_cast<ImageRef>(i);
                }
            }
            for (auto& pass : passes)
                for (auto* refs : { &pass.inputs, &pass.outputs })
                    for (ImageRef& ref : *refs)
                        if (ref >= kFirstVirtual) ref = virtualImage(ref).image;
        }

        // Adds a pass that covers `size` with groups of the given size. Fewer images than the shader
        // has slots leave the last ones empty.
        void add(uint32_t shader, Refs in, Refs out, Size size, uint32_t groupWidth, uint32_t groupHeight) {
            const auto& layout = shaderLayout(shader);
            if (in.size() > layout.inputs || out.size() > layout.outputs)
                throw std::logic_error("LSFG 4.0: too many images for shader " + std::to_string(shader));
            in.resize(layout.inputs, kNone);
            out.resize(layout.outputs, kNone);
            passes.push_back({ shader, stage, 0, std::move(in), std::move(out),
                groups(size.width, groupWidth), groups(size.height, groupHeight) });
        }

        void addPyramid() {
            pyramid.clear();
            for (uint32_t i = 0; i < levels; ++i)
                pyramid.push_back(transients(1, level(i)).front());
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
            const Refs a = transients(2, half);
            const Refs b = transients(2, half);
            // The finest level's features are also what the overlay mask compares, so they are kept.
            const Refs mid = i == 0 ? detail.at(current) : transients(2, half);
            const Refs c = transients(4, quarter);
            const Refs d = transients(4, quarter);

            add(416, { pyramid.at(i) }, a, half, 8, 8);
            add(417, a, b, half, 8, 8);
            add(418, concat({ a, b }), mid, half, 8, 8);
            add(419, mid, c, quarter, 8, 8);
            add(420, concat({ mid, c }), d, quarter, 8, 8);
            add(421, d, features.at(i).at(current), quarter, 8, 8);
        }

        void addOverlay() {
            const Size half = level(1);
            const Size quarter = level(2);
            const Refs start = transients(2, half);
            const Refs a = transients(2, quarter);
            const Refs b = transients(2, quarter);
            const Refs c = transients(2, quarter);
            overlay = transients(1, half, ImageFormat::R8).front();

            add(427, concat({ detail.at(previous), detail.at(current) }), start, half, 8, 8);
            add(428, concat({ start, { overlayHistory } }), a, quarter, 8, 8);
            add(429, a, b, quarter, 8, 8);
            add(430, b, c, quarter, 8, 8);
            add(431, c, { overlay, overlayHistory }, half, 8, 8);
        }

        // One level of the motion search, coarse to fine. Direction 0 looks from the previous frame to
        // the current one, direction 1 the other way round. The directions do not need each other, nor do
        // the two motion estimates; the confidence needs both estimates of its direction.
        void addMotion(uint32_t i) {
            const Size size = level(i + 2);
            const auto& pair = features.at(i);
            const std::array<Refs, 2> matched{
                concat({ pair.at(previous), pair.at(current) }),
                concat({ pair.at(current), pair.at(previous) }),
            };
            const bool coarsest = i + 1 == levels;

            for (size_t dir = 0; dir < 2; ++dir) {
                const ImageRef coarser = coarsest ? kNone : motion.at(i + 1).at(dir);
                const Refs start = transients(3, size);
                addFlow(405, concat({ matched.at(dir), { coarser } }), start, size);
                const Refs end = addHalfSizeChain({ 406, 407, 408, 409 }, start, 4, i);
                motion.at(i).at(dir) = transients(1, size, ImageFormat::Rg16f).front();
                addFlow(410, concat({ end, { coarser } }), { motion.at(i).at(dir) }, size);
            }

            const bool refine = i < kRefinedLevels;
            for (size_t dir = 0; refine && dir < 2; ++dir) {
                const ImageRef coarser = i + 1 == kRefinedLevels ? kNone : refined.at(i + 1).at(dir);
                const Refs start = transients(4, size);
                addFlow(411, concat({ matched.at(dir), { coarser } }), start, size);
                const Refs end = addHalfSizeChain({ 412, 413, 414 }, start, 4, i);
                refined.at(i).at(dir) = transients(1, size, ImageFormat::Rg16f).front();
                addFlow(415, concat({ end, { coarser } }), { refined.at(i).at(dir) }, size);
            }

            for (size_t dir = 0; dir < 2; ++dir) {
                const Refs start = transients(2, size);
                addFlow(422, concat({ matched.at(dir),
                    { motion.at(i).at(dir), refine ? refined.at(i).at(dir) : kNone } }), start, size);
                const Refs end = addHalfSizeChain({ 423, 424, 425 }, start, 2, i);
                confidence.at(i).at(dir) = transients(2, size, ImageFormat::R16f);
                addFlow(426, coarsest ? end : concat({ end, confidence.at(i + 1).at(dir) }),
                    confidence.at(i).at(dir), size);
            }
        }

        // Shaders that each read what the one before wrote, at half the size of level `i`'s motion, then
        // the upsampling back to it.
        Refs addHalfSizeChain(std::initializer_list<uint32_t> shaders, Refs refs, size_t count, uint32_t i) {
            for (const uint32_t shader : shaders) {
                const Refs out = transients(count, level(i + 3));
                addFlow(shader, std::move(refs), out, level(i + 3));
                refs = out;
            }
            const Refs out = transients(count, level(i + 2));
            addFlow(432, std::move(refs), out, level(i + 2));
            return out;
        }

        void addFlow(uint32_t shader, Refs in, Refs out, Size size) {
            // The dll's are 8x4: see widensWorkgroup().
            add(shader, std::move(in), std::move(out), size, 8, 8);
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

        // Until assignImages(), refs from here on are indices into `virtuals`.
        static constexpr ImageRef kFirstVirtual = 1 << 20;
        struct Virtual {
            ImageDesc desc;
            uint32_t lastWave{0};
            ImageRef image{kNone};
        };
        Virtual& virtualImage(ImageRef ref) { return virtuals.at(static_cast<size_t>(ref - kFirstVirtual)); }
        std::vector<Virtual> virtuals; ///< of the slot being built
        std::vector<Pass> passes;      ///< of the slot being built
        Stage stage{};

        Refs colour;                                      // by slot
        Refs pyramid;                                     // by level
        std::array<Refs, 2> detail;                       // by slot
        ImageRef overlay{kNone};
        ImageRef overlayHistory{kNone};
        Refs summary;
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
