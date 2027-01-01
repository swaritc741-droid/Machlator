// The SPIR-V disk cache (metal_shaders.cpp): functions with the same shader keep its words once, and everything reads them
// back, also from a file that was damaged. Usage: shader_cache_test <empty folder>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/logger.hpp"
#include "graphics/metal/constexpr_sampler.hpp"
#include "graphics/metal/metal_runtime_compiler_crash.hpp"
#include "graphics/metal/metal_shaders.hpp"
#include "graphics/metal/msl_to_air.hpp"
#include "graphics/metal/shader_facts.hpp"

namespace machlator {
void log_msg(LogLevel, const char*, const char*, ...) {}
}  // namespace machlator

using namespace machlator::gfx::metal;
namespace fs = std::filesystem;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++g_failed;
}

// Three functions with one shader, and one with another.
const char kSource[] = R"(
#include <metal_stdlib>
using namespace metal;
struct In { float4 position [[position]]; float2 uv [[user(locn0)]]; float4 tint [[user(locn1)]]; };
fragment float4 one(In in [[stage_in]]) { return in.tint * in.uv.x; }
fragment float4 two(In in [[stage_in]]) { return in.tint * in.uv.x; }
fragment float4 three(In in [[stage_in]]) { return in.tint * in.uv.x; }
fragment float4 other(In in [[stage_in]]) { return in.tint * in.uv.y + 1.0; }
)";

// Names the translator has no Location for, more of them in the vertex function (Path of Exile 2's kind).
const char kPair[] = R"(
#include <metal_stdlib>
using namespace metal;
struct Out {
    float4 position [[position]];
    float4 uv [[user(texcoord0)]];
    float4 a [[user(auto_loaonjpi_gebkiedd0)]]; float4 b [[user(auto_s_bjbiebel_gagmlgan0)]]; float4 c [[user(auto_kjiklagf_gebkiedd0)]];
    float4 d [[user(auto_s_pfaagjon_enjgjbbn0)]]; float4 e [[user(auto_s_pfaagjon_dlikgffd0)]]; float4 color3 [[user(color3)]];
    float4 f [[user(auto_f0)]]; float4 g [[user(auto_g0)]]; float4 h [[user(auto_h0)]];
};
vertex Out vs(uint id [[vertex_id]]) {
    Out o; float n = float(id);
    o.position = float4(n); o.uv = float4(n + 1); o.a = float4(n + 2); o.b = float4(n + 3); o.c = float4(n + 4); o.d = float4(n + 5);
    o.e = float4(n + 6); o.color3 = float4(n + 7); o.f = float4(n + 8); o.g = float4(n + 9); o.h = float4(n + 10);
    return o;
}
struct In { float4 color3 [[user(color3)]]; float4 h [[user(auto_h0)]]; float4 e [[user(auto_s_pfaagjon_dlikgffd0)]]; };
fragment float4 fs(In in [[stage_in]]) { return in.color3 * in.h + in.e; }
)";

// Two sampler states written in the shader: the words name the slots constexpr_samplers.txt gives them.
const char kSampled[] = R"(
#include <metal_stdlib>
using namespace metal;
struct In { float4 position [[position]]; float2 uv [[user(locn0)]]; };
fragment float4 soft_one(In in [[stage_in]], texture2d<float> t [[texture(0)]]) {
    constexpr sampler s(filter::linear, address::repeat);
    return t.sample(s, in.uv);
}
fragment float4 hard_one(In in [[stage_in]], texture2d<float> t [[texture(0)]]) {
    constexpr sampler s(filter::nearest, address::clamp_to_edge);
    return t.sample(s, in.uv);
}
)";

