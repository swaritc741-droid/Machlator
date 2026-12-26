// Times the MSL source compiler and prints a digest of all it makes, for changes that must not alter a byte
// (run_msl_time.py builds and runs it):
//   msl_time digest <src_dir>       one line per entry point: hashes of its AirModule, SPIR-V, parameters and argument buffers,
//                                   or the error; compared between two versions of the compiler with a plain diff;
//   msl_time time <src_dir> [n]     milliseconds of each step over all sources, the best of n runs, and what a library costs
//                                   (newLibraryWithSource: with every function compiled, then each function made once);
//   msl_time profile <src_dir> [s]  where the processor is during s seconds of that (Linux: samples by address, for addr2line).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "core/logger.hpp"
#include "graphics/metal/msl_lexer.hpp"
#include "graphics/metal/msl_parser.hpp"
#include "graphics/metal/msl_preprocess.hpp"
#include "graphics/metal/msl_to_air.hpp"

namespace machlator {
void log_msg(LogLevel, const char*, const char*, ...) {}
}  // namespace machlator

namespace fs = std::filesystem;
using namespace machlator::gfx::metal;

namespace {

// Every field of what is hashed, lengths included.
struct Digest {
    std::string bytes;
    template <typename T>
    void num(T v) {
        const uint64_t x = static_cast<uint64_t>(v);
        bytes.append(reinterpret_cast<const char*>(&x), 8);
    }
    void real(double v) { bytes.append(reinterpret_cast<const char*>(&v), 8); }
    void text(const std::string& s) {
        num(s.size());
        bytes += s;
    }
    template <typename C>
    void nums(const C& c) {
        num(c.size());
        for (const auto& v : c) num(v);
    }
    std::string hex() const {
        const msl::ContentKey k = msl::content_key(bytes.data(), bytes.size());
        char b[64];
        std::snprintf(b, sizeof(b), "%016llx%016llx/%zu", static_cast<unsigned long long>(k.a), static_cast<unsigned long long>(k.b), bytes.size());
        return b;
    }
    void members(const std::vector<air::AirParamMeta::StructMember>& ms) {
        num(ms.size());
        for (const auto& m : ms) {
            num(m.offset), num(m.size), num(m.count), text(m.type), text(m.name), text(m.kind), num(m.id);
            members(m.members);
        }
    }
    void param(const air::AirParamMeta& p) {
        num(p.arg_idx), text(p.semantic), text(p.unknown), num(p.location_idx), num(p.location_count), num(p.unused);
        text(p.arg_name), text(p.type_name), text(p.user_name), num(p.interp_flat), num(p.interp_no_perspective), num(p.interp_centroid);
        num(p.interp_sample), num(p.arg_members.size());
        for (const auto& m : p.arg_members) num(m.offset), num(m.size), num(m.id), num(m.count), text(m.kind), text(m.name);
        num(p.arg_size), num(p.arg_align), text(p.access);
        members(p.struct_members);
    }
    void inst(const air::AirInst& i) {
        num(i.bb_idx), num(i.val_idx), num(i.rec_code), num(i.op_kind), num(i.explicit_type), num(i.callee_val_idx), num(i.align);
        num(i.clamp_array_indices), num(i.binop_flags), nums(i.args), nums(i.indices), num(i.phi_incoming.size());
        for (const auto& [a, b] : i.phi_incoming) num(a), num(b);
        num(i.switch_cases.size());
        for (const auto& [a, b] : i.switch_cases) num(a), num(b);
    }
    void module(const air::AirModule& m) {
        num(m.version), text(m.strtab), num(m.types.size());
        for (const auto& t : m.types) {
            num(t.kind), num(t.bits), num(t.count), num(t.pointee), num(t.addrspace), num(t.is_opaque_ptr), num(t.packed), text(t.name), nums(t.elems);
        }
        num(m.values.size());
        for (const auto& v : m.values) {
            num(v.kind), num(v.type_id), num(v.is_null), num(v.is_undef), num(v.i_val), num(v.u_val), real(v.f_val), nums(v.data_words);
            nums(v.elems), text(v.name), num(v.strtab_off), num(v.strtab_len), num(v.addrspace), num(v.init_id), num(v.param_idx);
            num(v.spv_id), num(v.spv_type), num(v.guarded_spv_id), num(v.guarded_off), num(v.guarded_root), num(v.guarded_dyn);
            num(v.guarded_dyn_signed), num(v.guarded_dyn_vec4_reach), num(v.guarded_dyn_base), num(v.guarded_dyn_zeros), num(v.guard_mask);
            num(v.is_physical_ptr), num(v.local_alloca_elem_air_type), num(v.ce_rec_code), num(v.ce_opcode), num(v.ce_src_elem_ty);
        }
        num(m.md_nodes.size());
        for (const auto& n : m.md_nodes) num(n.is_str), num(n.is_val), text(n.str), num(n.val_type), num(n.val_idx), nums(n.elems);
        for (const auto& [k, v] : std::map<std::string, std::vector<uint32_t>>(m.named_md.begin(), m.named_md.end())) text(k), nums(v);
        num(m.entry_fn_val_idx), num(m.first_local_value), num(m.stage), num(m.param_meta.size());
        for (const auto& p : m.param_meta) param(p);
        num(m.output_meta.size());
        for (const auto& o : m.output_meta) {
            num(o.field_idx), text(o.semantic), num(o.render_target), num(o.rt_index), text(o.arg_name), text(o.type_name);
            text(o.depth_qualifier), text(o.user_name), num(o.clip_array_size), num(o.invariant), text(o.unknown);
        }
        num(m.early_fragment_tests), num(m.patch_type), num(m.patch_cps), num(m.patch_cp_inputs.size());
        for (const auto& c : m.patch_cp_inputs) num(c.location), text(c.type_name);
        num(m.num_bbs), num(m.insts.size());
        for (const auto& i : m.insts) inst(i);
        num(m.spare_insts.size()), num(m.entry_uniform_prefix), num(m.has_fwd_ref), num(m.fc_values.size());
        for (const auto& [k, v] : std::map<uint32_t, uint32_t>(m.fwd_ref_types.begin(), m.fwd_ref_types.end())) num(k), num(v);
        nums(std::vector<uint32_t>([&] { std::vector<uint32_t> s(m.fc_globals.begin(), m.fc_globals.end()); std::sort(s.begin(), s.end()); return s; }()));
        nums(std::vector<uint32_t>([&] { std::vector<uint32_t> s(m.fc_defined.begin(), m.fc_defined.end()); std::sort(s.begin(), s.end()); return s; }()));
        for (const auto& [k, v] : std::map<uint32_t, std::vector<uint64_t>>(m.global_init_words.begin(), m.global_init_words.end())) num(k), nums(v);
        num(m.global_init_patches.size()), num(m.global_init_alias.size());
    }
};

FunctionConstantValue constant(uint32_t index, uint8_t type, uint32_t v) {
    FunctionConstantValue c;
    c.index = index;
    c.type = type;
    for (int k = 0; k < (type == 53 ? 1 : 4); ++k) c.bytes.push_back(static_cast<uint8_t>(v >> (8 * k)));
    return c;
}

struct Source {
    std::string name, text;
};

int digest(const std::vector<Source>& sources) {
    const std::pair<const char*, std::vector<FunctionConstantValue>> variants[] = {
        {"none", {}},
        {"fetch", {constant(0, 33, 0x76543210u), constant(1, 33, 0x76543210u), constant(2, 53, 1), constant(3, 53, 1), constant(4, 53, 1)}},
        {"plain", {constant(0, 33, 0x76543210u), constant(1, 33, 0x76543210u), constant(2, 53, 0), constant(3, 53, 0), constant(4, 53, 1)}}};
    for (const Source& s : sources) {
        msl::MslOptions opts;
        std::vector<msl::MslEntryPoint> entries;
        std::string err;
        if (!msl::list_msl_entry_points(s.text, opts, entries, err)) {
            std::printf("%s\tfront end: %s\n", s.name.c_str(), err.c_str());
            continue;
        }
        std::string pre;
        Digest d;
        msl::preprocess(s.text, {{"__METAL_VERSION__", "230"}}, pre, err);
        d.text(pre);
        std::printf("%s\t%zu entries, preprocessed %s\n", s.name.c_str(), entries.size(), d.hex().c_str());
        for (const auto& [tag, constants] : variants) {
            opts.constants = constants;
            for (const msl::MslEntryPoint& e : entries) {
                air::AirModule mod;
                MetallibFunction fn, packed;
                std::vector<msl::FunctionConstantName> read;
                std::printf("%s\t%s@%s\t", s.name.c_str(), e.name.c_str(), tag);
                if (!msl::compile_msl_to_air(s.text, e.name, opts, mod, fn, err, &read)) {
                    std::printf("error %s\n", err.c_str());
                    continue;
                }
                Digest a, w, r;
                a.module(mod);
                for (const auto& c : read) a.num(c.index), a.text(c.name);
                std::vector<uint32_t> spv;
                const bool lowered = lower_air_module_to_spirv(fn, mod, spv, err);
                w.nums(spv);
                msl::make_msl_function(s.text, opts, e, packed);
                std::vector<air::AirParamMeta> params;
                std::string perr;
                r.num(msl::msl_function_params(packed, params, perr));
                r.text(perr);
                for (const auto& p : params) r.param(p);
                for (uint32_t b = 0; b < 31; ++b) {
                    air::AirParamMeta p;
                    const bool there = msl::msl_argument_buffer_layout(packed, b, p, perr);
                    r.num(there);
                    r.text(there ? "" : perr);
                    if (there) r.param(p);
                }
                std::printf("air %s spirv %s reflection %s\n", a.hex().c_str(), lowered ? w.hex().c_str() : err.c_str(), r.hex().c_str());
            }
        }
    }
    return 0;
}

double now_ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

struct Times {
    double pre = 0, lex = 0, parse = 0, air = 0, spirv = 0, library = 0;
    size_t libraries = 0, functions = 0;
};
Times once(const std::vector<Source>& sources, std::vector<double>* each) {
    Times t;
    std::string err;
    const std::vector<std::pair<std::string, std::string>> defs = {{"__METAL_VERSION__", "230"}, {"__HAVE_FMA__", "1"}, {"__METAL_MACOS__", "1"}};
    for (const Source& s : sources) {
        std::vector<msl::MslEntryPoint> entries;
        double a = now_ms();
        std::string pre;
        if (!msl::preprocess(s.text, defs, pre, err)) continue;
        double b = now_ms();
        t.pre += b - a;
        std::vector<msl::Token> toks;
        msl::tokenize(pre, toks, err);
        a = now_ms();
        t.lex += a - b;
        {
            msl::Program prog;
            msl::parse_program(std::move(toks), prog, err);
        }
        t.parse += now_ms() - a;
        a = now_ms();
        std::vector<std::pair<air::AirModule, MetallibFunction>> mods;
        msl::on_compile_stack([&] {  // as msl_library_from_source does
            if (!msl::list_msl_entry_points(s.text, {}, entries, err)) return;
            mods.resize(entries.size());
            b = now_ms();
            for (size_t i = 0; i < entries.size(); ++i) msl::compile_msl_to_air(s.text, entries[i].name, {}, mods[i].first, mods[i].second, err);
        });
        if (mods.empty()) continue;
        const double c = now_ms();
        t.air += c - b;
        t.library += c - a;
        if (each) each->push_back(c - a);
        for (auto& [m, f] : mods) {
            std::vector<uint32_t> spv;
            if (!m.insts.empty()) lower_air_module_to_spirv(f, m, spv, err);
        }
        t.spirv += now_ms() - c;
        ++t.libraries;
        t.functions += entries.size();
    }
    return t;
}

}  // namespace

