// Host bench of the MSL source compiler (runtime/graphics/metal/msl_*.cpp): every *.metal file of a directory goes
// through MSL -> AirModule -> SPIR-V (compile_msl_to_spirv); one TSV line per entry point on stdout:
//   <file stem>\t<entry>\t<vs|fs|cs|?>\t<ok|fail>\t<reason>
// and <out_dir>/<stem>.<entry>.spv for every module produced. run_msl_bench.py builds it and runs spirv-val.
//   --link <vertex.spv> <fragment.spv> <out.spv>: the vertex module as a pipeline with that fragment module has it
// (varying_link.hpp).

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/logger.hpp"
#include "graphics/metal/msl_to_air.hpp"
#include "graphics/metal/shader_facts.hpp"

// Host stub for the runtime logger: diagnostics go to stderr only when MLR_CORPUS_VERBOSE is set.
namespace machlator {
void log_msg(LogLevel level, const char* tag, const char* fmt, ...) {
    static const bool verbose = std::getenv("MLR_CORPUS_VERBOSE") != nullptr;
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "[%d/%s] ", static_cast<int>(level), tag);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}
}  // namespace machlator

namespace fs = std::filesystem;
using namespace machlator::gfx::metal;

static const char* stage_tag(ShaderStage s) {
    switch (s) {
        case ShaderStage::Vertex: return "vs";
        case ShaderStage::Fragment: return "fs";
        case ShaderStage::Compute: return "cs";
        default: return "?";
    }
}

static std::string one_line(std::string s) {
    for (char& c : s) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    return s;
}

static std::vector<uint32_t> read_words(const char* path) {
    std::ifstream f(path, std::ios::binary);
    const std::string all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> words(all.size() / 4);
    std::copy_n(all.data(), words.size() * 4, reinterpret_cast<char*>(words.data()));
    return words;
}

static int link(char** argv) {
    std::vector<uint32_t> vs = read_words(argv[2]);
    const std::vector<uint32_t> fs = read_words(argv[3]);
    const ShaderFacts v = read_shader_facts(vs, ShaderStage::Vertex, true), f = read_shader_facts(fs, ShaderStage::Fragment, true);
    const VaryingLink l = link_varyings(v.vert_output_mask, v.varying_tags, f.frag_input_mask, f.varying_tags, f.frag_input_int_mask);
    const uint32_t moved = move_varying_outputs(vs, l), added = fill_varying_outputs(vs, l);
    std::ofstream(argv[4], std::ios::binary).write(reinterpret_cast<const char*>(vs.data()), static_cast<std::streamsize>(vs.size() * 4));
    std::printf("moved %u added %u key %s\n", moved, added, l.key().c_str());
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 5 && std::string(argv[1]) == "--link") return link(argv);
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <src_dir> <out_dir> [name_filter]\n", argv[0]);
        return 2;
    }
    const fs::path src = argv[1], out = argv[2];
    const std::string filter = argc > 3 ? argv[3] : "";
    fs::create_directories(out);
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(src)) {
        if (e.path().extension() == ".metal" && e.path().filename().string().find(filter) != std::string::npos) {
            files.push_back(e.path());
        }
    }
    std::sort(files.begin(), files.end());
    // Each entry point is compiled with three sets of function constants (Unity 6 HLSLcc's: rp_input_remap_mask 0,
    // rp_output_remap_mask 1, has_framebuffer_fetch 2, has_vrr_api 3, has_base_vertex_instance 4; other sources
    // ignore them): none (every constant undefined), "fetch" (what Unity passes on an Apple-family GPU: framebuffer
    // fetch, identity remaps, VRR and base vertex on) and "plain" (no fetch, no VRR).
    auto fc_bool = [](uint32_t index, bool v) {
        FunctionConstantValue c;
        c.index = index;
        c.type = 53;  // MTLDataTypeBool
        c.bytes = {static_cast<uint8_t>(v ? 1 : 0)};
        return c;
    };
    auto fc_uint = [](uint32_t index, uint32_t v) {
        FunctionConstantValue c;
        c.index = index;
        c.type = 33;  // MTLDataTypeUInt
        c.bytes = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16),
                   static_cast<uint8_t>(v >> 24)};
        return c;
    };
    std::vector<std::pair<std::string, msl::MslOptions>> variants(3);
    variants[0].first = "none";
    variants[1].first = "fetch";
    variants[1].second.constants = {fc_uint(0, 0x76543210u), fc_uint(1, 0x76543210u), fc_bool(2, true),
                                    fc_bool(3, true), fc_bool(4, true)};
    variants[2].first = "plain";
    variants[2].second.constants = {fc_uint(0, 0x76543210u), fc_uint(1, 0x76543210u), fc_bool(2, false),
                                    fc_bool(3, false), fc_bool(4, true)};
    for (const auto& p : files) {
        std::ifstream f(p, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const std::string stem = p.stem().string();
        msl::MslOptions opts;
        std::vector<msl::MslEntryPoint> eps;
        std::string err;
        try {
            if (!msl::list_msl_entry_points(text, opts, eps, err)) {
                std::printf("%s\t-\t?\tfail\tfront end: %s\n", stem.c_str(), one_line(err).c_str());
                continue;
            }
            if (eps.empty()) {
                std::printf("%s\t-\t?\tfail\tno entry point\n", stem.c_str());
                continue;
            }
            for (const auto& [tag, vopts] : variants) {
                for (const auto& ep : eps) {
                    std::vector<uint32_t> spv;
                    MetallibFunction fn;
                    const std::string name = ep.name + "@" + tag;
                    if (!msl::compile_msl_to_spirv(text, ep.name, vopts, spv, fn, err)) {
                        std::printf("%s\t%s\t%s\tfail\t%s\n", stem.c_str(), name.c_str(), stage_tag(ep.stage),
                                    one_line(err).c_str());
                        continue;
                    }
                    std::ofstream o(out / (stem + "." + name + ".spv"), std::ios::binary);
                    o.write(reinterpret_cast<const char*>(spv.data()), static_cast<std::streamsize>(spv.size() * 4));
                    std::printf("%s\t%s\t%s\tok\t\n", stem.c_str(), name.c_str(), stage_tag(ep.stage));
                }
            }
        } catch (const std::exception& e) {
            std::printf("%s\t-\t?\tfail\tinternal exception: %s\n", stem.c_str(), one_line(e.what()).c_str());
        }
        std::fflush(stdout);
    }
    return 0;
}
