// On-device smoke test of the LSFG 4.0 backend: a panning picture through real AHardwareBuffers.
// Run on Android: LD_LIBRARY_PATH=. ./bloodframe-lsfg4-smoke ./Lossless.dll
#include "bb_lsfg.h"

#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include <unistd.h>

namespace {

constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;
constexpr float kPan = 12.0F; // pixels per real frame

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

// A smooth picture that is different everywhere, `shift` pixels to the left.
std::array<uint8_t, 3> scene(uint32_t x, uint32_t y, float shift) {
    const float u = static_cast<float>(x) + shift;
    const auto v = static_cast<float>(y);
    const auto wave = [](float value) { return static_cast<uint8_t>(std::lround(127.5F + 100.0F * std::sin(value))); };
    return { wave(u * 0.071F + std::sin(v * 0.043F) * 2.0F), wave(u * 0.037F + v * 0.059F),
             wave(v * 0.083F + std::sin(u * 0.029F) * 3.0F) };
}

class Buffer {
public:
    explicit Buffer(uint64_t usage) {
        AHardwareBuffer_Desc desc{};
        desc.width = kWidth;
        desc.height = kHeight;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage = usage | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
        require(AHardwareBuffer_allocate(&desc, &buffer) == 0, "AHardwareBuffer allocation failed");
        AHardwareBuffer_describe(buffer, &desc);
        stride = desc.stride;
    }
    ~Buffer() { AHardwareBuffer_release(buffer); }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    [[nodiscard]] AHardwareBuffer* handle() const { return buffer; }

    void draw(float shift) {
        access(AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, [&](uint8_t* pixel, uint32_t x, uint32_t y) {
            const auto color = scene(x, y, shift);
            std::copy(color.begin(), color.end(), pixel);
            pixel[3] = 255;
        });
    }

    // The mean difference to the picture at `shift`, away from the edges new content comes in at.
    double error(float shift) {
        double sum = 0.0;
        size_t count = 0;
        access(AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, [&](const uint8_t* pixel, uint32_t x, uint32_t y) {
            if (x < 32 || y < 32 || x >= kWidth - 32 || y >= kHeight - 32) return;
            const auto color = scene(x, y, shift);
            for (size_t c = 0; c < 3; ++c, ++count)
                sum += std::abs(static_cast<int>(pixel[c]) - static_cast<int>(color[c]));
        });
        return sum / static_cast<double>(count);
    }
private:
    template<typename Function>
    void access(uint64_t usage, Function function) {
        void* data = nullptr;
        require(AHardwareBuffer_lock(buffer, usage, -1, nullptr, &data) == 0, "AHardwareBuffer lock failed");
        for (uint32_t y = 0; y < kHeight; ++y)
            for (uint32_t x = 0; x < kWidth; ++x)
                function(static_cast<uint8_t*>(data) + (static_cast<size_t>(y) * stride + x) * 4, x, y);
        require(AHardwareBuffer_unlock(buffer, nullptr) == 0, "AHardwareBuffer unlock failed");
    }