#ifdef __linux__
#include <csignal>
#include <execinfo.h>
#include <sys/time.h>
#include <ucontext.h>
namespace {
constexpr int kDepth = 24;
void* g_samples[60000][kDepth];
std::atomic<int> g_count{0};
void on_prof(int, siginfo_t*, void* uc) {
    const int n = g_count.fetch_add(1);
    if (n >= 60000) return;
    // Frame pointers: the program is built with them.
    auto* c = static_cast<ucontext_t*>(uc);
    g_samples[n][0] = reinterpret_cast<void*>(c->uc_mcontext.gregs[REG_RIP]);
    uintptr_t bp = static_cast<uintptr_t>(c->uc_mcontext.gregs[REG_RBP]);
    const uintptr_t sp = static_cast<uintptr_t>(c->uc_mcontext.gregs[REG_RSP]);
    for (int k = 1; k < kDepth; ++k) {
        if (bp < sp || bp > sp + (1u << 20) || (bp & 7)) break;
        g_samples[n][k] = reinterpret_cast<void**>(bp)[1];
        const uintptr_t up = reinterpret_cast<uintptr_t*>(bp)[0];
        if (up <= bp) break;
        bp = up;
    }
}
}  // namespace
#endif

int main(int argc, char** argv) {
    if (argc < 3) return std::fprintf(stderr, "usage: %s digest|time|profile <src_dir> [n] [name part]\n", argv[0]), 2;
    std::vector<Source> sources;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(argv[2])) {
        if (e.path().extension() == ".metal" && (argc < 5 || e.path().stem().string().find(argv[4]) != std::string::npos)) files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    size_t bytes = 0;
    for (const auto& p : files) {
        std::ifstream f(p, std::ios::binary);
        sources.push_back({p.stem().string(), std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>())});
        bytes += sources.back().text.size();
    }
    const std::string mode = argv[1];
    if (mode == "digest") return digest(sources);
    const int n = argc > 3 ? std::max(1, std::atoi(argv[3])) : 5;
