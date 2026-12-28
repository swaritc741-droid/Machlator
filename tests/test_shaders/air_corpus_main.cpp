// Host-side AIR -> SPIR-V corpus check.
//
// Runs lower_air_bitcode_to_spirv() over AIR bitcode files dumped by the runtime's shader debug mode
// (<log>_shaders/NNNN_<name>_<vs|fs|cs>_<hash>[_FALLBACK].air.bc) and writes one TSV line per file:
//   <file>\t<stage>\t<ok|fail>\t<reason>
// Successful translations are written as <out_dir>/<file stem>.spv for spirv-val (see run_air_corpus.py).

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_set>
#include <vector>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

#include "graphics/metal/air_module.hpp"
#include "graphics/metal/metal_shaders.hpp"

#include "core/logger.hpp"

// Host stub for the runtime logger (core/logger.cpp is Android/POSIX-specific): translator
// diagnostics go to stderr only when MLR_CORPUS_VERBOSE is set.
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
using machlator::gfx::metal::MetallibFunction;
using machlator::gfx::metal::ShaderStage;

// MLR_CORPUS_DOWNGRADE_V1=1: every module is rewritten into the bitcode layout from before LLVM 5 (module version 1:
// no string table, global names in the module's VALUE_SYMTAB, metadata strings one record each, no abbreviations)
// and translated so. The SPIR-V must come out the same as from the original module: the check of the decoder's
// reading of old modules (Metal's AIR for macOS 10.13, Mina the Hollower, issue 56), for which no game file is here.
namespace downgrade {
struct BitWriter {
    std::vector<uint8_t> bytes;
    size_t bit = 0;
    void emit(uint64_t v, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i, ++bit) {
            if ((bit >> 3) >= bytes.size()) bytes.push_back(0);
            if ((v >> i) & 1) bytes[bit >> 3] |= static_cast<uint8_t>(1u << (bit & 7));
        }
    }
    void vbr(uint64_t v, uint32_t n) {
        const uint64_t hi = 1ull << (n - 1);
        while (v >= hi) {
            emit((v & (hi - 1)) | hi, n);
            v >>= n - 1;
        }
        emit(v, n);
    }
    void align32() {
        while (bit % 32) emit(0, 1);
    }
};

constexpr uint32_t kWidth = 3;  // abbreviation id width of every block written (ids 0..3 only)

struct Writer {
    BitWriter w;
    std::vector<size_t> len_pos;  // byte position of each open block's length word
    uint32_t width() const { return len_pos.empty() ? 2 : kWidth; }
    void enter(uint32_t id) {
        w.emit(1, width());
        w.vbr(id, 8);
        w.vbr(kWidth, 4);
        w.align32();
        len_pos.push_back(w.bit >> 3);
        w.emit(0, 32);
    }
    void end() {
        w.emit(0, width());
        w.align32();
        const size_t p = len_pos.back();
        len_pos.pop_back();
        const uint32_t words = static_cast<uint32_t>(((w.bit >> 3) - p - 4) / 4);
        for (int i = 0; i < 4; ++i) w.bytes[p + i] = static_cast<uint8_t>(words >> (8 * i));
    }
    void record(uint32_t code, const std::vector<uint64_t>& ops) {
        w.emit(3, width());
        w.vbr(code, 6);
        w.vbr(ops.size(), 6);
        for (uint64_t o : ops) w.vbr(o, 6);
    }
};

// METADATA_STRINGS [count, offsetToChars] + blob (vbr6 lengths, then the characters) -> one string each.
bool split_strings(const std::vector<uint64_t>& ops, const std::vector<uint8_t>& blob,
                   std::vector<std::string>& out) {
    if (ops.size() < 2 || ops[1] > blob.size()) return false;
    size_t bit = 0, pos = static_cast<size_t>(ops[1]);
    auto bits = [&](uint32_t n) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < n; ++i, ++bit) v |= static_cast<uint64_t>((blob[bit >> 3] >> (bit & 7)) & 1) << i;
        return v;
    };
    for (uint64_t s = 0; s < ops[0]; ++s) {
        uint64_t len = 0;
        for (uint32_t sh = 0;; sh += 5) {
            if ((bit + 6) > ops[1] * 8) return false;
            const uint64_t p = bits(6);
            len |= (p & 31) << sh;
            if (!(p & 32)) break;
        }
        if (pos + len > blob.size()) return false;
        out.emplace_back(reinterpret_cast<const char*>(blob.data() + pos), static_cast<size_t>(len));
        pos += static_cast<size_t>(len);
    }
    return true;
}

