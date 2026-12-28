// metal_runtime.cpp, part: Loops of pixel shaders that end whatever their count says (metal_runtime_loop_guard.hpp), and the
// report of the pixels that came to the limit. On where a game's profile asks for it (end_long_loops: Assassin's Creed
// Shadows) with Qualcomm's own driver; MACHLATOR_LOOP_GUARD=1 (the launcher's runtime switches) turns it on for any game and
// driver, 0 turns it off. Decided once, before the first shader: a profile asks in prepare(), for the pipelines of earlier
// runs are built before the game's own code is there.
//
// With the draw trail on, a draw the GPU stopped in is seen as soon as its command buffer is done: the kernel throws the
// submission away and goes on, and gives the device up only at the second such stop within two seconds. What the shader is to
// be kept from lies in memory, so it does nothing at all from the next frame on, and after those two seconds one thing after
// the other is tried (metal_runtime_loop_search.hpp). What was found is kept in a file next to the pipelines, for the next run.
//
// Up to 0.6.36 none of that reached the GPU after the first run: the function index (metal_runtime_shader_pipeline_desc.inl)
// names a shader to the driver as it was in the run before, and the driver took its old pipelines, without a limit.
namespace loops {

// loop_guard::kWords numbers a shader, behind the zeros of g_null_buf, whose address every shader has.
constexpr uint32_t kSlots = 1024;
constexpr uint32_t kSlotBytes = loop_guard::kWords * 4;
constexpr VkDeviceSize kRecordBytes = VkDeviceSize{kSlots} * kSlotBytes;
constexpr uint32_t kRecordsAt = static_cast<uint32_t>(kNullBufBytes);
// In the names of the files that speak of shaders as the driver has them. Another one with every change of what is built in.
constexpr const char* kForm = "loops3";

std::atomic<bool> g_asked{false};
std::mutex g_mtx;
std::unordered_set<std::string> g_suspects;  // guarded by g_mtx; "fs:<12 hex>", built so that their reads can be told apart

struct Shader {
    uint32_t loops = 0, reads = 0;
    uint64_t words_key = 0;  // known by its name only (the function index): where its words are
    bool looked_at = false;  // `loops` is right
    bool searched = false;
    loop_guard::Search search;
    int64_t held_until = 0;  // not searched, but in the pass of one
};
std::unordered_map<std::string, Shader> g_shaders;  // guarded by g_mtx
uint32_t g_told[kSlots][3] = {};                    // guarded by g_mtx
uint32_t g_stops = 0;                               // guarded by g_mtx; draws the GPU stopped in and went on after
int64_t g_stopped_ns = 0;                           // guarded by g_mtx
int64_t g_ticked_ns = 0;                            // guarded by g_mtx
int g_faults = 0;                                   // guarded by g_mtx; the kernel's count at the last stop
std::atomic<bool> g_any{false}, g_searching{false};

uint32_t* words_of(uint32_t slot) {
    return reinterpret_cast<uint32_t*>(static_cast<char*>(g_null_buf.mapped) + (g_null_bda - g_null_buf.device_address) + kRecordsAt) +
           slot * loop_guard::kWords;
}

uint64_t hash_of(const void* data, size_t bytes) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < bytes; ++i) hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 0x100000001b3ULL;
    return hash;
}
// By the name, so that a shader made from the driver's cache alone has the same one.
uint32_t slot_of(std::string_view name) { return static_cast<uint32_t>(hash_of(name.data(), name.size()) >> 32) % kSlots; }

void write_setting(uint32_t slot, const loop_guard::Setting& s) {
    uint32_t* const at = words_of(slot);
    __atomic_store_n(&at[4], s.reads, __ATOMIC_RELAXED);
    __atomic_store_n(&at[5], s.skip, __ATOMIC_RELAXED);
    __atomic_store_n(&at[2], s.limit, __ATOMIC_RELEASE);
}

bool on() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_LOOP_GUARD");
        const bool asked = g_asked.load(std::memory_order_acquire);
        const bool on = v && *v ? *v != '0' : asked && g_vk->gpu().qualcomm_driver();
        if (on || asked) {
            MLR_LOGI(kTag, "Loops of pixel shaders: %s", on ? "each ends after 1024 turns, whatever its count says, and is named if one does"
                                                            : "as they are (not Qualcomm's own driver, or switched off)");
        }
        static_assert(loop_guard::kMostTurns == 1024);
        return on;
    }();
    return s_on;
}