#ifdef __linux__
    if (mode == "profile") {
        struct sigaction sa{};
        sa.sa_sigaction = on_prof;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGPROF, &sa, nullptr);
        const itimerval iv{{0, 1000}, {0, 1000}};
        setitimer(ITIMER_PROF, &iv, nullptr);
        for (const double end = now_ms() + n * 1000.0; now_ms() < end;) once(sources, nullptr);
        const itimerval off{};
        setitimer(ITIMER_PROF, &off, nullptr);
        for (int i = 0; i < std::min(g_count.load(), 60000); ++i) {
            for (int k = 0; k < kDepth && g_samples[i][k]; ++k) std::printf("%s%p", k ? " " : "", g_samples[i][k]);
            std::printf("\n");
        }
        return 0;
    }
#endif
    Times best;
    std::vector<double> each;
    for (int i = 0; i < n; ++i) {
        std::vector<double> e;
        const Times t = once(sources, &e);
        if (i == 0 || t.library < best.library) best = t, each = e;
    }
    std::sort(each.begin(), each.end());
    std::printf("%zu sources, %zu KB, %zu libraries, %zu functions; best of %d runs\n", sources.size(), bytes / 1024, best.libraries, best.functions, n);
    std::printf("preprocess %.1f ms, tokens %.1f, parse %.1f | library (front end + every function to AIR) %.1f, of it AIR %.1f | SPIR-V %.1f\n",
                best.pre, best.lex, best.parse, best.library, best.air, best.spirv);
    std::printf("a library: %.2f ms on average, median %.2f, the slowest %.1f\n", best.library / static_cast<double>(std::max<size_t>(1, best.libraries)),
                each.empty() ? 0.0 : each[each.size() / 2], each.empty() ? 0.0 : each.back());
    return 0;
}
