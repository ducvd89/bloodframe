// Bloodframe: C API over the framegen backend of GameNative's lsfg-vk fork (bb_lsfg.h).
// Bloodframe is based on lsfg-vk 1.0 by PancakeTAS (MIT) via GameNative's Android fork of it.
//
// This is the part of the fork's Vulkan layer (src/context.cpp) that does not need to be a layer: it
// starts the framegen runtime (its own VkInstance/VkDevice, made through the host's vkGetInstanceProcAddr),
// reads the shaders from the player's Lossless.dll (src/extract), creates a context over
// AHardwareBuffers and runs one present per real frame. What the host does around it (copy the frame
// into the input buffer, ownership transfers, showing the outputs) is the host's
// job; the layer's adaptive scheduler, Adreno workarounds and config file are not needed.
#include "bb_lsfg.h"
#include "bb_mako.hpp"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>

#include "bb_spirv.hpp"
#include "extract/extract.hpp"
#include "extract/trans.hpp"
#include "lsfg_3_1.hpp"
#include "lsfg_3_1p.hpp"
#include "lsfg_4_0.hpp"
#include "lsfg_backend.hpp"

namespace {

std::mutex g_mutex;
bool g_initialized = false;
int g_backend = BB_LSFG_BACKEND_LSFG;
bool g_legacy_entry = false; // started through bb_lsfg_init: the host knows only the first three shader sets
bool g_performance = false;
BbLsfgConfig g_config{};
std::string g_dll_path;
LSFG::BackendDiagnostics g_diag{};
// The shader set the session runs, in the order of preference: the dll's half-precision SPIR-V, its
// full-precision SPIR-V, the DXBC translated by the framegen (the last resort: it is what ghosted on
// Adreno 8xx). g_unavailable[set] says why a set is not used ("" while it can be); the DXBC translation
// has no reason, it always works as far as this library can tell.
enum ShaderSet : int { SetFp16Spirv = 0, SetFp32Spirv = 1, SetDxbc = 2 };
bool g_fp16_requested = false;
ShaderSet g_set = SetDxbc;
std::string g_unavailable[3];
// What a driver refused: kept for the rest of the process (a driver that cannot do a set cannot later
// either), also over bb_lsfg_shutdown / bb_lsfg_init.
std::string g_driver_failure[3];
std::string g_reason; // what bb_lsfg_precision reports: why this set runs
const char* const SetNames[3] = {"FP16 SPIR-V", "FP32 SPIR-V", "DXBC (translated)"};
// LSFG 4.0 has the DXBC set only, and that one marks what may run in half precision: whether the
// translation makes use of it, and why it cannot on this driver (kept like g_driver_failure).
bool g_lsfg4_half = false;
std::string g_lsfg4_half_failure;

bool runs_half() {
    return g_backend == BB_LSFG_BACKEND_LSFG4 ? g_lsfg4_half : g_set == SetFp16Spirv;
}

void set_error(char* err, size_t len, const std::string& message) {
    __android_log_print(ANDROID_LOG_WARN, "bb_lsfg", "%s", message.c_str());
    if (err != nullptr && len > 0) {
        std::snprintf(err, len, "%s", message.c_str());
    }
}

LSFG::DeviceIdentity identity_of(const BbLsfgConfig& config) {
    LSFG::DeviceIdentity identity{};
    std::copy_n(config.device_uuid, VK_UUID_SIZE, identity.deviceUUID.begin());
    std::copy_n(config.driver_uuid, VK_UUID_SIZE, identity.driverUUID.begin());
    return identity;
}

// The set to run: the first one in the order of preference that is not marked unavailable.
void pick_set() {
    g_set = SetDxbc;
    for (const ShaderSet set : {SetFp16Spirv, SetFp32Spirv}) {
        if (g_unavailable[set].empty()) {
            g_set = set;
            break;
        }
    }
    switch (g_set) {
    case SetFp16Spirv:
        g_reason = "half-precision shaders of the Lossless.dll";
        break;
    case SetFp32Spirv:
        g_reason = "FP16: " + g_unavailable[SetFp16Spirv];
        break;
    case SetDxbc:
        g_reason = "FP16: " + g_unavailable[SetFp16Spirv] + "; FP32 SPIR-V: " + g_unavailable[SetFp32Spirv];
        break;
    }
    __android_log_print(ANDROID_LOG_INFO, "bb_lsfg", "Bloodframe: shaders %s (%s)", SetNames[g_set],
                        g_reason.c_str());
}

// Which SPIR-V sets of the Lossless.dll can run (the GPU's side, shaderFloat16, is known once the
// device exists: start_runtime()).
void choose_shaders() {
    if (g_backend == BB_LSFG_BACKEND_LSFG4) {
        g_set = SetDxbc;
        const std::string full = g_fp16_requested ? g_lsfg4_half_failure : "turned off in the settings";
        g_lsfg4_half = full.empty();
        g_reason = g_lsfg4_half ? "half precision where the LSFG 4.0 shaders allow it" : "FP16: " + full;
        __android_log_print(ANDROID_LOG_INFO, "bb_lsfg", "Bloodframe: LSFG 4.0 shaders %s (%s)",
                            g_lsfg4_half ? "FP16" : "FP32", g_reason.c_str());
        return;
    }
    g_unavailable[SetFp16Spirv] = g_fp16_requested ? BbSpirv::Prepare(BbSpirv::Set::Half)
                                                   : "turned off in the settings";
    g_unavailable[SetFp32Spirv] = BbSpirv::Prepare(BbSpirv::Set::Full);
    g_unavailable[SetDxbc].clear();
    for (const ShaderSet set : {SetFp16Spirv, SetFp32Spirv}) {
        if (g_unavailable[set].empty() && !g_driver_failure[set].empty()) {
            g_unavailable[set] = g_driver_failure[set];
        }
    }
    pick_set();
}

// The running set did not work on this GPU or driver: the next one in the order from here on, for the
// rest of the process (the host logs the reason it gets from bb_lsfg_precision; this is the library's
// own line).
void demote(const std::string& why) {
    if (g_backend == BB_LSFG_BACKEND_LSFG4) {
        g_lsfg4_half_failure = why;
        choose_shaders();
        return;
    }
    g_unavailable[g_set] = why;
    g_driver_failure[g_set] = why;
    pick_set();
}

void initialize_runtime() {
    // The shaders: SPIR-V as the dll has it (half or full precision), or the DXBC set translated.
    const auto loader = [](const std::string& name) -> std::vector<uint8_t> {
        switch (g_set) {
        case SetFp16Spirv:
            return BbSpirv::Get(BbSpirv::Set::Half, name);
        case SetFp32Spirv:
            return BbSpirv::Get(BbSpirv::Set::Full, name);
        default:
            return Extract::translateShader(Extract::getShader(name));
        }
    };
    const auto identity = identity_of(g_config);
    const auto format = static_cast<VkFormat>(g_config.shared_format);
    const bool hdr = g_config.hdr != 0;
    // The framegen takes the flow scale as the factor the images are divided by.
    const float inverse_scale = 1.0F / g_config.flow_scale;
    const auto count = static_cast<uint64_t>(g_config.generation_count);
    // The device enables shaderFloat16 only when the half-precision shaders are going to use it.
    LSFG::setShaderFloat16Requested(runs_half());
    if (g_backend == BB_LSFG_BACKEND_LSFG4) {
        LSFG_4_0::initialize(identity, format, hdr, g_config.flow_scale, count, [](uint32_t id) {
            return g_lsfg4_half ? Extract::translateShaderMin16(Extract::getResource(id))
                                : Extract::translateShader(Extract::getResource(id));
        });
        g_diag = LSFG_4_0::getBackendDiagnostics();
    } else if (g_performance) {
        LSFG_3_1P::initialize(identity, format, hdr, inverse_scale, count, loader);
        g_diag = LSFG_3_1P::getBackendDiagnostics();
    } else {
        LSFG_3_1::initialize(identity, format, hdr, inverse_scale, count, loader);
        g_diag = LSFG_3_1::getBackendDiagnostics();
    }
}

void finalize_runtime() {
    if (g_backend == BB_LSFG_BACKEND_LSFG4) {
        LSFG_4_0::finalize();
    } else if (g_performance) {
        LSFG_3_1P::finalize();
    } else {
        LSFG_3_1::finalize();
    }
}

// (Re)starts the framegen runtime. A no-op while it runs with the same settings; after the last
// context was deleted the runtime is gone and this builds it again (instance, device, pools).
void start_runtime() {
    initialize_runtime();
    if (runs_half() && !g_diag.supportDecision.fp16) {
        // The shaders are chosen before the device exists: this GPU or driver has no shaderFloat16, so
        // the same runtime again with the next set (the shader pool keeps what it loaded), or for
        // LSFG 4.0 in full precision.
        finalize_runtime();
        demote("the GPU driver does not support shaderFloat16");
        initialize_runtime();
    }
}

uint64_t ahb_usage(bool output) {
    uint64_t usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT;
    // The framegen writes the outputs with a compute shader (storage) in these transport modes.
    if (LSFG::ahbStorageUsageRequired(g_diag.ahbTransportMode,
                                      output ? LSFG::AhbImageRole::Output : LSFG::AhbImageRole::Input)) {
        usage |= AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
    }
    return usage;
}

} // namespace

