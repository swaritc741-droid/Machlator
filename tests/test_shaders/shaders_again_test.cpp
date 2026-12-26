// metal_runtime_shaders_again.inl: the shaders of the last runs, translated again before the start. The translator, the cache,
// the list and the store of known sources are the real ones; the PSO library's files, the thread pool and the background queue
// are small stand-ins, and the clock is the test's. Usage: shaders_again_test <empty folder>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <unistd.h>

#include "core/logger.hpp"
#include "graphics/metal/metal_runtime_msl_entries.hpp"
#include "graphics/metal/metal_runtime_msl_known.hpp"
#include "graphics/metal/metal_runtime_only_drawn.hpp"
#include "graphics/metal/metal_runtime_recent_functions.hpp"
#include "graphics/metal/metal_shaders.hpp"
#include "graphics/metal/msl_to_air.hpp"

namespace machlator {
void log_msg(LogLevel, const char*, const char*, ...) {}
}  // namespace machlator

namespace machlator::gfx::metal {
namespace {
constexpr const char* kTag = "TEST";
struct {
    std::string pso_library_dir;
} g_debug_opts;
msl::KnownAnswers g_known_sources;
msl::EntryHabit g_entry_habit;
std::atomic<uint64_t> g_msl_put_off{0};
RecentFunctions g_recent_functions;
std::atomic<int64_t> g_now{1}, g_tick{0};  // every look at the clock takes g_tick
int64_t steady_now_ns() { return g_now.fetch_add(g_tick); }
void keep_known_source(uint32_t kind, const msl::ContentKey& key, const std::string& answer) { g_known_sources.add(kind, key, answer); }

enum class StartupStage : int { LoadingGame = 3, WarmupShaders = 1 };
std::atomic<int> g_stage{0};
void set_startup_stage(StartupStage s, uint32_t = 0, uint32_t = 0) { g_stage = static_cast<int>(s); }
namespace particles {
std::atomic<uint32_t> g_seconds_left{0};
}
namespace compile_gov {
void log_summary(const char*) {}
}
enum class BgRank { kRest };
std::vector<std::function<void()>> g_jobs;
bool bg_submit(const void*, BgRank, std::function<void()> run) {
    g_jobs.push_back(std::move(run));
    return true;
}
std::atomic<bool> g_skip_compiling{false};
template <typename Fn, typename Stop>
void parallel_for(size_t n, Fn&& fn, Stop&& stop) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    for (int w = 0; w < 4; ++w) {
        pool.emplace_back([&] {
            for (size_t i = next.fetch_add(1); i < n && !g_skip_compiling && !stop(); i = next.fetch_add(1)) fn(i);
        });
    }
    for (auto& t : pool) t.join();
}

// A file of the PSO library: here the header, the name, then the bytes.
struct PsoLibFnHeader {
    uint32_t magic, version, stage, name_len;
};
constexpr uint32_t kPsoLibFnMagic = 0x1234, kPsoLibFnVersion = 1;
std::string psolib_fn_path(const std::string& dir, uint64_t key) {
    char name[32];
    std::snprintf(name, sizeof(name), "/fn_%016llx.bin", static_cast<unsigned long long>(key));
    return dir + name;
}
void psolib_write(const std::string& dir, const MetallibFunction& fn) {
    const PsoLibFnHeader h{kPsoLibFnMagic, kPsoLibFnVersion, static_cast<uint32_t>(fn.stage), static_cast<uint32_t>(fn.name.size())};
    std::ofstream out(psolib_fn_path(dir, shader_function_key(fn)), std::ios::binary);
    out.write(reinterpret_cast<const char*>(&h), sizeof(h));
    out << fn.name;
    out.write(reinterpret_cast<const char*>(fn.bitcode.data()), static_cast<std::streamsize>(fn.bitcode.size()));
}
bool psolib_load_fn(const std::string& dir, uint64_t key, MetallibFunction& out) {
    std::ifstream in(psolib_fn_path(dir, key), std::ios::binary);
    PsoLibFnHeader h{};
    if (!in.read(reinterpret_cast<char*>(&h), sizeof(h)) || h.magic != kPsoLibFnMagic) return false;
    out.stage = static_cast<ShaderStage>(h.stage);
    out.name.resize(h.name_len);
    in.read(out.name.data(), h.name_len);
    out.bitcode.assign(std::istreambuf_iterator<char>(in), {});
    return shader_function_key(out) == key;
}

#include "graphics/metal/metal_runtime_msl_check.inl"
#include "graphics/metal/metal_runtime_shaders_again.inl"

int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++g_failed;
}

