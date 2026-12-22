#include "extract/extract.hpp"

#include <pe-parse/parse.h>

#include <cstdlib>
#include <filesystem>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

using namespace Extract;

const std::unordered_map<std::string, uint32_t> nameIdxTable = {{
    { "mipmaps", 255 },
    { "alpha[0]", 267 },
    { "alpha[1]", 268 },
    { "alpha[2]", 269 },
    { "alpha[3]", 270 },
    { "beta[0]", 275 },
    { "beta[1]", 276 },
    { "beta[2]", 277 },
    { "beta[3]", 278 },
    { "beta[4]", 279 },
    { "gamma[0]", 257 },
    { "gamma[1]", 259 },
    { "gamma[2]", 260 },
    { "gamma[3]", 261 },
    { "gamma[4]", 262 },
    { "delta[0]", 257 },
    { "delta[1]", 263 },
    { "delta[2]", 264 },
    { "delta[3]", 265 },
    { "delta[4]", 266 },
    { "delta[5]", 258 },
    { "delta[6]", 271 },
    { "delta[7]", 272 },
    { "delta[8]", 273 },
    { "delta[9]", 274 },
    { "generate", 256 },
    { "p_mipmaps", 255 },
    { "p_alpha[0]", 290 },
    { "p_alpha[1]", 291 },
    { "p_alpha[2]", 292 },
    { "p_alpha[3]", 293 },
    { "p_beta[0]", 298 },
    { "p_beta[1]", 299 },
    { "p_beta[2]", 300 },
    { "p_beta[3]", 301 },
    { "p_beta[4]", 302 },
    { "p_gamma[0]", 280 },
    { "p_gamma[1]", 282 },
    { "p_gamma[2]", 283 },
    { "p_gamma[3]", 284 },
    { "p_gamma[4]", 285 },
    { "p_delta[0]", 280 },
    { "p_delta[1]", 286 },
    { "p_delta[2]", 287 },
    { "p_delta[3]", 288 },
    { "p_delta[4]", 289 },
    { "p_delta[5]", 281 },
    { "p_delta[6]", 294 },
    { "p_delta[7]", 295 },
    { "p_delta[8]", 296 },
    { "p_delta[9]", 297 },
    { "p_generate", 256 },
}};

namespace {
    auto& shaders() {
        static std::unordered_map<uint32_t, std::vector<uint8_t>> shaderData;
        return shaderData;
    }

    auto& shadersMutex() {
        static std::mutex mutex;
        return mutex;
    }

    int on_resource(void*, const peparse::resource& res) {
        if (res.type != peparse::RT_RCDATA || res.buf == nullptr || res.buf->bufLen <= 0)
            return 0;
        std::vector<uint8_t> resource_data(res.buf->bufLen);
        std::copy_n(res.buf->buf, res.buf->bufLen, resource_data.data());
        shaders()[res.name] = resource_data;
        return 0;
    }

    // bloodframe: the one Lossless.dll the host names (setDllPath); no search of Steam or Wine folders.
    std::string& dllPathStorage() {
        static std::string path;
        return path;
    }

    std::string getDllPath() {
        std::lock_guard lock(shadersMutex());
        return dllPathStorage();
    }
}

void Extract::setDllPath(const std::string& path) {
    std::lock_guard lock(shadersMutex());
    dllPathStorage() = path;
}

namespace {
    // Reads the dll unless it is loaded, then checks that it has what the caller is going to use.
    // Nothing stays cached when it has not, so that a newer dll can be tried.
    void loadDll(const std::function<void()>& check) {
        const std::string dllPath = getDllPath();
        std::lock_guard lock(shadersMutex());
        try {
            if (shaders().empty()) {
                peparse::parsed_pe* dll = peparse::ParsePEFromFile(dllPath.c_str());
                if (!dll)
                    throw std::runtime_error("Unable to read Lossless.dll (" + dllPath + ")");
                const std::unique_ptr<peparse::parsed_pe, decltype(&peparse::DestructParsedPE)>
                    owner(dll, peparse::DestructParsedPE);
                peparse::IterRsrc(dll, on_resource, nullptr);
            }
            check();
        } catch (...) {
            shaders().clear();
            throw;
        }
    }
}

void Extract::extractShaders() {
    loadDll([] {
        for (const auto& [name, idx] : nameIdxTable)
            if (shaders().find(idx) == shaders().end())
                throw std::runtime_error(
                    "Shader not found: " + name
                    + ".\n- Is Lossless Scaling up to date?");
    });
}

void Extract::extractShaders(uint32_t firstId, uint32_t lastId, const std::string& needs) {
    loadDll([&] {
        for (uint32_t id = firstId; id <= lastId; ++id)
            if (shaders().find(id) == shaders().end())
                throw std::runtime_error("This Lossless.dll has no shader "
                    + std::to_string(id) + ": " + needs);
    });
}

std::vector<uint8_t> Extract::getShader(const std::string& name) {
    std::lock_guard lock(shadersMutex());
    if (shaders().empty())
        throw std::runtime_error("Shaders are not loaded.");

    auto hit = nameIdxTable.find(name);
    if (hit == nameIdxTable.end())
        throw std::runtime_error("Shader hash not found: " + name);

    auto sit = shaders().find(hit->second);
    if (sit == shaders().end())
        throw std::runtime_error("Shader not found: " + name);

    return sit->second;
}

std::vector<std::string> Extract::getShaderNames() {
    std::vector<std::string> names;
    names.reserve(nameIdxTable.size());
    for (const auto& entry : nameIdxTable)
        names.push_back(entry.first);
    std::sort(names.begin(), names.end());
    return names;
}

uint32_t Extract::getShaderId(const std::string& name) {
    const auto hit = nameIdxTable.find(name);
    return hit == nameIdxTable.end() ? 0 : hit->second;
}

std::vector<uint8_t> Extract::getResource(uint32_t id) {
    std::lock_guard lock(shadersMutex());
    if (shaders().empty())
        throw std::runtime_error("Shaders are not loaded.");

    const auto hit = shaders().find(id);
    return hit == shaders().end() ? std::vector<uint8_t>{} : hit->second;
}