bool to_v1(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string& why) {
    using machlator::gfx::metal::BitcodeRecord;
    std::string err, strtab;
    machlator::gfx::metal::walk_llvm_bitcode(
        in.data(), in.size(),
        [&](const BitcodeRecord& r) {
            if (r.kind == BitcodeRecord::Kind::Record && r.block_id == 23 && r.rec_code == 1 && r.blob) {
                strtab.assign(reinterpret_cast<const char*>(r.blob->data()), r.blob->size());
            }
        },
        err);
    Writer wr;
    wr.w.emit('B', 8);
    wr.w.emit('C', 8);
    wr.w.emit(0xC0, 8);
    wr.w.emit(0xDE, 8);
    std::vector<uint32_t> stack;  // source blocks open
    int skip = 0;                 // depth inside a block that is left out
    uint32_t next_global = 0;
    std::vector<std::pair<uint32_t, std::string>> names;
    bool version_seen = false;
    const bool ok = machlator::gfx::metal::walk_llvm_bitcode(
        in.data(), in.size(),
        [&](const BitcodeRecord& r) {
            if (!why.empty()) return;
            if (r.kind == BitcodeRecord::Kind::EnterSubblock) {
                const bool parent_module = !stack.empty() && stack.back() == 8;
                stack.push_back(r.block_id);
                if (skip) {
                    ++skip;
                } else if (r.block_id == 0 /* BLOCKINFO */ || r.block_id == 23 /* STRTAB */ ||
                           r.block_id == 25 /* SYMTAB */ || (r.block_id == 14 && parent_module)) {
                    skip = 1;
                } else {
                    wr.enter(r.block_id);
                }
                return;
            }
            if (r.kind == BitcodeRecord::Kind::EndBlock) {
                if (stack.empty()) return;
                const uint32_t b = stack.back();
                stack.pop_back();
                if (skip) {
                    --skip;
                    return;
                }
                if (b == 8) {  // the module's names, as LLVM 3.x/4.x wrote them
                    wr.enter(14);
                    for (const auto& [id, s] : names) {
                        std::vector<uint64_t> ops{id};
                        for (char c : s) ops.push_back(static_cast<uint8_t>(c));
                        wr.record(1 /* VST_CODE_ENTRY */, ops);
                    }
                    wr.end();
                }
                wr.end();
                return;
            }
            if (skip || stack.empty()) return;
            const uint32_t b = r.block_id;
            std::vector<uint64_t> ops = *r.ops;
            if (b == 15 && r.rec_code == 35 /* METADATA_STRINGS */) {
                std::vector<std::string> strs;
                if (!split_strings(ops, *r.blob, strs)) {
                    why = "bad METADATA_STRINGS";
                    return;
                }
                for (const auto& s : strs) {
                    std::vector<uint64_t> o;
                    for (char c : s) o.push_back(static_cast<uint8_t>(c));
                    wr.record(1 /* METADATA_STRING_OLD */, o);
                }
                return;
            }
            if (r.blob && !r.blob->empty()) {
                why = "blob in block " + std::to_string(b) + " record " + std::to_string(r.rec_code);
                return;
            }
            if (b == 8) {
                if (r.rec_code == 1 /* VERSION */ && !ops.empty()) {
                    if (ops[0] != 2) {
                        why = "module version " + std::to_string(ops[0]);
                        return;
                    }
                    ops[0] = 1;
                    version_seen = true;
                } else if (r.rec_code == 13 /* VSTOFFSET */) {
                    return;
                } else if (r.rec_code == 7 || r.rec_code == 8 || r.rec_code == 14 || r.rec_code == 15) {
                    if (ops.size() < 3) {
                        why = "short global record";
                        return;
                    }
                    if (ops[1] && ops[0] + ops[1] <= strtab.size()) {
                        names.emplace_back(next_global, strtab.substr(static_cast<size_t>(ops[0]),
                                                                      static_cast<size_t>(ops[1])));
                    }
                    ++next_global;
                    ops.erase(ops.begin(), ops.begin() + 2);
                }
            }
            wr.record(r.rec_code, ops);
        },
        err);
    if (!ok) why = "walk: " + err;
    if (why.empty() && !version_seen) why = "no module version record";
    if (!why.empty()) return false;
    out = std::move(wr.w.bytes);
    return true;
}
}  // namespace downgrade