std::string source_of(int n) {
    return "#include <metal_stdlib>\nusing namespace metal;\n"
           "constant bool wide [[function_constant(0)]];\n"
           "struct Out { float4 position [[position]]; float4 tint [[user(locn0)]]; };\n"
           "vertex Out vs(uint id [[vertex_id]]) { Out o; o.position = float4(float(id) + SCALE); o.tint = float4(" + std::to_string(n) +
           ".0); return o; }\n"
           "vertex Out other(uint id [[vertex_id]]) { Out o; o.position = float4(float(id)); o.tint = float4(1.0); return o; }\n"
           "fragment float4 fs(Out in [[stage_in]]) { return wide ? in.tint * " + std::to_string(n) + ".5 : in.tint; }\n";
}

struct Game {
    msl::MslOptions opts;
    std::vector<MetallibFunction> made;  // in the order the game asked for them
    std::vector<std::string> sources;
};
void run_of_the_game(Game& g, int sources) {
    g.opts.defines = {{"SCALE", "2.0"}};
    for (int n = 0; n < sources; ++n) {
        g.sources.push_back(source_of(n));
        const CheckedSource c = check_source(g.sources.back(), g.opts);
        if (!c.ok) std::printf("   %s\n", c.err.c_str());
        keep_known_library(msl::source_key(g.sources.back(), g.opts), c);
        g.made.push_back(c.functions.at(0));
        MetallibFunction with_value;
        make_specialized_function(c.functions.at(2), {{0, "", 53, {1}}}, with_value);
        g.made.push_back(with_value);
    }
    for (const MetallibFunction& f : g.made) {
        std::vector<uint32_t> words;
        std::string err;
        if (!translate_air_to_spirv(f, words, err, nullptr)) std::printf("   %s: %s\n", f.name.c_str(), err.c_str());
        psolib_write(g_debug_opts.pso_library_dir, f);
        g_recent_functions.made(shader_function_key(f), static_cast<uint32_t>(f.stage));
    }
}
std::vector<std::vector<uint32_t>> all_words(const Game& g, uint64_t& hits) {
    uint64_t before = 0, after = 0, stores = 0;
    get_shader_disk_cache_stats(before, stores);
    std::vector<std::vector<uint32_t>> out;
    for (const MetallibFunction& f : g.made) {
        std::vector<uint32_t> words;
        std::string err;
        translate_air_to_spirv(f, words, err, nullptr);
        out.push_back(std::move(words));
    }
    get_shader_disk_cache_stats(after, stores);
    hits = after - before;
    return out;
}
size_t known(const Game& g) {
    size_t n = 0;
    std::string answer;
    for (const std::string& s : g.sources) n += g_known_sources.find(msl::KnownAnswers::kLibrary, msl::source_key(s, g.opts), answer);
    return n;
}
size_t translated(const Game& g) {
    size_t n = 0;
    for (const MetallibFunction& f : g.made) n += std::filesystem::exists(shader_cache_entry(f.stage, shader_function_key(f)));
    return n;
}

