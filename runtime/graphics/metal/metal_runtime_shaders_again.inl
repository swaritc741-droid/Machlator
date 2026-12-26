// The shaders of the last runs, translated again before the game asks for them. Included by metal_runtime_pso_library.inl
// before warm_up_pipelines_impl.
//
// The SPIR-V cache starts empty after an update that changed the translator, and has no modules of the right kind after a
// change of driver. The recorded pipelines bring back their own shaders (build_warm_states), and those are a part: a game that
// hands over its shaders as Metal source had 393 pipelines recorded and 3478 functions, and compiled the rest while it drew,
// 98 s in a run (0.5.96, log 010618). What it made in its last runs is listed (metal_runtime_recent_functions.hpp), and the
// functions are in the PSO library, sources and all.
//
// Nothing is served from that library: a function goes through the translator of today, as if the game had just made it.

// A start with a game waits no longer for them; the rest is translated while the game runs.
constexpr int64_t kShadersAgainWaitNs = 30'000'000'000;

// The functions of the library's files, the newest first: for a list that has just been made, by an app that kept none.
std::vector<RecentFunction> functions_by_age(const std::string& dir) {
    struct File {
        std::filesystem::file_time_type at;
        uint64_t key;
    };
    std::vector<File> files;
    std::error_code ec;
    for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
        const std::string n = ent.path().filename().string();
        if (n.size() != 23 || n.rfind("fn_", 0) != 0 || !n.ends_with(".bin")) continue;
        std::error_code at_ec;
        const auto at = ent.last_write_time(at_ec);
        if (!at_ec) files.push_back({at, std::strtoull(n.c_str() + 3, nullptr, 16)});
    }
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.at != b.at ? a.at > b.at : a.key < b.key; });
    if (files.size() > RecentFunctions::kMost) files.resize(RecentFunctions::kMost);
    std::vector<RecentFunction> out;
    for (const File& file : files) {
        FILE* f = std::fopen(psolib_fn_path(dir, file.key).c_str(), "rb");
        if (!f) continue;
        PsoLibFnHeader h{};
        // One linked of several has these as files of their own.
        if (std::fread(&h, sizeof(h), 1, f) == 1 && h.magic == kPsoLibFnMagic && h.version == kPsoLibFnVersion) {
            out.push_back({file.key, h.stage});
        }
        std::fclose(f);
    }
    return out;
}

void open_recent_functions() {
    const std::string& dir = g_debug_opts.pso_library_dir;
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    bool fresh = false;
    if (!g_recent_functions.open(dir + "/recent.idx", &fresh)) {
        MLR_LOGW(kTag, "Shaders of the last runs: %s/recent.idx cannot be opened (%s): after an update they are translated as the "
                 "game asks for them", dir.c_str(), std::strerror(errno));
        return;
    }
    if (fresh) g_recent_functions.start_with(functions_by_age(dir));
}

bool is_translated(const RecentFunction& f) {
    return ::access(shader_cache_entry(static_cast<ShaderStage>(f.stage), f.key).c_str(), F_OK) == 0;
}

// A function that was begun here and left no shader (the translator refuses it, throws or takes the process with it, or the
// storage is full) is the game's to ask for from then on: it cost every start its time, or the start itself. The mark lies in
// the shader cache, which another translator empties, so that one tries it again.
std::string tried_mark(const RecentFunction& f) {
    return shader_cache_entry(static_cast<ShaderStage>(f.stage), f.key) + ".tried";
}
bool nothing_to_do(const RecentFunction& f) { return is_translated(f) || ::access(tried_mark(f).c_str(), F_OK) == 0; }

// What the game's newLibraryWithSource: asks first: is the source of this function known (g_known_sources)? What the check
// compiles of it is this function, and serves its translation (msl::keep_checked_function).
void learn_source_of(const MetallibFunction& fn) {
    MetallibFunction inner;
    const bool specialized = split_specialized_function(fn, nullptr, &inner);
    std::string source, entry;
    msl::MslOptions opts;
    if (!msl::unpack_msl_function(specialized ? inner : fn, source, entry, opts)) return;
    const msl::ContentKey key = msl::source_key(source, opts);
    if (std::string answer; g_known_sources.find(msl::KnownAnswers::kLibrary, key, answer)) return;
    {
        static std::mutex s_mtx;
        static std::unordered_set<uint64_t> s_asked;  // by one of its functions, once
        std::lock_guard lock(s_mtx);
        if (!s_asked.insert(key.a ^ key.b).second) return;
    }
    const CheckedSource checked = check_source(source, opts, &entry);
    if (checked.ok) keep_known_library(key, checked);
}