std::string found_path() {
    const std::string& cache = g_debug_opts.pipeline_cache_path;
    return cache.empty() ? std::string() : std::filesystem::path(cache).replace_extension(std::string(".") + kForm + ".found.txt").string();
}

// Once, before the first shader of the game: what earlier runs found.
void open() {
    if (!on()) return;
    std::lock_guard lock(g_mtx);
    if (FILE* f = std::fopen(found_path().c_str(), "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), f)) {
            const char* const gap = std::strchr(line, ' ');
            loop_guard::Search s;
            if (!gap || std::strncmp(line, "fs:", 3) != 0 || !s.read(gap + 1)) continue;
            const std::string name(line, static_cast<size_t>(gap - line));
            g_suspects.insert(name);
            Shader& x = g_shaders[name];
            x.searched = true;
            x.search = s;
            if (!s.found()) g_searching.store(true, std::memory_order_release);
            MLR_LOGI(kTag, "Loops: %s, from the last run: %s", name.c_str(), s.says().c_str());
        }
        std::fclose(f);
    }
    if (!g_null_buf.mapped) return;  // memory_ready writes them
    for (const auto& [name, x] : g_shaders) {
        if (x.searched) write_setting(slot_of(name), x.search.now());
    }
}

void keep_locked() {
    const std::string path = found_path();
    if (path.empty()) return;
    FILE* f = std::fopen((path + ".new").c_str(), "w");
    if (!f) return;
    for (const auto& [name, x] : g_shaders) {
        if (x.searched) std::fprintf(f, "%s %s\n", name.c_str(), x.search.text().c_str());
    }
    std::fclose(f);
    std::rename((path + ".new").c_str(), path.c_str());
}

// g_null_buf is there and zero: no shader has been made yet.
void memory_ready() {
    for (uint32_t slot = 0; slot < kSlots; ++slot) write_setting(slot, {});
    std::lock_guard lock(g_mtx);
    for (const auto& [name, x] : g_shaders) {
        if (x.searched) write_setting(slot_of(name), x.search.now());
    }
}

bool suspect(const std::string& name) {
    std::lock_guard lock(g_mtx);
    return g_suspects.count(name) != 0;
}
// A function the game asks for: is it one the function index must not answer for? Its name to the driver may be from a run in
// which it was no suspect yet.
bool made_anew(const MetallibFunction& f) {
    return f.stage == ShaderStage::Fragment && on() && suspect("fs:" + shader_hash_hex(f, 6));
}
// One the function index did answer for.
void known(const MlrMTLFunction* fn, uint64_t words_key) {
    if (fn->meta.stage != ShaderStage::Fragment || !on()) return;
    std::lock_guard lock(g_mtx);
    Shader& x = g_shaders[trace_fn_tag(fn)];
    if (!x.looked_at) x.words_key = words_key;
}

// The words the driver is to get; the shader cache keeps the translator's.
void guard(std::vector<uint32_t>& words, const MlrMTLFunction* fn) {
    std::string name = fn ? trace_fn_tag(fn) : std::string();
    const bool searched = !name.empty() && suspect(name);
    const uint32_t slot = name.empty() ? static_cast<uint32_t>(hash_of(words.data(), words.size() * 4) >> 32) % kSlots : slot_of(name);
    const loop_guard::Guarded g = loop_guard::end_loops(words, loop_guard::kMostTurns, g_null_bda ? kRecordsAt + slot * kSlotBytes : 0, searched);
    if (g.loops == 0 && !g.records) return;
    static std::atomic<uint64_t> s_n{0}, s_left{0};
    if (name.empty()) name = "a shader without a name";
    if (g.guarded != g.loops && s_left.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI(kTag, "Loops: %s has %u, %u of them end at the limit", name.c_str(), g.loops, g.guarded);
    }
    const uint64_t nth = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((nth & (nth - 1)) == 0) {
        MLR_LOGI(kTag, "Loops: pixel shader #%llu with loops, %s: %u of %u end at the limit", static_cast<unsigned long long>(nth),
                 name.c_str(), g.guarded, g.loops);
    }
    if (!g.records) return;
    std::lock_guard lock(g_mtx);
    Shader& x = g_shaders[name];
    x.loops = g.loops;
    x.looked_at = true;
    if (searched && x.reads != g.reads) {
        x.reads = g.reads;
        x.search.set_reads(g.reads);
        if (x.searched) write_setting(slot, x.search.now());
        MLR_LOGI(kTag, "Loops: %s is watched closely: %u loops, %u numbers of textures and samplers", name.c_str(), g.loops, g.reads);
    }
    g_any.store(true, std::memory_order_release);
}