extern "C" {

static int init_backend(const BbLsfgConfig* config, BbLsfgInfo* info, char* err, size_t err_len,
                        int backend, const char* model_path) {
    std::scoped_lock lock{g_mutex};
    try {
        if (config == nullptr || config->vk_get_instance_proc_addr == nullptr ||
            (backend != BB_LSFG_BACKEND_MAKO_EXPERIMENTAL && config->dll_path == nullptr) || config->generation_count < 1 ||
            config->generation_count > 3 || !(config->flow_scale >= 0.25F && config->flow_scale <= 1.0F)) {
            set_error(err, err_len, "bb_lsfg_init: invalid configuration");
            return -1;
        }
        if (g_initialized) {
            set_error(err, err_len, "bb_lsfg_init: already initialized");
            return -1;
        }
        g_config = *config;
        if (backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL) {
            g_diag = BbMako::initialize(*config, model_path, info);
            g_backend = backend;
            g_reason = BbMako::reason();
            g_initialized = true;
            __android_log_print(ANDROID_LOG_INFO, "bb_lsfg", "Bloodframe 2.1.0: %s", g_reason.c_str());
            return 0;
        }
        g_backend = backend;
        g_dll_path = config->dll_path;
        g_config.dll_path = g_dll_path.c_str();
        // LSFG 4.0 has one model.
        g_performance = backend == BB_LSFG_BACKEND_LSFG && config->performance != 0;
        g_fp16_requested = config->fp16 != 0;
        LSFG::setInstanceProcAddr(reinterpret_cast<PFN_vkGetInstanceProcAddr>(config->vk_get_instance_proc_addr));
        Extract::setDllPath(g_dll_path);
        // The shaders first: a missing or old Lossless.dll is the likeliest failure and costs no GPU
        // work to find out.
        if (backend == BB_LSFG_BACKEND_LSFG4) {
            Extract::extractShaders(LSFG_4_0::firstShader, LSFG_4_0::lastShader,
                                    "LSFG 4.0 needs Lossless Scaling 3.3 or newer");
        } else {
            Extract::extractShaders();
        }
        choose_shaders();
        start_runtime();
        if (g_diag.ahbTransportMode == LSFG::AhbTransportMode::Unsupported) {
            const std::string reason = g_diag.supportDecision.rejectionReason.empty()
                                           ? "the Vulkan driver supports no AHardwareBuffer transport for the frame format"
                                           : g_diag.supportDecision.rejectionReason;
            finalize_runtime();
            set_error(err, err_len, reason);
            return -1;
        }
        if (info != nullptr) {
            *info = {};
            info->input_ahb_usage = ahb_usage(false);
            info->output_ahb_usage = ahb_usage(true);
            info->sync_fd_ok = g_diag.externalSemaphoreSyncFd ? 1 : 0;
            info->input_copy = LSFG::ahbInputCopyRequired(g_diag.ahbTransportMode) ? 1 : 0;
            info->output_copy = LSFG::ahbOutputCopyRequired(g_diag.ahbTransportMode) ? 1 : 0;
        }
        g_initialized = true;
        return 0;
    } catch (const std::exception& e) {
        set_error(err, err_len, e.what());
    } catch (...) {
        set_error(err, err_len, "unknown error");
    }
    return -1;
}

int bb_lsfg_init(const BbLsfgConfig* config, BbLsfgInfo* info, char* err, size_t err_len) {
    return init_backend(config, info, err, err_len, BB_LSFG_BACKEND_LSFG, nullptr);
}

int bb_lsfg_init_v2(const BbLsfgConfigV2* config, BbLsfgInfo* info, char* err, size_t err_len) {
    if (config == nullptr || config->struct_size != sizeof(BbLsfgConfigV2) ||
        config->version != BB_LSFG_CONFIG_VERSION || config->reserved != 0 ||
        (config->backend != BB_LSFG_BACKEND_LSFG && config->backend != BB_LSFG_BACKEND_MAKO_EXPERIMENTAL &&
         config->backend != BB_LSFG_BACKEND_LSFG4)) {
        set_error(err, err_len, "bb_lsfg_init_v2: invalid version, size, or backend");
        return -1;
    }
    return init_backend(&config->config, info, err, err_len, config->backend, config->model_path);
}

int bb_lsfg_backend(void) {
    std::scoped_lock lock{g_mutex};
    return g_initialized ? g_backend : -1;
}

int bb_lsfg_create_context(struct AHardwareBuffer* in0, struct AHardwareBuffer* in1,
                           struct AHardwareBuffer* const* outs, uint32_t out_count, uint32_t width,
                           uint32_t height, int32_t format, char* err, size_t err_len) {
    std::scoped_lock lock{g_mutex};
    try {
        if (!g_initialized) {
            set_error(err, err_len, "bb_lsfg_create_context: not initialized");
            return -1;
        }
        if (in0 == nullptr || in1 == nullptr || outs == nullptr ||
            out_count != static_cast<uint32_t>(g_config.generation_count) || format != g_config.shared_format) {
            set_error(err, err_len, "bb_lsfg_create_context: invalid buffers");
            return -1;
        }
        if (g_backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL)
            return BbMako::create(in0, in1, outs, out_count, width, height, format);
        // After the last context was deleted the runtime was torn down: start it again.
        start_runtime();
        const std::vector<AHardwareBuffer*> outputs(outs, outs + out_count);
        const VkExtent2D extent{width, height};
        const auto vk_format = static_cast<VkFormat>(format);
        const auto make = [&]() {
            if (g_backend == BB_LSFG_BACKEND_LSFG4) {
                return LSFG_4_0::createContextFromAHB(in0, in1, outputs, extent, vk_format);
            }
            return g_performance ? LSFG_3_1P::createContextFromAHB(in0, in1, outputs, extent, vk_format)
                                 : LSFG_3_1::createContextFromAHB(in0, in1, outputs, extent, vk_format);
        };
        for (;;) {
            try {
                return make();
            } catch (const std::exception& e) {
                // The shaders are compiled with the context: the driver may refuse a set. The next one
                // from here on; the DXBC translation is the last, its failure is the caller's. LSFG 4.0
                // tries that in half and then in full precision, unless the buffers are the problem.
                if (g_set == SetDxbc && !runs_half()) {
                    throw;
                }
                if (g_backend == BB_LSFG_BACKEND_LSFG4 && dynamic_cast<const std::invalid_argument*>(&e) != nullptr) {
                    throw;
                }
                demote(std::string("the context failed to build with the ") +
                       (g_backend == BB_LSFG_BACKEND_LSFG4 ? "half-precision" : SetNames[g_set]) + " shaders: " +
                       e.what());
            }
            finalize_runtime();
            start_runtime();
        }
    } catch (const std::exception& e) {
        set_error(err, err_len, e.what());
    } catch (...) {
        set_error(err, err_len, "unknown error");
    }
    return -1;
}

int bb_lsfg_present(int ctx, int in_sem_fd, uint32_t count, BbLsfgPresent* out, char* err, size_t err_len) {
    std::scoped_lock lock{g_mutex};
    if (out != nullptr) {
        *out = {};
        out->out_ready_fd[0] = out->out_ready_fd[1] = out->out_ready_fd[2] = -1;
        out->batch_complete_fd = -1;
    }
    try {
        if (!g_initialized || out == nullptr || count > static_cast<uint32_t>(g_config.generation_count)) {
            if (in_sem_fd >= 0) close(in_sem_fd);
            set_error(err, err_len, "bb_lsfg_present: invalid call");
            return -1;
        }
        if (g_backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL) {
            // Sync files when the device has them (gpu_synced 1); otherwise the call waited.
            BbMako::present(ctx, in_sem_fd, count, out);
            return 0;
        }
        // The input semaphore is a sync file (or -1, already signaled); the framegen imports it.
        constexpr auto handle_type = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        const LSFG::AndroidFrameSyncFds sync =
            g_backend == BB_LSFG_BACKEND_LSFG4 ? LSFG_4_0::presentContextExportSyncFd(ctx, in_sem_fd, count)
            : g_performance ? LSFG_3_1P::presentContextWithCountExportSyncFd(ctx, in_sem_fd, count, handle_type)
                            : LSFG_3_1::presentContextWithCountExportSyncFd(ctx, in_sem_fd, count, handle_type);
        out->gpu_synced = sync.gpuDependenciesExported ? 1 : 0;
        for (size_t i = 0; i < sync.outputReadyFds.size() && i < 3; ++i) {
            out->out_ready_fd[i] = sync.outputReadyFds[i];
        }
        out->batch_complete_fd = sync.batchCompleteFd;
        return 0;
    } catch (const std::exception& e) {
        set_error(err, err_len, e.what());
    } catch (...) {
        set_error(err, err_len, "unknown error");
    }
    return -1;
}

int bb_lsfg_wait(int ctx, uint64_t timeout_ns) {
    std::scoped_lock lock{g_mutex};
    try {
        if (!g_initialized) {
            return -1;
        }
        if (g_backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL)
            return BbMako::wait(ctx, timeout_ns) ? 0 : -1;
        const bool done = g_backend == BB_LSFG_BACKEND_LSFG4 ? LSFG_4_0::waitContext(ctx, timeout_ns)
                          : g_performance                    ? LSFG_3_1P::waitContext(ctx, timeout_ns)
                                                             : LSFG_3_1::waitContext(ctx, timeout_ns);
        return done ? 0 : -1;
    } catch (...) {
        return -1;
    }
}

void bb_lsfg_destroy_context(int ctx) {
    std::scoped_lock lock{g_mutex};
    try {
        if (!g_initialized) {
            return;
        }
        if (g_backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL) {
            BbMako::destroy(ctx);
            return;
        }
        if (g_backend == BB_LSFG_BACKEND_LSFG4) {
            LSFG_4_0::deleteContext(ctx);
        } else if (g_performance) {
            LSFG_3_1P::deleteContext(ctx);
        } else {
            LSFG_3_1::deleteContext(ctx);
        }
    } catch (...) {
    }
}

void bb_lsfg_shutdown(void) {
    std::scoped_lock lock{g_mutex};
    try {
        if (g_initialized) {
            g_legacy_entry = false;
            if (g_backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL) BbMako::shutdown();
            else finalize_runtime();
        }
    } catch (...) {
    }
    g_initialized = false;
}

// The MAKO backend's text follows what runs (a context can fall back from FP16 to FP32 passes).
static const std::string& current_reason() {
    if (g_initialized && g_backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL) {
        g_reason = BbMako::reason();
    }
    return g_reason;
}

int bb_lsfg_precision(char* reason, size_t len) {
    std::scoped_lock lock{g_mutex};
    if (reason != nullptr && len > 0) {
        std::snprintf(reason, len, "%s", current_reason().c_str());
    }
    if (!g_initialized) return 0;
    // MAKO: 1 means Bloodframe's analysis passes run FP16; the released blend is FP32 either way.
    if (g_backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL) return BbMako::half() ? 1 : 0;
    return runs_half() ? 1 : 0;
}

int bb_lsfg_shader_set(char* reason, size_t len) {
    std::scoped_lock lock{g_mutex};
    if (reason != nullptr && len > 0) {
        std::snprintf(reason, len, "%s", current_reason().c_str());
    }
    if (!g_initialized) return -1;
    if (g_backend == BB_LSFG_BACKEND_LSFG4) return runs_half() ? BB_LSFG_SET_FP16_DXBC : BB_LSFG_SET_FP32_DXBC;
    if (g_backend != BB_LSFG_BACKEND_MAKO_EXPERIMENTAL) return static_cast<int>(g_set);
    // A host that started through the legacy init knows sets 0..2 only and would name any other
    // value "DXBC (translated)". The blend, most of the work, is full-precision SPIR-V; the reason
    // text says what FP16 covers.
    return g_legacy_entry ? BB_LSFG_SET_FP32_SPIRV : BB_LSFG_SET_MAKO_EXPERIMENTAL;
}

int bb_lsfg_diagnostics(char* buf, size_t len) {
    std::scoped_lock lock{g_mutex};
    if (buf == nullptr || len == 0) {
        return -1;
    }
    if (!g_initialized) {
        std::snprintf(buf, len, "not initialized");
        return -1;
    }
    if (g_backend == BB_LSFG_BACKEND_MAKO_EXPERIMENTAL) {
        std::snprintf(buf, len, "backend=mako-experimental model=MAKO-FG-1.24-blend motion=bloodframe-pyramid-search "
            "driver=\"%s\" ahb_transport=%s sync_path=%s precision=%s official_runtime=0 hdr=0",
            g_diag.driverName.c_str(), LSFG::ahbTransportModeName(g_diag.ahbTransportMode),
            BbMako::syncFd() ? "sync-fd" : "host", BbMako::half() ? "fp16-motion/fp32-blend" : "fp32");
        return 0;
    }
    const auto& d = g_diag;
    std::snprintf(buf, len,
                  "model=%s driver=\"%s\" (id %u, %s) api=%u.%u.%u ahb_transport=%s "
                  "input_copy=%d output_copy=%d vulkan_path=%s sync_path=%s spirv=0x%x sync_fd=%d "
                  "opaque_fd=%d precision=%s shaders=\"%s\" null_descriptor=%d",
                  g_backend == BB_LSFG_BACKEND_LSFG4 ? "lsfg-4.0" : g_performance ? "performance" : "quality",
                  d.driverName.c_str(),
                  static_cast<unsigned>(d.driverId), d.driverInfo.c_str(), VK_API_VERSION_MAJOR(d.apiVersion),
                  VK_API_VERSION_MINOR(d.apiVersion), VK_API_VERSION_PATCH(d.apiVersion),
                  LSFG::ahbTransportModeName(d.ahbTransportMode),
                  LSFG::ahbInputCopyRequired(d.ahbTransportMode) ? 1 : 0,
                  LSFG::ahbOutputCopyRequired(d.ahbTransportMode) ? 1 : 0, d.vulkanPath.c_str(),
                  d.synchronizationPath.c_str(), d.spirvTargetVersion, d.externalSemaphoreSyncFd ? 1 : 0,
                  d.externalSemaphoreOpaqueFd ? 1 : 0, runs_half() ? "fp16" : "fp32", SetNames[g_set],
                  d.supportDecision.nullDescriptor ? 1 : 0);
    return 0;
}

} // extern "C"