    AHardwareBuffer* buffer{};
    uint32_t stride{};
};

void run(const char* dll, VkInstance instance, bool fp16) {
    char err[1024]{};
    BbLsfgConfigV2 config{};
    config.struct_size = sizeof(config);
    config.version = BB_LSFG_CONFIG_VERSION;
    config.backend = BB_LSFG_BACKEND_LSFG4;
    config.config.vk_get_instance_proc_addr = reinterpret_cast<void*>(vkGetInstanceProcAddr);
    config.config.dll_path = dll;
    config.config.flow_scale = 0.5F;
    config.config.generation_count = 3;
    config.config.shared_format = VK_FORMAT_R8G8B8A8_UNORM;
    config.config.fp16 = fp16 ? 1 : 0;

    uint32_t count = 1;
    VkPhysicalDevice physical{};
    const auto result = vkEnumeratePhysicalDevices(instance, &count, &physical);
    require((result == VK_SUCCESS || result == VK_INCOMPLETE) && count > 0, "no physical device");
    VkPhysicalDeviceIDProperties ids{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
    VkPhysicalDeviceProperties2 properties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
    properties.pNext = &ids;
    vkGetPhysicalDeviceProperties2(physical, &properties);
    std::memcpy(config.config.device_uuid, ids.deviceUUID, VK_UUID_SIZE);
    std::memcpy(config.config.driver_uuid, ids.driverUUID, VK_UUID_SIZE);

    BbLsfgInfo info{};
    require(bb_lsfg_init_v2(&config, &info, err, sizeof(err)) == 0, err);
    require(bb_lsfg_backend() == BB_LSFG_BACKEND_LSFG4, "wrong backend");
    char line[1024]{};
    // A GPU without shaderFloat16 runs in full precision and says so.
    const bool half = bb_lsfg_precision(line, sizeof(line)) == 1;
    std::printf("--- asked for %s, runs %s (%s)\n", fp16 ? "FP16" : "FP32", half ? "FP16" : "FP32", line);
    require(fp16 || !half, "half precision although turned off");
    require(bb_lsfg_shader_set(nullptr, 0) == (half ? BB_LSFG_SET_FP16_DXBC : BB_LSFG_SET_FP32_DXBC),
            "wrong shader set");
    bb_lsfg_diagnostics(line, sizeof(line));
    std::printf("%s\n", line);

    {
        std::array<Buffer, 2> in{ Buffer(info.input_ahb_usage), Buffer(info.input_ahb_usage) };
        std::array<Buffer, 3> out{ Buffer(info.output_ahb_usage), Buffer(info.output_ahb_usage),
                                   Buffer(info.output_ahb_usage) };
        const std::array<AHardwareBuffer*, 3> outs{ out[0].handle(), out[1].handle(), out[2].handle() };
        // The second context finds the runtime gone with the first one and starts it again.
        for (int round = 0; round < 2; ++round) {
            const int ctx = bb_lsfg_create_context(in[0].handle(), in[1].handle(), outs.data(), 3,
                kWidth, kHeight, VK_FORMAT_R8G8B8A8_UNORM, err, sizeof(err));
            require(ctx >= 0, err);
            // The shaders were compiled with the context: a driver may have refused them just now.
            require((bb_lsfg_precision(line, sizeof(line)) == 1) == half, line);
            int frame = 0;
            for (const uint32_t generated : { 1U, 1U, 3U, 0U, 2U, 3U, 1U }) {
                const float shift = kPan * static_cast<float>(frame);
                in.at(static_cast<size_t>(frame % 2)).draw(shift);
                const auto start = std::chrono::steady_clock::now();
                BbLsfgPresent present{};
                require(bb_lsfg_present(ctx, -1, generated, &present, err, sizeof(err)) == 0, err);
                require(bb_lsfg_wait(ctx, 5'000'000'000ULL) == 0, "the present did not complete");
                const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count();
                for (const int fd : present.out_ready_fd)
                    if (fd >= 0) close(fd);
                if (present.batch_complete_fd >= 0) close(present.batch_complete_fd);

                std::printf("frame %d: %u generated, %.1f ms, sync files %d", frame, generated, ms, present.gpu_synced);
                bool good = true;
                for (uint32_t i = 0; i < generated; ++i) {
                    // The first frame has none before it: what is generated is that frame.
                    const float back = frame == 0 ? 0.0F
                        : kPan * (1.0F - static_cast<float>(i + 1) / static_cast<float>(generated + 1));
                    const double error = out.at(i).error(shift - back);
                    std::printf(", error %.2f", error);
                    good = good && error < 4.0;
                }
                std::printf("\n");
                require(good, "a generated frame is not the picture in between");
                ++frame;
            }
            bb_lsfg_destroy_context(ctx);
        }
    }
    bb_lsfg_shutdown();
    require(bb_lsfg_backend() == -1, "backend remained active after shutdown");
}

}

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s Lossless.dll\n", argv[0]);
        return 2;
    }
    VkInstance instance{};
    try {
        VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo create{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        create.pApplicationInfo = &app;
        require(vkCreateInstance(&create, nullptr, &instance) == VK_SUCCESS, "host Vulkan instance failed");
        run(argv[1], instance, false);
        run(argv[1], instance, true);
        vkDestroyInstance(instance, nullptr);
        std::printf("PASS: LSFG 4.0 FP32 and FP16 (see above for what ran), history, context recreation, shutdown\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        bb_lsfg_shutdown();
        if (instance != VK_NULL_HANDLE) vkDestroyInstance(instance, nullptr);
        return 1;
    }
}