std::string_view fragment_of(std::string_view draw) {
    const size_t at = draw.find("+fs:");
    return at == std::string_view::npos ? std::string_view{} : draw.substr(at + 1, draw.find(' ', at) - at - 1);
}

// A shader that is known by its name alone: are there loops with a limit in what the driver has of it?
void look_at(Shader& x) {
    if (x.looked_at || x.words_key == 0) return;
    x.looked_at = true;
    std::vector<uint32_t> words;
    if (!read_cached_spirv(shader_cache_entry(ShaderStage::Fragment, x.words_key), words)) return;
    const loop_guard::Guarded g = loop_guard::end_loops(words, loop_guard::kMostTurns, kRecordsAt);
    x.loops = g.records ? g.loops : 0;
}

// Shaders with an end to it: one at a time is tried, the others that the GPU stopped in do nothing until it is their turn.
void step_locked(int64_t now) {
    const int64_t dt = g_ticked_ns != 0 ? now - g_ticked_ns : 0;
    g_ticked_ns = now;
    bool busy = false, changed = false, held = false;
    const auto one = [&](const std::string& name, Shader& x, bool turn) {
        uint32_t* const at = words_of(slot_of(name));
        // A load and a store, no exchange: uncached GPU memory may have no atomics (core/uncached_memory.hpp).
        const bool wrote = __atomic_load_n(&at[6], __ATOMIC_RELAXED) != 0;
        if (wrote) __atomic_store_n(&at[6], 0u, __ATOMIC_RELAXED);
        const bool ran = x.reads == 0 || wrote;  // 0: it cannot tell
        const auto was = x.search.trial();
        const bool was_found = x.search.found();
        if (!x.search.tick(now, dt, ran, turn)) return;
        write_setting(slot_of(name), x.search.now());
        if (x.search.trial() == was && x.search.found() == was_found) return;  // only let go again
        changed = true;
        MLR_LOGW(kTag, "Loops: %s ran for %.0f s without a stop: %s", name.c_str(), static_cast<double>(loop_guard::Search::kTrialNs) / 1e9,
                 x.search.says().c_str());
    };
    for (auto& [name, x] : g_shaders) {
        if (x.held_until != 0 && now >= x.held_until) {
            x.held_until = 0;
            if (!x.searched) write_setting(slot_of(name), {});
        }
        held |= x.held_until != 0;
        if (!x.searched) continue;
        const bool turn = !x.search.found() && !busy;
        busy |= turn;
        one(name, x, turn);
        held |= x.search.held();
    }
    if (changed) keep_locked();
    if (!busy && !held) g_searching.store(false, std::memory_order_release);
}

// Completion thread, after every command buffer.
void tick() {
    if (__builtin_expect(!g_searching.load(std::memory_order_acquire), 1)) return;
    const int64_t now = mono_now_ns();
    std::lock_guard lock(g_mtx);
    if (now - g_ticked_ns >= 20'000'000 && g_null_buf.mapped) step_locked(now);
}