int run(const std::string& root) {
    namespace fs = std::filesystem;
    fs::remove_all(root);
    g_debug_opts.pso_library_dir = root + "/pso_library";
    const auto start = [&](uint64_t compiler) {
        const std::string dir = init_shader_disk_cache(root, "test");
        g_known_sources.open(dir + "/msl_sources.idx", compiler);
        open_recent_functions();
        return dir;
    };
    const auto update = [&](const std::string& dir) { std::ofstream(dir + "/translator.id") << "0123456789abcdef\n"; };
    std::string dir = start(1);
    Game g;
    run_of_the_game(g, 12);
    uint64_t hits = 0;
    const auto first = all_words(g, hits);
    check(hits == 24 && known(g) == 12, "a run: 12 sources, 24 functions");
    translate_recent_shaders(true);
    check(g_stage == 0, "the list begins with the run after it");

    dir = start(1);
    translate_recent_shaders(true);
    check(g_stage == 0 && g_jobs.empty(), "nothing is missing: no work before the start");

    update(dir);
    dir = start(1);
    check(translated(g) == 0 && known(g) == 12, "another translator: the shaders are gone, the sources known");
    translate_recent_shaders(true);
    check(translated(g) == 24 && g_stage == 3 && particles::g_seconds_left == 0 && g_jobs.empty(), "all of them are there before the start");
    check(all_words(g, hits) == first && hits == 24, "with the same words");

    update(dir);
    dir = start(2);
    check(translated(g) == 0 && known(g) == 0, "another compiler for Metal source as well: nothing is known");
    translate_recent_shaders(true);
    check(translated(g) == 24 && known(g) == 12 && all_words(g, hits) == first && hits == 24, "both come back");
    std::string answer;
    std::vector<msl::KnownFunction> functions;
    g_known_sources.find(msl::KnownAnswers::kLibrary, msl::source_key(g.sources[3], g.opts), answer);
    check(msl::decode_functions(answer, functions) && functions.size() == 3 && functions[1].entry.name == "other",
          "a source is known with all its functions, also those nobody made");

    // Damaged, foreign and missing files.
    fs::remove(psolib_fn_path(g_debug_opts.pso_library_dir, shader_function_key(g.made[0])));
    fs::copy_file(psolib_fn_path(g_debug_opts.pso_library_dir, shader_function_key(g.made[2])),
                  psolib_fn_path(g_debug_opts.pso_library_dir, shader_function_key(g.made[4])), fs::copy_options::overwrite_existing);
    update(dir);
    dir = start(2);
    translate_recent_shaders(true);
    check(translated(g) == 22, "a function whose file is gone or another's is left to the game");
    psolib_write(g_debug_opts.pso_library_dir, g.made[0]);
    psolib_write(g_debug_opts.pso_library_dir, g.made[4]);

    // The time is up after a few of them.
    update(dir);
    dir = start(2);
    g_tick = 2'000'000'000;
    translate_recent_shaders(true);
    g_tick = 0;
    const size_t before = translated(g), left = g_jobs.size();
    std::printf("   %zu before the start, %zu left\n", before, left);
    check(before > 0 && before < 24 && before + left == 24, "after 30 s the game starts, the rest is queued");
    for (auto& job : g_jobs) job();
    g_jobs.clear();
    check(translated(g) == 24 && all_words(g, hits) == first, "and translated while it runs");

    update(dir);
    dir = start(2);
    g_tick = 2'000'000'000;
    translate_recent_shaders(false);
    g_tick = 0;
    check(translated(g) == 24 && g_jobs.empty(), "without a game after it there is no limit");

    // The player skips it at once.
    update(dir);
    dir = start(2);
    g_skip_compiling = true;
    translate_recent_shaders(true);
    g_skip_compiling = false;
    check(translated(g) == 0 && g_jobs.size() == 24, "skipped: all of it is queued");
    g_jobs.clear();

    // An app that kept no list: the library's files, the newest first.
    fs::remove(g_debug_opts.pso_library_dir + "/recent.idx");
    for (size_t i = 0; i < g.made.size(); ++i) {
        fs::last_write_time(psolib_fn_path(g_debug_opts.pso_library_dir, shader_function_key(g.made[i])),
                            fs::file_time_type::clock::now() - std::chrono::hours(i + 1));
    }
    dir = start(2);
    const auto listed = g_recent_functions.earlier();
    check(listed.size() == 24 && listed[0].key == shader_function_key(g.made[0]) && listed[23].key == shader_function_key(g.made[23]),
          "without a list: what the library has, the newest first");
    translate_recent_shaders(true);
    check(translated(g) == 24, "is translated as well");
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
}  // namespace
}  // namespace machlator::gfx::metal

int main(int argc, char** argv) { return argc < 2 ? 2 : machlator::gfx::metal::run(argv[1]); }
