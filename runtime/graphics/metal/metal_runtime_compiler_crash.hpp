#pragma once

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>

#include "../../core/logger.hpp"
#include "metal_shaders.hpp"

// Shaders the driver's compiler crashed on, which ends the game. The crash handler adds a line to gpu_faults.txt, the list of
// shaders that hung the GPU (metal_shaders.cpp): a strike like those, with that driver only. With the first one the shader is
// compiled without the driver's optimisations from the next start on (careful_flags); if that crashes as well, it has its
// second strike and is a stub. Rise of the Tomb Raider: Qualcomm's 512.891.17 crashed on a fragment shader of 49,903 words.
namespace machlator::gfx::metal::compiler_crash {

inline constexpr const char* kWhy = "the driver's compiler crashed on it";
// Set by open(), before the first shader is compiled, and only read from then on.
inline char g_file[512] = {};
inline char g_rest[256] = {};  // a line without its tag
inline std::unordered_set<std::string> g_shaders;
inline std::atomic<bool> g_any{false};

// `dir`: what init_shader_disk_cache returned; `driver`: what it was given.
inline void open(const std::string& dir, const std::string& driver) {
    g_shaders.clear();
    std::snprintf(g_rest, sizeof(g_rest), " e%u d=%s %s\n", kGpuFaultRetryEpoch, driver.c_str(), kWhy);
    std::snprintf(g_file, sizeof(g_file), "%s/gpu_faults.txt", dir.c_str());
    if (std::FILE* const f = std::fopen(g_file, "r")) {
        char line[512];
        while (std::fgets(line, sizeof(line), f)) {
            if (std::strlen(line) > 15 && std::strcmp(line + 15, g_rest) == 0) g_shaders.emplace(line, 15);
        }
        std::fclose(f);
    }
    g_any.store(!g_shaders.empty(), std::memory_order_release);
    for (const std::string& tag : g_shaders) {
        MLR_LOGW("MLR_MTL", "Shader %s: %s in an earlier run. Compiled without the driver's optimisations now", tag.c_str(), kWhy);
    }
}
// `tag`: "<stage>:<12 hex digits>".
inline bool on(const std::string& tag) { return g_any.load(std::memory_order_acquire) && g_shaders.count(tag) != 0; }

// The line for one more crash on `tag` (or with '_' for ':'), to be added at the end of g_file; returns its length, 0 for
// something that is no tag. Takes no lock and no memory: for the crash handler.
inline size_t entry(const char* tag, char (&line)[15 + sizeof(g_rest)]) {
    if (!g_file[0] || strnlen(tag, 16) != 15) return 0;
    std::memcpy(line, tag, 15);
    line[2] = ':';
    const size_t rest = strnlen(g_rest, sizeof(g_rest));
    std::memcpy(line + 15, g_rest, rest);
    return 15 + rest;
}

}  // namespace machlator::gfx::metal::compiler_crash