static ShaderStage stage_from_name(const std::string& n) {
    if (n.find("_vs_") != std::string::npos) return ShaderStage::Vertex;
    if (n.find("_fs_") != std::string::npos) return ShaderStage::Fragment;
    if (n.find("_cs_") != std::string::npos) return ShaderStage::Compute;
    if (n.find("_ms_") != std::string::npos) return ShaderStage::Mesh;
    if (n.find("_os_") != std::string::npos) return ShaderStage::Object;
    return ShaderStage::Unknown;
}

static const char* stage_tag(ShaderStage s) {
    switch (s) {
        case ShaderStage::Vertex: return "vs";
        case ShaderStage::Fragment: return "fs";
        case ShaderStage::Compute: return "cs";
        case ShaderStage::Mesh: return "ms";
        case ShaderStage::Object: return "os";
        default: return "other";
    }
}

// MLR_CORPUS_FC="<index>:<MTLDataType>:<value>,...": every function is specialised with these function constant values
// (make_specialized_function), e.g. "65535:33:16" (uint 16 at index 65535).
static bool read_constants(std::vector<machlator::gfx::metal::FunctionConstantValue>& fc_values) {
    const bool fc_on = std::getenv("MLR_CORPUS_FC") != nullptr;
    if (fc_on) {
        std::string spec = std::getenv("MLR_CORPUS_FC");
        size_t p = 0;
        while (p < spec.size()) {
            size_t e = spec.find(',', p);
            if (e == std::string::npos) e = spec.size();
            unsigned idx = 0, type = 0;
            double val = 0;
            if (std::sscanf(spec.substr(p, e - p).c_str(), "%u:%u:%lf", &idx, &type, &val) == 3) {
                machlator::gfx::metal::FunctionConstantValue v;
                v.index = idx;
                v.type = type;
                const uint32_t bytes = machlator::gfx::metal::function_constant_bytes(type);
                v.bytes.resize(bytes);
                if (type >= 3 && type <= 6) {
                    const float f = static_cast<float>(val);
                    for (uint32_t o = 0; o + 4 <= bytes; o += 4) std::memcpy(v.bytes.data() + o, &f, 4);
                } else {
                    const int64_t i = static_cast<int64_t>(val);
                    const uint32_t comp = std::max<uint32_t>(1, bytes / std::max<uint32_t>(
                        1, machlator::gfx::metal::function_constant_components(type)));
                    for (uint32_t o = 0; o + comp <= bytes; o += comp) std::memcpy(v.bytes.data() + o, &i, comp);
                }
                fc_values.push_back(std::move(v));
            }
            p = e + 1;
        }
    }
    return fc_on;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <dump_dir> <out_dir> [name_filter]\n", argv[0]);
        return 2;
    }
    // MLR_CORPUS_NO_CLUSTERED=1: translate as for a device without clustered subgroup operations (Qualcomm's driver).
    if (std::getenv("MLR_CORPUS_NO_CLUSTERED")) machlator::gfx::metal::set_subgroup_clustered_supported(false);
    // MLR_CORPUS_NO_U64_BITCAST=1: split 64-bit addresses with convert + shift (Qualcomm's OpBitcast defect).
    if (std::getenv("MLR_CORPUS_NO_U64_BITCAST")) machlator::gfx::metal::set_u64_split_by_bitcast_ok(false);
    // MLR_CORPUS_SG_ACTIVE_SOURCE=1: subgroup broadcasts never name a lane that is not running.
    if (std::getenv("MLR_CORPUS_SG_ACTIVE_SOURCE")) machlator::gfx::metal::set_subgroup_inactive_source_unsafe(true);
    // MLR_CORPUS_CLIP_EMUL=1: clip distances emulated (driver without shaderClipDistance, Mali).
    if (std::getenv("MLR_CORPUS_CLIP_EMUL")) machlator::gfx::metal::set_clip_distance_emulated(true);
    // Helper pixels kept through texel reads (Turnip on Adreno 8xx, metal_shaders.hpp set_helper_texel_reads).
    if (std::getenv("MLR_CORPUS_HELPER_TEX")) machlator::gfx::metal::set_helper_texel_reads(true);
    // MLR_CORPUS_UBO=1: `constant` [[buffer(0..7)]] read as push-descriptor uniform blocks (kUboSet), as the runtime
    // does where VkContext::ubo_cbuffers() is on.
    // "exact": bound at the buffer's own address (set_ubo_cbuffers_exact, Mali).
    if (const char* ubo = std::getenv("MLR_CORPUS_UBO")) {
        machlator::gfx::metal::set_ubo_cbuffers(true);
        machlator::gfx::metal::set_ubo_cbuffers_exact(std::string(ubo) == "exact");
    }
    // MLR_CORPUS_ALIGNED_LOADS=1: buffer-root words state the AIR alignment (set_aligned_word_loads, Mali).
    if (std::getenv("MLR_CORPUS_ALIGNED_LOADS")) machlator::gfx::metal::set_aligned_word_loads(true);
    // MLR_CORPUS_NO_HOIST=1: constant loads stay where they are used (set_const_hoist, PanVK).
    if (std::getenv("MLR_CORPUS_NO_HOIST")) machlator::gfx::metal::set_const_hoist(false);
    // MLR_CORPUS_LOOP_EXITS=1: counted loops end when the count is reached or passed (Mali).
    if (std::getenv("MLR_CORPUS_LOOP_EXITS")) machlator::gfx::metal::set_loop_exit_bounds(true);
    // MLR_CORPUS_AB=<mask>: translator A/B bits (kTranslatorAb*, marker machlator_translator_ab), e.g. 16 =
    // legacy_root_load.
    if (const char* ab = std::getenv("MLR_CORPUS_AB")) {
        machlator::gfx::metal::set_translator_ab(static_cast<uint32_t>(std::strtoul(ab, nullptr, 0)));
    }
    // MLR_CORPUS_FLUSH=1: translate on a thread that rounds every way but the usual one and takes tiny numbers for 0, as the
    // threads of some games do (core/plain_float_mode.hpp).
    if (std::getenv("MLR_CORPUS_FLUSH")) {
#if defined(__x86_64__)
        _mm_setcsr(_mm_getcsr() | 0x8040u | 0x2000u);  // flush to zero, denormals are zero, round down
#elif defined(__aarch64__)
        __asm__ volatile("msr fpcr, %0" : : "r"(uint64_t{0x1800000}));  // the same two
#endif
    }
    fs::path in_dir = argv[1];
    fs::path out_dir = argv[2];
    std::string filter = argc > 3 ? argv[3] : "";
    fs::create_directories(out_dir);
    // "@file": only the functions whose hash starts with one of the words of that file (the tags of a phone log).
    std::unordered_set<std::string> wanted;
    if (!filter.empty() && filter[0] == '@') {
        std::ifstream f(filter.substr(1));
        for (std::string w; f >> w;) wanted.insert(w.substr(w.find(':') + 1, 12));
        filter.clear();
    }

    // A regular file (e.g. the game's staticshadermetal_final.cache) is scanned for embedded MTLB
    // metallibs; every function of every metallib is translated.
    if (fs::is_regular_file(in_dir)) {
        std::ifstream f(in_dir, std::ios::binary);
        std::vector<uint8_t> blob((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        size_t libs = 0, ok = 0, fail = 0, idx = 0;
        std::vector<MetallibFunction> all;
        for (size_t off = 0; off + 4 <= blob.size(); ++off) {
            if (std::memcmp(blob.data() + off, "MTLB", 4) != 0) continue;
            machlator::gfx::metal::ParsedMetallib lib;
            std::string perr;
            if (!machlator::gfx::metal::parse_metallib(blob.data() + off, blob.size() - off, lib, perr)) continue;
            ++libs;
            for (auto& fn : lib.functions) all.push_back(std::move(fn));
        }
        // Ray tracing: a ray-generation kernel (rgs_*) is translated together with the functions its pipeline
        // links. Which ones the game links is not in the cache, so every kernel gets all the visible functions
        // (miss, closest hit, any hit) and one or two intersection wrappers. MLR_CORPUS_NO_RT_LINK=1: kernels alone.
        std::vector<std::string> callable_names;
        std::vector<std::vector<const MetallibFunction*>> callable_variants;
        size_t kernels = 0;
        const bool rt_link = std::getenv("MLR_CORPUS_NO_RT_LINK") == nullptr;
        const auto own_stage = [](ShaderStage s) {  // a pipeline stage; others are ray tracing parts
            return s == ShaderStage::Vertex || s == ShaderStage::Fragment || s == ShaderStage::Compute ||
                   s == ShaderStage::Mesh || s == ShaderStage::Object;
        };
        for (const auto& fn : all) {
            if (fn.stage == ShaderStage::Compute && fn.name.rfind("rgs_", 0) == 0) ++kernels;
            if (own_stage(fn.stage)) continue;
            size_t n = std::find(callable_names.begin(), callable_names.end(), fn.name) - callable_names.begin();
            if (n == callable_names.size()) {
                callable_names.push_back(fn.name);
                callable_variants.emplace_back();
            }
            callable_variants[n].push_back(&fn);
        }
        std::vector<const MetallibFunction*> linked_once;
        size_t kernel_no = 0;
        {
            for (const auto& fn : all) {
                const std::string hash = machlator::gfx::metal::shader_hash_hex(fn, 8);
                char stem[160];
                std::snprintf(stem, sizeof(stem), "%04zu_%s_%s_%s", idx++, fn.name.c_str(), stage_tag(fn.stage),
                              hash.c_str());
                std::vector<const MetallibFunction*> linked;
                if (rt_link && fn.stage == ShaderStage::Compute && fn.name.rfind("rgs_", 0) == 0) {
                    // Visible functions: every variant, so each meets every kernel whose payload it fits (a kernel
                    // only builds in the ones that fit). Intersection wrappers: in rotation, they all fit every
                    // kernel and 87 copies per trace would only inflate the module (17 MiB with
                    // MLR_CORPUS_RT_LINK_ALL=1, which links them all too).
                    const bool every = std::getenv("MLR_CORPUS_RT_LINK_ALL") != nullptr;
                    for (size_t n = 0; n < callable_variants.size(); ++n) {
                        const auto& variants = callable_variants[n];
                        const bool all = every || callable_names[n].find("intersection.function") == std::string::npos;
                        for (size_t v = all ? 0 : kernel_no % variants.size(); v < variants.size();
                             v += all ? 1 : std::max<size_t>(kernels, 1)) {
                            linked.push_back(variants[v]);
                        }
                    }
                    ++kernel_no;
                }
                if (!filter.empty() && std::string(stem).find(filter) == std::string::npos) continue;
                if (!wanted.empty() && !wanted.contains(hash.substr(0, 12))) continue;
                if (std::getenv("MLR_CORPUS_DUMP_BC")) {  // raw AIR bitcode next to the .spv (for llvm-dis)
                    std::ofstream b(out_dir / (std::string(stem) + ".air.bc"), std::ios::binary);
                    b.write(reinterpret_cast<const char*>(fn.bitcode.data()), static_cast<std::streamsize>(fn.bitcode.size()));
                }
                std::vector<uint32_t> words;
                std::string err;
                bool good = false;
                if (rt_link && !own_stage(fn.stage)) {
                    // Not a stage of its own: it is checked as part of the kernels it is linked into.
                    std::printf("%s\t%s\tlinked\t\n", stem, stage_tag(fn.stage));
                    continue;
                }
                std::vector<uint32_t> uses;
                MetallibFunction v1fn, spec;
                const MetallibFunction* use = &fn;
                static std::vector<machlator::gfx::metal::FunctionConstantValue> constants;
                static const bool specialised = read_constants(constants);
                if (specialised) {
                    machlator::gfx::metal::make_specialized_function(fn, constants, spec);
                    use = &spec;
                }
                if (std::getenv("MLR_CORPUS_DOWNGRADE_V1")) {
                    v1fn = fn;
                    std::string why;
                    if (downgrade::to_v1(fn.bitcode, v1fn.bitcode, why)) {
                        use = &v1fn;
                    } else {
                        std::fprintf(stderr, "%s: not rewritten as version 1 (%s)\n", stem, why.c_str());
                    }
                }
                try {
                    good = machlator::gfx::metal::lower_air_bitcode_to_spirv(*use, words, err, linked.empty() ? nullptr : &linked, &uses);
                } catch (const std::exception& ex) {
                    err = std::string("exception: ") + ex.what();
                }
                if (good) {
                    ++ok;
                    for (size_t l = 0; l < linked.size() && l < uses.size(); ++l) {  // only what really got built in
                        if (uses[l] != 0 && std::find(linked_once.begin(), linked_once.end(), linked[l]) == linked_once.end()) {
                            linked_once.push_back(linked[l]);
                        }
                    }
                    std::ofstream o(out_dir / (std::string(stem) + ".spv"), std::ios::binary);
                    o.write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size() * 4));
                    std::printf("%s\t%s\tok\t%zu linked, %zu words\n", stem, stage_tag(fn.stage), linked.size(), words.size());
                } else {
                    ++fail;
                    for (char& c : err) {
                        if (c == '\t' || c == '\n') c = ' ';
                    }
                    std::printf("%s\t%s\tfail\t%s\n", stem, stage_tag(fn.stage), err.c_str());
                }
            }
        }
        size_t callables = 0;
        for (const auto& variants : callable_variants) callables += variants.size();
        std::fprintf(stderr, "metallibs=%zu translated=%zu failed=%zu | linked functions: %zu of %zu were built into a "
                             "translated kernel\n", libs, ok, fail, linked_once.size(), callables);
        if (std::getenv("MLR_CORPUS_VERBOSE")) {
            for (const auto& variants : callable_variants) {
                for (const MetallibFunction* f : variants) {
                    if (std::find(linked_once.begin(), linked_once.end(), f) == linked_once.end()) {
                        std::fprintf(stderr, "never built in: %s %s\n", f->name.c_str(),
                                     machlator::gfx::metal::shader_hash_hex(*f, 8).c_str());
                    }
                }
            }
        }
        return 0;
    }

    std::vector<machlator::gfx::metal::FunctionConstantValue> fc_values;
    bool fc_on = read_constants(fc_values);

    // MLR_CORPUS_MESH_THREADS=1: mesh and object functions as for drawMeshThreads with a grid that is no multiple of the
    // threadgroup (kMeshThreadsConstant). MLR_CORPUS_LINK=<file.air.bc>: a visible function linked to every function.
    if (std::getenv("MLR_CORPUS_MESH_THREADS")) {
        machlator::gfx::metal::FunctionConstantValue v;
        v.name = machlator::gfx::metal::kMeshThreadsConstant;
        v.type = 53;  // bool
        v.bytes = {1};
        fc_values.push_back(std::move(v));
        fc_on = true;
    }
    MetallibFunction link;
    std::vector<const MetallibFunction*> linked;
    if (const char* path = std::getenv("MLR_CORPUS_LINK")) {
        std::ifstream f(path, std::ios::binary);
        link.name = "linked";  // the only one: found whatever the reference calls it
        link.bitcode.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        linked.push_back(&link);
    }

    std::vector<fs::path> files;
    for (const auto& e : fs::recursive_directory_iterator(in_dir)) {
        if (!e.is_regular_file()) continue;
        std::string n = e.path().filename().string();
        if (n.size() < 7 || n.compare(n.size() - 7, 7, ".air.bc") != 0) continue;
        if (!filter.empty() && n.find(filter) == std::string::npos) continue;
        files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());

    size_t ok = 0, fail = 0, wrong_declarations = 0;
    for (const auto& p : files) {
        std::string n = p.filename().string();
        std::ifstream f(p, std::ios::binary);
        MetallibFunction fn;
        fn.name = n;
        fn.stage = stage_from_name(n);
        fn.bitcode.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        if (std::getenv("MLR_CORPUS_DOWNGRADE_V1")) {
            std::vector<uint8_t> v1;
            std::string why;
            if (downgrade::to_v1(fn.bitcode, v1, why)) {
                fn.bitcode = std::move(v1);
            } else {
                std::fprintf(stderr, "%s: not rewritten as version 1 (%s)\n", n.c_str(), why.c_str());
            }
        }
        if (fc_on) {
            MetallibFunction spec;
            machlator::gfx::metal::make_specialized_function(fn, fc_values, spec);
            fn = std::move(spec);
        }

        // MLR_CORPUS_ARGBUF=<n>: also print the argument buffer layout at [[buffer(n)]] (MTLArgumentEncoder) to stderr.
        if (const char* ab = std::getenv("MLR_CORPUS_ARGBUF")) {
            machlator::gfx::metal::air::AirParamMeta pm;
            std::string aerr;
            const uint32_t idx = static_cast<uint32_t>(std::strtoul(ab, nullptr, 10));
            if (machlator::gfx::metal::air::air_argument_buffer_layout(fn, idx, pm, aerr)) {
                std::fprintf(stderr, "ARGBUF %s buffer %u: size %u align %u", n.c_str(), idx, pm.arg_size, pm.arg_align);
                for (const auto& m : pm.arg_members) {
                    std::fprintf(stderr, " %s@%u/%u", m.name.c_str(), m.offset, m.size);
                    if (m.id != UINT32_MAX) std::fprintf(stderr, "[id %u x%u %s]", m.id, m.count, m.kind.c_str());
                }
                std::fprintf(stderr, "\n");
            } else {
                std::fprintf(stderr, "ARGBUF %s buffer %u: none (%s)\n", n.c_str(), idx, aerr.c_str());
            }
        }

        // MLR_CORPUS_DECLARATIONS=1: the parameters and outputs read without the code must be those read with it.
        if (std::getenv("MLR_CORPUS_DECLARATIONS")) {
            namespace air = machlator::gfx::metal::air;
            air::AirModule whole, decl;
            std::string e1, e2;
            const auto text = [](const air::AirModule& m) {
                std::string s = std::to_string(m.entry_fn_val_idx) + " " + std::to_string(m.patch_type) + " " +
                                std::to_string(m.patch_cps) + (m.early_fragment_tests ? " early" : "");
                for (const auto& p : m.param_meta) {
                    s += "|" + std::to_string(p.arg_idx) + p.semantic + std::to_string(p.location_idx) + "x" +
                         std::to_string(p.location_count) + (p.unused ? "-" : "+") + p.arg_name + ":" + p.type_name + p.user_name +
                         std::to_string(p.arg_size) + "," + std::to_string(p.arg_align) + p.access;
                    for (const auto& a : p.arg_members) s += "/" + a.name + std::to_string(a.offset) + a.kind + std::to_string(a.id);
                }
                for (const auto& o : m.output_meta) s += "|" + o.semantic + std::to_string(o.render_target) + o.type_name + o.user_name;
                return s;
            };
            const bool a = air::decode_air_module(fn, whole, e1), b = air::decode_air_declarations(fn, decl, e2);
            if (a && (!b || text(whole) != text(decl))) {
                std::fprintf(stderr, "DECLARATIONS %s differ (%s)\n", n.c_str(), e2.c_str());
                ++wrong_declarations;
            }
        }

        std::vector<uint32_t> words;
        std::string err;
        bool good = false;
        try {
            good = machlator::gfx::metal::lower_air_bitcode_to_spirv(fn, words, err, linked.empty() ? nullptr : &linked);
        } catch (const std::exception& ex) {
            err = std::string("exception: ") + ex.what();
        }
        if (good) {
            ++ok;
            std::string stem = n.substr(0, n.size() - 7);
            std::ofstream o(out_dir / (stem + ".spv"), std::ios::binary);
            o.write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size() * 4));
            std::printf("%s\t%s\tok\t\n", n.c_str(), stage_tag(fn.stage));
        } else {
            ++fail;
            for (char& c : err) {
                if (c == '\t' || c == '\n') c = ' ';
            }
            std::printf("%s\t%s\tfail\t%s\n", n.c_str(), stage_tag(fn.stage), err.c_str());
        }
    }
    std::fprintf(stderr, "translated=%zu failed=%zu\n", ok, fail);
    return wrong_declarations ? 1 : 0;
}