// False = it cannot be translated, or is not in the library any more.
bool translate_again(const RecentFunction& f) {
    bool ok = false;
    const std::string mark = tried_mark(f);
    if (FILE* m = std::fopen(mark.c_str(), "w")) std::fclose(m);
    msl::on_compile_stack([&f, &ok] {
        try {
            MetallibFunction fn;
            if (!psolib_load_fn(g_debug_opts.pso_library_dir, f.key, fn) || static_cast<uint32_t>(fn.stage) != f.stage) return;
            learn_source_of(fn);
            std::vector<uint32_t> spirv;
            std::string err;
            ok = translate_air_to_spirv(fn, spirv, err, nullptr);
        } catch (const std::exception& e) {
            MLR_LOGW(kTag, "Shaders of the last runs: function %016llx: %s", static_cast<unsigned long long>(f.key), e.what());
        }
    });
    if (is_translated(f)) std::remove(mark.c_str());
    return ok;
}

// What the start has left, one at a time while the game runs. The last job ends it.
struct ShadersLeft {
    const int64_t t0 = steady_now_ns();
    uint32_t made = 0, failed = 0, asked_for = 0;
    size_t left = 0;

    void translate(const RecentFunction& f) {
        --left;
        if (is_translated(f)) ++asked_for;
        else ++(translate_again(f) ? made : failed);
    }
    ~ShadersLeft() {
        MLR_LOGI(kTag, "Shaders of the last runs the start had left: %u translated while the game ran, %u the game had asked for before, "
                 "%u failed, %zu not begun; %.0f s", made, asked_for, failed, left, static_cast<double>(steady_now_ns() - t0) * 1e-9);
    }
};

void translate_recent_shaders(bool game_follows) {
    if (game_follows && only_drawn()) return;
    if (shader_audit_enabled() || shader_cache_entry(ShaderStage::Vertex, 1).empty()) return;
    std::vector<RecentFunction> todo = g_recent_functions.earlier();
    const size_t listed = todo.size();
    std::erase_if(todo, &nothing_to_do);
    if (todo.empty()) return;
    const int64_t t0 = steady_now_ns();
    MLR_LOGI(kTag, "Shaders of the last runs: %zu of %zu are not in the shader cache: translated before the start%s", todo.size(), listed,
             game_follows ? ", for 30 s at most" : "");
    const auto total = static_cast<uint32_t>(todo.size());
    std::atomic<uint32_t> done{0}, failed{0};
    std::vector<uint8_t> gone(todo.size(), 0);
    const auto progress = [&] {
        if (game_follows) {
            const int64_t left = kShadersAgainWaitNs - (steady_now_ns() - t0);
            particles::g_seconds_left = static_cast<uint32_t>(std::max<int64_t>(1, left / 1'000'000'000));
        }
        set_startup_stage(StartupStage::WarmupShaders, done.load(), total);
    };
    progress();
    parallel_for(todo.size(), [&](size_t i) {
        gone[i] = 1;
        if (!translate_again(todo[i])) failed.fetch_add(1);
        done.fetch_add(1);
        progress();
    }, [&] { return game_follows && steady_now_ns() - t0 >= kShadersAgainWaitNs; });
    particles::g_seconds_left = 0;
    set_startup_stage(StartupStage::LoadingGame);
    std::vector<RecentFunction> left;
    for (size_t i = 0; i < todo.size(); ++i) {
        if (!gone[i]) left.push_back(todo[i]);
    }
    MLR_LOGI(kTag, "Shaders of the last runs: %u of %u gone through in %.1f s, %u failed%s", done.load(), total,
             static_cast<double>(steady_now_ns() - t0) * 1e-9, failed.load(),
             left.empty() ? "" : game_follows ? "; the others are translated while the game runs" : "; cut short by the player");
    compile_gov::log_summary("the shaders of the last runs");
    if (left.empty() || !game_follows) return;
    const auto work = std::make_shared<ShadersLeft>();
    work->left = left.size();
    for (const RecentFunction& f : left) bg_submit(nullptr, BgRank::kRest, [work, f] { work->translate(f); });
}