// Completion thread: command buffer `submit` is done, says its fence. Did the GPU come through all of its draws?
void after(uint32_t trail_id, uint64_t submit) {
    if (__builtin_expect(!trail::g_on || trail_id == 0, 1)) return;
    const trail::Stopped s = trail::where_it_stopped(trail_id);
    if (!s.yes) return;
    // The kernel's count has the last word: a number that is only late would look the same.
#ifdef __ANDROID__
    const int faults = vk::kgsl_faults_counted();
#else
    const int faults = -1;
#endif
    std::lock_guard lock(g_mtx);
    if (faults >= 0 && faults <= g_faults) {
        if (log_first_time("loops: late mark")) {
            MLR_LOGW(kTag, "A draw of command buffer #%llu is not marked as finished, yet the kernel counted no new fault (%d so far): left "
                     "alone (logged once): %s", static_cast<unsigned long long>(submit), faults, s.draw.c_str());
        }
        return;
    }
    g_faults = faults;
    const uint32_t nth = ++g_stops;
    g_stopped_ns = mono_now_ns();
    if (nth <= 32) {
        MLR_LOGE(kTag, "The GPU stopped in a draw of command buffer #%llu, frame %llu, and went on without the rest of it (stop %u of "
                 "this run, %d faults counted by the kernel; the fourth within two seconds loses the device): %s",
                 static_cast<unsigned long long>(submit), static_cast<unsigned long long>(s.frame), nth, faults, s.draw.c_str());
    }
    if (!g_null_buf.mapped) return;
    const std::string own(fragment_of(s.draw));
    const auto it = g_shaders.find(own);
    if (it != g_shaders.end()) look_at(it->second);
    const int64_t now = g_stopped_ns;
    // First of all nothing more of any shader that may be next: a second stop now is the end.
    for (auto& [name, x] : g_shaders) {
        if (name == own) continue;
        const bool near = std::any_of(s.beside.begin(), s.beside.end(), [&](const std::string& d) { return fragment_of(d) == name; });
        if (x.searched) x.search.hold(now);
        else if (near || g_suspects.count(name)) x.held_until = now + loop_guard::Search::kHoldNs;
        else continue;
        write_setting(slot_of(name), {.limit = loop_guard::kLeaveAtOnce});
    }
    g_searching.store(true, std::memory_order_release);
    if (it == g_shaders.end() || (it->second.loops == 0 && it->second.reads == 0)) {
        MLR_LOGW(kTag, "Loops: %s has none with a limit: what it stopped in is something else", own.empty() ? "that draw's shader" : own.c_str());
        return;
    }
    Shader& x = it->second;
    x.searched = true;
    x.held_until = 0;
    g_suspects.insert(own);  // the next run builds it so that its reads can be told apart
    const bool idle = x.search.held() || x.search.trial().limit == loop_guard::kLeaveAtOnce;
    x.search.set_reads(x.reads);
    x.search.stopped(now);
    write_setting(slot_of(own), x.search.now());
    if (idle) {
        MLR_LOGE(kTag, "Loops: %s did nothing any more, and the GPU stopped there all the same: it is not the pixel shader", own.c_str());
        return;
    }
    MLR_LOGE(kTag, "Loops: %s draws nothing for %.1f s now. Then: %s", own.c_str(), static_cast<double>(loop_guard::Search::kHoldNs) / 1e9,
             x.search.says().c_str());
    keep_locked();
}

// Every ten seconds, and when the GPU is lost.
void report() {
    if (!g_any.load(std::memory_order_acquire) || !g_null_buf.mapped) return;
    std::lock_guard lock(g_mtx);
    uint32_t lines = 0;
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        const volatile uint32_t* at = words_of(slot);
        const uint32_t own = at[0], beside = at[1], limit = at[2], most = at[3];
        if ((own == g_told[slot][0] && beside == g_told[slot][1] && most <= g_told[slot][2]) || lines >= 12) continue;
        std::string who;
        for (const auto& [name, x] : g_shaders) {
            if (slot_of(name) == slot && x.loops != 0) who += (who.empty() ? "" : " or ") + name + " (" + std::to_string(x.loops) + " loops)";
        }
        MLR_LOGW(kTag, "Loops: %s: %u pixels stopped at the limit (%u turns), %u more had a neighbour that was; the most turns of a pixel so "
                 "far: %u", who.empty() ? "a shader" : who.c_str(), own - g_told[slot][0], limit, beside - g_told[slot][1], most);
        g_told[slot][0] = own;
        g_told[slot][1] = beside;
        g_told[slot][2] = most;
        ++lines;
    }
    if (g_stops == 0) return;
    MLR_LOGW(kTag, "Loops: the GPU stopped %u times in a draw and went on, the last time %.0f s ago", g_stops,
             static_cast<double>(mono_now_ns() - g_stopped_ns) / 1e9);
    for (const auto& [name, x] : g_shaders) {
        if (x.searched) MLR_LOGW(kTag, "Loops:   %s: %s%s", name.c_str(), x.search.says().c_str(), x.search.held() ? " (held back now)" : "");
    }
}

}  // namespace loops