struct Made {
    std::vector<uint32_t> words;
    ShaderTranslateInfo info;
    bool ok = false;
};
Made make(const MetallibFunction& f) {
    Made m;
    std::string err;
    m.ok = translate_air_to_spirv(f, m.words, err, &m.info) && !m.info.fallback;
    if (!m.ok) std::printf("   %s: %s %s\n", f.name.c_str(), err.c_str(), m.info.reason.c_str());
    return m;
}
uintmax_t size_of(const std::string& p) {
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    return ec ? 0 : n;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    fs::remove_all(argv[1]);
    std::vector<msl::MslEntryPoint> entries;
    std::string err;
    if (!msl::list_msl_entry_points(kSource, {}, entries, err) || entries.size() != 4) {
        std::printf("the source does not compile: %s\n", err.c_str());
        return 1;
    }
    std::vector<MetallibFunction> f(4);
    for (int i = 0; i < 4; ++i) msl::make_msl_function(kSource, {}, entries[static_cast<size_t>(i)], f[static_cast<size_t>(i)]);

    const std::string dir = init_shader_disk_cache(argv[1], "test");
    const Made one = make(f[0]), two = make(f[1]), other = make(f[3]);
    const auto entry = [&](int i) { return shader_cache_entry(f[static_cast<size_t>(i)].stage, shader_function_key(f[static_cast<size_t>(i)])); };
    check(one.ok && two.ok && other.ok && one.words == two.words && one.words != other.words, "two functions, one shader");
    check(one.info.cache_path == entry(0) && one.info.words_key == shader_function_key(f[0]), "the first has its words itself");
    check(two.info.cache_path == entry(0) && two.info.words_key == one.info.words_key && two.info.spirv_hash == one.info.spirv_hash,
          "the second names the first one's file");
    check(size_of(entry(1)) != 0 && size_of(entry(1)) < 120 && size_of(entry(0)) > one.words.size() * 4, "and its own is small");
    check(other.info.cache_path == entry(3) && other.info.spirv_hash != one.info.spirv_hash, "another shader has a file of its own");
    check(shader_stores_of_known_words() == 1, "which is counted");

    std::vector<uint32_t> back;
    check(read_cached_spirv(two.info.cache_path, back) && back == one.words, "the words are read by cache_path");
    back.clear();
    check(!read_cached_spirv(entry(1), back) && back.empty(), "an entry without words gives none");

    uint64_t hits = 0, stores = 0, hits2 = 0, stores2 = 0;
    get_shader_disk_cache_stats(hits, stores);
    const Made again = make(f[1]);
    get_shader_disk_cache_stats(hits2, stores2);
    check(again.ok && again.words == two.words && again.info.cache_path == entry(0) && again.info.words_key == one.info.words_key &&
          again.info.spirv_hash == one.info.spirv_hash && hits2 == hits + 1 && stores2 == stores, "asked for again: from the files");

    // Another run: nothing is known until the function index tells (note_cached_words). Here it does, for another key.
    note_cached_words(f[3].stage, shader_function_key(f[3]), 12345, 99);
    const Made third = make(f[2]);
    check(third.ok && third.words == one.words && third.info.cache_path == entry(0), "a third one names the same file");

    // The file with the words is damaged: whoever comes next translates again and the words are there once more.
    {
        std::fstream io(entry(0), std::ios::in | std::ios::out | std::ios::binary);
        io.seekp(60);
        io.put('\x55');
    }
    const Made healed = make(f[2]);
    back.clear();
    check(healed.ok && healed.words == one.words && healed.info.cache_path == entry(2) && read_cached_spirv(entry(2), back) &&
          back == one.words, "damaged words: translated again, into a file of its own");
    get_shader_disk_cache_stats(hits, stores);
    const Made kept = make(f[2]);
    get_shader_disk_cache_stats(hits2, stores2);
    check(kept.ok && kept.words == one.words && hits2 == hits + 1 && stores2 == stores, "and found there from then on");
    bool all_read = true;
    for (int i : {0, 1, 0, 1, 2}) {
        const Made m = make(f[static_cast<size_t>(i)]);
        back.clear();
        all_read = all_read && m.ok && m.words == one.words && read_cached_spirv(m.info.cache_path, back) && back == one.words;
    }
    check(all_read, "the others get them as well");
    get_shader_disk_cache_stats(hits, stores);
    for (int i : {0, 1, 2}) make(f[static_cast<size_t>(i)]);
    get_shader_disk_cache_stats(hits2, stores2);
    check(hits2 == hits + 3 && stores2 == stores, "and nothing is translated any more");
    // There and not to be opened (here a link to itself; on a phone, no descriptor left): it is not this one's to delete.
    const std::string shared = make(f[1]).info.cache_path;
    fs::rename(shared, shared + ".away");
    std::error_code no_links;  // a Windows account without the right to make them
    fs::create_symlink(shared, shared, no_links);
    const Made meanwhile = no_links ? one : make(f[1]);
    check(meanwhile.ok && meanwhile.words == one.words && (no_links || fs::is_symlink(fs::symlink_status(shared))), "words that cannot be opened: translated again, nothing deleted");
    fs::rename(shared + ".away", shared);
    check(make(f[0]).info.cache_path == shared && read_cached_spirv(shared, back) && back == one.words, "and there for the others afterwards");
    fs::remove(make(f[1]).info.cache_path);
    const Made alone = make(f[1]);
    check(alone.ok && alone.words == one.words && size_of(alone.info.cache_path) > one.words.size() * 4, "words that are gone: the function gets them itself");

    const ShaderFacts facts = read_shader_facts(one.words, ShaderStage::Fragment, true);
    check(facts.varyings_scanned && facts.frag_input_mask != 0 && facts.frag_no_effects && !facts.writes_layer && !facts.skinned,
          "what the shader reads and writes");
    check(!read_shader_facts(one.words, ShaderStage::Fragment, false).frag_no_effects, "a stub is never left out");

    // A vertex and a fragment function that only the names bring together (varying_link.hpp).
    std::vector<msl::MslEntryPoint> pair;
    check(msl::list_msl_entry_points(kPair, {}, pair, err) && pair.size() == 2, "a pair with names of its own compiles");
    MetallibFunction pf[2];
    for (size_t i = 0; i < 2 && i < pair.size(); ++i) msl::make_msl_function(kPair, {}, pair[i], pf[i]);
    const bool vs_first = pf[0].stage == ShaderStage::Vertex;
    Made vs = make(pf[vs_first ? 0 : 1]);
    const Made ps = make(pf[vs_first ? 1 : 0]);
    const ShaderFacts vf = read_shader_facts(vs.words, ShaderStage::Vertex, true), ff = read_shader_facts(ps.words, ShaderStage::Fragment, true);
    check(vs.ok && ps.ok && __builtin_popcount(vf.vert_output_mask) == 10 && __builtin_popcount(ff.frag_input_mask) == 3, "with all their varyings");
    check((vf.vert_output_mask | ff.frag_input_mask) >> 28 == 0, "none of them above Location 27");
    const VaryingLink l = link_varyings(vf.vert_output_mask, vf.varying_tags, ff.frag_input_mask, ff.varying_tags);
    std::printf("   vertex writes %08x, fragment reads %08x, moved: %s\n", vf.vert_output_mask, ff.frag_input_mask, l.key().c_str());
    check((ff.frag_input_mask & ~l.written) == 0, "every input has an output");
    const uint32_t n = move_varying_outputs(vs.words, l);
    const ShaderFacts after = read_shader_facts(vs.words, ShaderStage::Vertex, true);
    bool meet = after.vert_output_mask == l.written && (n != 0) == l.moved;
    for (uint32_t i = 0; i < 32; ++i) {
        if (ff.frag_input_mask >> i & 1u) meet = meet && ff.varying_tags[i] == after.varying_tags[i];
    }
    check(meet, "and it is the one of its name");
    // The list of the samplers in shaders: a cache without it, or with a damaged one, is emptied at the next start.
    std::vector<msl::MslEntryPoint> sampled;
    check(msl::list_msl_entry_points(kSampled, {}, sampled, err) && sampled.size() == 2, "two shaders with samplers of their own compile");
    MetallibFunction sf[2];
    for (size_t i = 0; i < 2 && i < sampled.size(); ++i) msl::make_msl_function(kSampled, {}, sampled[i], sf[i]);
    const auto was_kept = [&](const MetallibFunction& fn) {
        uint64_t h = 0, s = 0, h2 = 0, s2 = 0;
        init_shader_disk_cache(argv[1], "test");
        get_shader_disk_cache_stats(h, s);
        const Made m = make(fn);
        get_shader_disk_cache_stats(h2, s2);
        return m.ok && h2 == h + 1;
    };
    const auto slot_of = [](size_t i) {
        uint64_t bits = 0;
        uint32_t slot = 0;
        return constexpr_sampler_at(i, bits, slot) ? std::pair(bits, slot) : std::pair<uint64_t, uint32_t>();
    };
    const Made soft = make(sf[0]), hard = make(sf[1]);
    const auto a = slot_of(0), b = slot_of(1);
    check(soft.ok && hard.ok && soft.words != hard.words && constexpr_sampler_count() == 2 && a.second != b.second, "each has a slot");
    check(was_kept(sf[0]) && was_kept(sf[1]) && was_kept(f[1]) && slot_of(0) == a && slot_of(1) == b, "the next start knows them and keeps the cache");
    const std::string list = dir + "/constexpr_samplers.txt";
    fs::remove(list);
    check(!was_kept(sf[1]) && slot_of(0) == std::pair(b.first, a.second), "the list is gone: so is the cache, for the slots are given anew");
    check(was_kept(sf[1]) && !was_kept(sf[0]) && was_kept(sf[0]), "which is kept from then on");
    for (const char* what : {"zeros", "a line less", "nothing"}) {
        std::ifstream in(list, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        if (what[0] == 'z') text.assign(text.size(), '\0');
        if (what[0] == 'a') text.resize(text.size() - 21);
        if (what[0] == 'n') text.clear();
        std::ofstream(list, std::ios::binary).write(text.data(), static_cast<std::streamsize>(text.size()));
        const bool kept_it = was_kept(sf[0]);
        check(!kept_it && was_kept(sf[0]) && constexpr_sampler_count() == 1, (std::string("the list holds ") + what + ": the cache is emptied, once").c_str());
        make(sf[1]);
    }
    const auto save = [&](const char* file, const std::vector<uint32_t>& words) {
        std::ofstream(fs::path(argv[1]) / file, std::ios::binary)
            .write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size() * 4));
    };
    save("pair_vs.spv", vs.words);  // for spirv-val
    save("pair_fs.spv", ps.words);

    // Another run, whose app has another compiler for Metal source, or another translator: the numbers beside the cache.
    const fs::path at(dir);
    const auto put = [&](const char* file, const std::string& text) { std::ofstream(at / file, std::ios::binary) << text; };
    const auto there = [&](const char* file) { return fs::exists(at / file); };
    const auto count = [&] {
        size_t n = 0;
        for (const auto& e : fs::directory_iterator(at)) n += e.path().extension() == ".spv";
        return n;
    };
    const auto fill = [&] {
        for (MetallibFunction& one_of : f) make(one_of);
        // The entry of a compiled library's function: the same without the mark that it was made from source.
        fs::copy_file(entry(3), at / "fs_00000000000000aa.spv", fs::copy_options::overwrite_existing);
        std::fstream io(at / "fs_00000000000000aa.spv", std::ios::in | std::ios::out | std::ios::binary);
        io.seekg(28);
        const int flags = io.get();
        io.seekp(28);
        io.put(static_cast<char>(flags & ~4));
        put("msl_sources.idx", std::string(100, 'k'));
        put("functions.aa.k6.idx", "x");
        put("vk_pipeline_cache.aa.bin", "x");
        put("vk_pipeline_cache.aa.warmed.v2.txt", "x");
        put("pretranslated.txt", "x");
        return (flags & 4) != 0;
    };
    check(fill() && count() >= 5, "an entry says that its function was made from source");
    init_shader_disk_cache(argv[1], "test");
    check(count() >= 5 && there("functions.aa.k6.idx") && there("vk_pipeline_cache.aa.warmed.v2.txt"), "the same app: all stays");
    put("translator_msl.id", "0123456789abcdef\n");
    init_shader_disk_cache(argv[1], "test");
    check(count() == 1 && there("fs_00000000000000aa.spv") && there("vk_pipeline_cache.aa.bin") && there("pretranslated.txt"),
          "another compiler for Metal source: what compiled libraries gave stays");
    check(!there("functions.aa.k6.idx") && !there("vk_pipeline_cache.aa.warmed.v2.txt"), "no list names what is gone");
    fill();
    init_shader_disk_cache(argv[1], "test");
    check(count() >= 5, "which happens once");
    put("translator.id", "0123456789abcdef\n");
    init_shader_disk_cache(argv[1], "test");
    check(count() == 0 && !there("functions.aa.k6.idx") && !there("pretranslated.txt") && there("vk_pipeline_cache.aa.bin") &&
              there("msl_sources.idx"), "another translator: every shader goes, what is known of the sources stays");
    for (const auto& e : fs::directory_iterator(at)) {
        if (e.path().extension() == ".idx") fs::remove(e.path());
    }
    put("fs_00000000000000aa.spv", "");
    put("translator_msl.id", "0123456789abcdef\n");
    init_shader_disk_cache(argv[1], "test");
    check(count() == 0, "an entry that cannot be read goes with them");

    // A shader the driver's compiler crashed on: careful once, then a stub, and with that driver only.
    fs::remove(at / "gpu_faults.txt");
    const auto start = [&](const char* driver) { compiler_crash::open(init_shader_disk_cache(argv[1], driver), driver); };
    const auto crash = [](const char* tag) {  // what the crash handler does
        char line[15 + sizeof(compiler_crash::g_rest)];
        const size_t n = compiler_crash::entry(tag, line);
        if (n != 0) std::ofstream(compiler_crash::g_file, std::ios::binary | std::ios::app).write(line, static_cast<std::streamsize>(n));
        return n != 0;
    };
    start("test");
    check(!compiler_crash::on("fs:0123456789ab"), "no crash, nothing is known");
    check(crash("fs_0123456789ab") && !crash("") && !crash("fs_0123456789ab(stub)"), "the crash handler writes it down");
    start("test");
    check(compiler_crash::on("fs:0123456789ab") && !compiler_crash::on("fs:0123456789ac") && gpu_fault_stub_count() == 0,
          "the next run compiles that shader with care");
    start("another");
    check(!compiler_crash::on("fs:0123456789ab") && gpu_fault_stub_count() == 0, "another driver knows nothing of it");
    start("test");
    check(crash("fs_0123456789ab"), "it crashes that way too");
    start("test");
    check(gpu_fault_stub_count() == 1, "the run after that leaves it out");
    fs::remove(at / "gpu_faults.txt");
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
