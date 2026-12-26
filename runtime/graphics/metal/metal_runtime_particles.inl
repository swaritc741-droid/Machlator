// The particle kernels of Unreal Engine, RE Engine and Path of Exile 2, built before the game dispatches them: which and why,
// metal_runtime_particles.hpp.
// Included by metal_runtime_pso_library.inl before create_compute_pipeline, which looks into the file of built pipelines.
//
// From the .metallib files in the game's bundle (Unreal Engine) and from the PSO library (the others), those that are not
// built yet:
//   * before the game starts, on all the compile threads and with a count on the start screen, those the game would stand
//     still for: what many effects share, and what it has made a function of before. After kMaxWaitNs it starts all the same,
//     after kMaxWaitUnsureNs if what is left will most likely not be needed (use_is_unsure), and when the player says so;
//   * while it runs, on one thread at the lowest priority and only while nothing the game waits for is being built, the
//     simulations it has never made: the first dispatches of one that is not there are left out (simulation_may_wait).
//     Where they cannot be, the start waits for these too;
//   * not at all, the simulations of a game that brings more than kMaxKernels. Lies of P has 11050, makes a function of
//     nearly all of them when it loads, and has dispatched 72 after five runs: each start waited three minutes for 3000
//     more (0.5.10, 0.5.11). Having been made says nothing there; what was dispatched is in the driver's cache already.

VkPipeline create_compute_pipeline(MlrMTLFunction* fn, uint32_t x, uint32_t y, uint32_t z,
                                   const uint32_t* stage_in = nullptr, VkPipelineCache into = VK_NULL_HANDLE,
                                   bool* not_cached = nullptr, const uint32_t* threadgroup_words = nullptr,
                                   bool grid_free = false);

namespace particles {

constexpr size_t kMaxInGame = 500;                      // of those, once the game runs: they wait in memory, 20 KiB each
constexpr size_t kMaxInGameBytes = 12u << 20;           // or 50 KiB, of Apple's shader converter
constexpr uint64_t kMaxPackBytes = 400ull << 20;        // about 100 KiB each
constexpr uint64_t kMinFreeBytes = 2ull << 30;          // the disk has to have that much left
// Processor time for one kernel after which its build counts as one that does not end. On Adreno the longest known takes
// 1 - 2 s. Arm's compiler and PanVK need 10 - 32 s for the same ones (Mali-G68, RE Village): with 10 s for all, the first of
// them ended the building of the other 810.
int64_t endless_ns() {
    return vk::vendor_of(device::gpu_vendor_id()) == vk::GpuVendor::kQualcomm ? 10'000'000'000 : 180'000'000'000;
}
constexpr size_t kMinCacheData = 256;                   // less is a cache without a pipeline in it (its header is 32)

PipelinePack g_pack;
std::atomic<uint64_t> g_used{0}, g_used_ns{0}, g_missed{0};  // pipelines a dispatch had from the file / did not find in it

// What a kernel is known by in the file of built pipelines: the function as it lies in the game's shader file. Unreal
// Engine asks for every function with constant values (tessellationEnabled, vertex_shader_output_size_fc), also for those
// that read none, and such a function has bytes, and a key in the PSO library, of its own. 0.3.82 and 0.3.84 looked for
// that key here, so the game found none of what was built (Oceanhorn 3). Should the values matter to a kernel, the
// pipeline in the file is of another shader, and the driver does not give it out (from_pack).
uint64_t key_of(const MetallibFunction& f) {
    MetallibFunction plain;
    return psolib_fn_key_of(split_specialized_function(f, nullptr, &plain) ? plain : f);
}

// What the game's function `fn` is, told from `f` while its bytes are there.
void recognise(MlrMTLFunction* fn, const MetallibFunction& f) {
    if (f.stage == ShaderStage::Vertex) fn->kind = vertex_kind(fn->spirv);
    if (f.stage != ShaderStage::Compute) return;
    fn->kind = kernel_kind(f.name, f.bitcode.data(), f.bitcode.size());
    if (fn->kind != KernelKind::None) fn->pack_key = key_of(f);
}

// For the log of a dispatch that waited: "; arguments: ..." of a large kernel of no known kind, read from its AIR.
std::string arguments_of(const MlrMTLFunction* fn) {
    MetallibFunction air;
    if (fn->kind != KernelKind::None || fn->spirv_words < 3000 || !fn->lib_key ||
        !psolib_load_fn(g_debug_opts.pso_library_dir, fn->lib_key, air)) {
        return {};
    }
    const std::string text = argument_text(air.bitcode.data(), air.bitcode.size(), 240);
    return text.empty() ? text : "; arguments: " + text;
}

// With performance diagnostics on: the AIR of a large kernel a dispatch had to wait for goes to the folder of the shader dumps,
// 12 a run. Only its code tells whether the game could go on without it.
void dump_waited(const MlrMTLFunction* fn) {
    if (!g_perf_diag || fn->spirv_words < 3000 || !fn->lib_key || may_be_left_out(fn->kind)) return;
    static std::atomic<uint32_t> s_n{0};
    MetallibFunction air;
    if (s_n.load(std::memory_order_relaxed) >= 12 || !psolib_load_fn(g_debug_opts.pso_library_dir, fn->lib_key, air)) return;
    if (s_n.fetch_add(1, std::memory_order_relaxed) >= 12) return;
    {
        std::lock_guard lock(g_dump_mtx);
        if (!ensure_dump_dir_locked()) return;
    }
    char key[24];
    std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(fn->lib_key));
    const std::string path = g_debug_opts.dump_dir + "/waited_cs_" + key + ".air.bc";
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(air.bitcode.data(), 1, air.bitcode.size(), f);
        std::fclose(f);
        MLR_LOGI(kTag, "Shader dump (a dispatch waited for it): %s", path.c_str());
    }
}

// For the log, after the kind of a kernel a dispatch had to wait for.
const char* where_it_was(const MlrMTLFunction* fn) {
    return !fn->pack_key ? "" : g_pack.settled(fn->pack_key) ? " (built ahead, but not this way)" : " (not built ahead)";
}

// A dispatch had its pipeline from the driver's own files: counted, when it was built here.
void note_kept(const MlrMTLFunction* fn, PipelinePack::Size size) {
    if (fn->pack_key && g_pack.kept(fn->pack_key, size)) g_used.fetch_add(1, std::memory_order_relaxed);
}

// --- The file, for create_compute_pipeline ---
VkPipelineCache make_cache(const std::vector<uint8_t>& data) {
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    VkPipelineCache cache = VK_NULL_HANDLE;
    return vkCreatePipelineCache(g_vk->device(), &ci, nullptr, &cache) == VK_SUCCESS ? cache : VK_NULL_HANDLE;
}

// The pipeline `made` describes, when an earlier build left it in the file and the driver still knows it by that.
VkPipeline from_pack(const VkComputePipelineCreateInfo& made, uint64_t fn, PipelinePack::Size size) {
    if (!fn || !g_pack.has(fn, size)) return VK_NULL_HANDLE;
    const int64_t t0 = steady_now_ns();
    const std::vector<uint8_t> data = g_pack.read(fn, size);
    const VkPipelineCache cache = data.empty() ? VK_NULL_HANDLE : make_cache(data);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (cache != VK_NULL_HANDLE) {
        VkComputePipelineCreateInfo ci = made;
        ci.flags &= ~static_cast<VkPipelineCreateFlags>(VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR);  // Mesa then reads no cache
        if (g_vk->supports_cache_control()) ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        if (vkCreateComputePipelines(g_vk->device(), cache, 1, &ci, nullptr, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
        vkDestroyPipelineCache(g_vk->device(), cache, nullptr);
    }
    g_used_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
    if (pipe != VK_NULL_HANDLE) {
        g_used.fetch_add(1, std::memory_order_relaxed);
    } else if (g_missed.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGW(kTag, "Particle kernels: the pipeline built ahead for %016llx (%ux%ux%u) is not one the driver knows again "
                 "(%zu bytes read)", static_cast<unsigned long long>(fn), size.x, size.y, size.z, data.size());
    }
    return pipe;
}

// --- Finding the kernels ---
struct Kernel {
    uint64_t key = 0;
    KernelKind kind = KernelKind::None;
    MetallibFunction meta;  // without AIR: it is read from the PSO library when its turn comes
    uint32_t bytes = 0;     // of that AIR there
};

struct Work {
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<Kernel> kernels;
    std::vector<uint64_t> files;  // whose kernels these are
    size_t next = 0;
    size_t first = 0;             // the start waits for that many of them, the others are for later
    uint32_t done = 0, threads = 0;
    uint32_t building = 0;        // of the threads, those inside the driver: the others rest or wait for a slot
    bool ended = false;           // the summary is in the log
    bool in_game = false;         // the game starts: one thread goes on
    bool stop = false;            // nobody does
    bool all_listed = true;       // kMaxKernels left none out
    uint32_t assumed = 0;         // group size of a kernel that does not tell its own; 0 = not known yet
    uint32_t states = 0;          // compute states the PSO library had
    int64_t t0 = 0;
    std::atomic<uint32_t> built{0}, failed{0}, no_size{0};
    std::atomic<uint64_t> build_ns{0};
    std::atomic<bool> checked{false};
    std::atomic<bool> no_use{false};  // the driver gives nothing back that could be used later
};
std::mutex g_work_mtx;
std::shared_ptr<Work> g_work;  // guarded by g_work_mtx
std::atomic<uint32_t> g_seconds_left{0};  // startup_seconds_left()

// --- A build that does not end ---
// The last resort. A thread inside the driver's compiler cannot be stopped, so all that can be done about a kernel whose
// build goes on and on is to know it by the next start: it is noted in the file, its AIR goes to the folder of the shader
// dumps, and from then on its dispatches are left out (compute_variant). The ones this was made for, 20 of RoboCop's 643
// simulations in 0.5.1, are small since the translator no longer decodes every format at each of their 650 buffer reads
// (is_rw_texbuf_read): Turnip's register spilling keeps 8 bytes per block and value, 2.8 GB for each of them.
struct Watched {
    uint64_t key;
    MlrMTLFunction* fn;
    const MetallibFunction* air;  // null: the PSO library has it
    const char* where;
    clockid_t clock;  // of the thread that builds it
    int64_t cpu0;
    bool told;
};
struct WatchList {
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<Watched*> list;
    bool running = false;
};
WatchList& watch_list() {
    static WatchList* l = new WatchList;  // never destroyed: its thread outlives exit()
    return *l;
}
int64_t clock_ns(clockid_t c) {
    struct timespec t{};
    return clock_gettime(c, &t) == 0 ? t.tv_sec * 1'000'000'000LL + t.tv_nsec : 0;
}

void tell_endless(const Watched& w) {
    g_pack.set_endless(w.key, true);
    MetallibFunction loaded;
    const MetallibFunction* air = w.air;
    if (!air && w.fn->lib_key && psolib_load_fn(g_debug_opts.pso_library_dir, w.fn->lib_key, loaded)) air = &loaded;
    std::string file;
    bool dir = false;
    {
        std::lock_guard lock(g_dump_mtx);
        dir = ensure_dump_dir_locked();
    }
    if (air && !air->bitcode.empty() && dir) {
        char key[24];
        std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(w.key));
        const std::string path = g_debug_opts.dump_dir + "/endless_cs_" + key + ".air.bc";
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            const bool all = std::fwrite(air->bitcode.data(), 1, air->bitcode.size(), f) == air->bitcode.size();
            if (std::fclose(f) == 0 && all) file = path;
        }
    }
    unsigned long long total = 0, resident = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%llu %llu", &total, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    MLR_LOGE(kTag, "Particle kernels: %s (%zu words, %016llx) has been in %s for %.0f s of processor time and does not end; the "
             "process has %llu MiB of memory. Its effect is left out from the next start on%s%s",
             fn_name_or(w.fn, "cs"), fn_words(w.fn), static_cast<unsigned long long>(w.key), w.where,
             static_cast<double>(clock_ns(w.clock) - w.cpu0) * 1e-9,
             resident * static_cast<unsigned long long>(::sysconf(_SC_PAGESIZE)) >> 20, file.empty() ? "" : ". Its AIR: ", file.c_str());
    std::shared_ptr<Work> work;
    {
        std::lock_guard lock(g_work_mtx);
        work = g_work;
    }
    if (work) {  // no more of them in this run: the next one may be another of that sort
        std::lock_guard lock(work->mtx);
        work->stop = true;
        work->in_game = true;
        work->cv.notify_all();
    }
}

void watch() {
    pthread_setname_np(pthread_self(), "mlr-ptcl-watch");
    WatchList& l = watch_list();
    std::unique_lock lock(l.mtx);
    for (;;) {
        l.cv.wait(lock, [&l] { return !l.list.empty(); });
        l.cv.wait_for(lock, std::chrono::seconds(1), [] { return false; });
        for (Watched* w : l.list) {
            if (w->told || clock_ns(w->clock) - w->cpu0 < endless_ns()) continue;
            w->told = true;
            tell_endless(*w);
        }
    }
}

// Around the translation or the compile of a kernel, on the thread that does it. `key` 0: not watched.
class Watch {
public:
    Watch(uint64_t key, MlrMTLFunction* fn, const char* where, const MetallibFunction* air = nullptr)
        : w_{key, fn, air, where, CLOCK_THREAD_CPUTIME_ID, 0, false} {
        if (!key || pthread_getcpuclockid(pthread_self(), &w_.clock) != 0) return;
        w_.cpu0 = clock_ns(w_.clock);
        WatchList& l = watch_list();
        std::lock_guard lock(l.mtx);
        l.list.push_back(&w_);
        on_ = true;
        if (!std::exchange(l.running, true)) std::thread(watch).detach();
        l.cv.notify_one();
    }
    ~Watch() {
        if (!on_) return;
        {
            WatchList& l = watch_list();
            std::lock_guard lock(l.mtx);  // not while it is being told about
            std::erase(l.list, &w_);
        }
        if (!w_.told) return;
        g_pack.set_endless(w_.key, false);
        MLR_LOGW(kTag, "Particle kernels: %s did come out of %s, after %.0f s of processor time", fn_name_or(w_.fn, "cs"), w_.where,
                 static_cast<double>(clock_ns(w_.clock) - w_.cpu0) * 1e-9);
    }
    Watch(const Watch&) = delete;
    Watch& operator=(const Watch&) = delete;

private:
    Watched w_;
    bool on_ = false;
};

struct MappedFile {
    const uint8_t* data = nullptr;
    size_t size = 0;
    explicit MappedFile(const std::string& path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        struct stat st{};
        if (::fstat(fd, &st) == 0 && st.st_size > 0) {
            void* m = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
            if (m != MAP_FAILED) {
                data = static_cast<const uint8_t*>(m);
                size = static_cast<size_t>(st.st_size);
            }
        }
        ::close(fd);
    }
    ~MappedFile() {
        if (data) ::munmap(const_cast<uint8_t*>(data), size);
    }
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
};

uint64_t file_id(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return 0;
    // The number: which kinds of kernels are looked for. With another one a file that was done is read again.
    const std::string id = "4 " + path.substr(path.find_last_of('/') + 1) + " " + std::to_string(st.st_size) + " " + std::to_string(st.st_mtime);
    return PipelinePack::hash(id.data(), id.size());
}

// Takes out of `keys` (functions of the PSO library) those the function index knows to be no kernel of a kind `wanted`: their
// files are not opened. All of Path of Exile 2's, 11 862 to 13 867, took 2.9 to 3.7 s of a start (0.5.69 - 0.5.72), again at
// each start after a run that had made a new function. In two of those four starts the index knew four in five of them, in
// the other two none: it is empty at the first start with a new translator, and then all are opened.
template <typename Wanted>
void leave_out_known(std::vector<uint64_t>& keys, Wanted&& wanted) {
    std::unordered_set<uint64_t> others;
    g_fn_index.each([&](const FunctionRecord& r) {
        if (r.stage != static_cast<uint8_t>(ShaderStage::Compute) || !wanted(static_cast<KernelKind>(r.kind))) others.insert(r.key);
    });
    std::erase_if(keys, [&others](uint64_t key) { return others.count(key) != 0; });
}

// The kernels of the PSO library by key_of(): which the game has made, and the group sizes it has dispatched them with.
struct Known {
    std::unordered_set<uint64_t> made;
    std::unordered_map<uint64_t, std::vector<std::array<uint32_t, 3>>> sizes;
};
Known known_kernels() {
    Known out;
    const std::string& dir = g_debug_opts.pso_library_dir;
    std::vector<uint64_t> keys;
    std::unordered_map<uint64_t, std::vector<std::array<uint32_t, 3>>> sizes;
    {
        std::lock_guard lock(g_psolib_mtx);
        keys.assign(g_psolib_fns.begin(), g_psolib_fns.end());
        sizes = g_psolib_cs_sizes;
    }
    leave_out_known(keys, [](KernelKind k) { return k != KernelKind::None; });
    for (const uint64_t key : keys) {
        PsoLibFnHeader h{};  // first, for most are no kernels
        if (FILE* f = std::fopen(psolib_fn_path(dir, key).c_str(), "rb")) {
            if (std::fread(&h, sizeof(h), 1, f) != 1) h = {};
            std::fclose(f);
        }
        MetallibFunction fn;
        if (h.stage != static_cast<uint32_t>(ShaderStage::Compute) || !psolib_load_fn(dir, key, fn)) continue;
        if (kernel_kind(fn.name, fn.bitcode.data(), fn.bitcode.size()) == KernelKind::None) continue;
        const uint64_t file_key = key_of(fn);
        out.made.insert(file_key);
        if (const auto s = sizes.find(key); s != sizes.end()) out.sizes[file_key] = s->second;
    }
    return out;
}

// RE Engine's and Path of Exile 2's kernels among the functions the game has made in earlier runs; the longest to build first,
// for a frame would stand still for them the longest.
void find_in_library(Work& work) {
    const std::string& dir = g_debug_opts.pso_library_dir;
    std::vector<uint64_t> keys;
    std::unordered_set<uint64_t> dispatched;  // in the driver's cache, or the warm-up has put them there
    {
        std::lock_guard lock(g_psolib_mtx);
        keys.assign(g_psolib_fns.begin(), g_psolib_fns.end());
        for (const auto& [key, sizes] : g_psolib_cs_sizes) dispatched.insert(key);
    }
    // Read once for each number of functions: none leaves the library but one whose file is damaged. The first number: which kinds are looked for.
    const std::string what = "functions 4 " + std::to_string(keys.size());
    const uint64_t id = PipelinePack::hash(what.data(), what.size());
    uint32_t unknown = 0, states = 0;
    if (keys.empty() || g_pack.file_is_done(id, &unknown, &states)) return;
    const int64_t t0 = steady_now_ns();
    const size_t all = keys.size();
    // build() takes none whose AIR is of another kind than its name says, so the index's kind is enough to leave one out.
    leave_out_known(keys, [](KernelKind k) {
        return k == KernelKind::EffectStart || k == KernelKind::EffectStep || k == KernelKind::GraphStep || k == KernelKind::GraphOther;
    });
    uint32_t found = 0, used = 0, settled = 0;
    std::vector<Kernel> kernels;
    bool graphs = false;  // else those of kind GraphOther are another engine's, and may be any number of anything
    for (const uint64_t key : keys) {
        PsoLibFnHeader h{};
        std::string name;
        if (FILE* f = std::fopen(psolib_fn_path(dir, key).c_str(), "rb")) {
            if (std::fread(&h, sizeof(h), 1, f) == 1 && h.magic == kPsoLibFnMagic && h.version == kPsoLibFnVersion &&
                h.stage == static_cast<uint32_t>(ShaderStage::Compute) && h.name_len < 64) {
                name.resize(h.name_len);
                if (std::fread(name.data(), 1, name.size(), f) != name.size()) name.clear();
            }
            std::fclose(f);
        }
        KernelKind kind = effect_kernel_named(name);
        if (MetallibFunction fn; kind == KernelKind::None && may_be_graph_step(name, h.bitcode_len) && psolib_load_fn(dir, key, fn)) {
            kind = kernel_kind(name, fn.bitcode.data(), fn.bitcode.size());
            graphs = graphs || kind == KernelKind::GraphStep;
            if (kind != KernelKind::GraphStep && kind != KernelKind::GraphOther) kind = KernelKind::None;
        }
        if (kind == KernelKind::None) continue;
        ++found;
        if (dispatched.count(key)) {
            ++used;
        } else if (g_pack.settled(key)) {
            ++settled;
        } else {
            kernels.push_back({key, kind, {}, h.bitcode_len});
        }
    }
    work.files.push_back(id);
    if (!graphs) std::erase_if(kernels, [](const Kernel& k) { return k.kind == KernelKind::GraphOther; });
    const auto others = std::count_if(kernels.begin(), kernels.end(), [](const Kernel& k) { return k.kind == KernelKind::GraphOther; });
    std::stable_sort(kernels.begin(), kernels.end(), [](const Kernel& a, const Kernel& b) { return a.bytes > b.bytes; });
    if (found) {
        MLR_LOGI(kTag, "Particle kernels: %u among %zu functions of earlier runs (%.0f ms, %zu files read): %u used by the game "
                 "before, %u settled, %zu to build (%lld of them without group memory)", found, all,
                 static_cast<double>(steady_now_ns() - t0) * 1e-6, keys.size(), used, settled, kernels.size(),
                 static_cast<long long>(others));
    }
    std::move(kernels.begin(), kernels.end(), std::back_inserter(work.kernels));
}

// The kernels still to build, in the order of build_rank().
std::shared_ptr<Work> find_kernels(const std::vector<std::string>& files, bool game_follows) {
    auto work = std::make_shared<Work>();
    work->t0 = steady_now_ns();
    {
        std::lock_guard lock(g_psolib_mtx);
        if (!psolib_load_locked()) return work;
        for (const auto& [key, sizes] : g_psolib_cs_sizes) work->states += static_cast<uint32_t>(sizes.size());
    }
    std::optional<Known> known;
    std::unordered_set<uint64_t> listed;
    std::map<uint32_t, uint32_t> sizes_used;
    uint32_t files_settled = 0, found = 0, settled = 0, used = 0, shared = 0;
    for (const std::string& path : files) {
        const uint64_t id = file_id(path);
        if (!id) continue;
        uint32_t unknown = 0, states = 0;
        if (g_pack.file_is_done(id, &unknown, &states) && (unknown == 0 || states == work->states)) {
            ++files_settled;
            continue;
        }
        set_startup_stage(static_cast<StartupStage>(kStartupStageParticles));  // seconds for files of 100 MB
        const MappedFile file(path);
        ParsedMetallib lib;
        std::string err;
        if (!file.data || !parse_metallib(file.data, file.size, lib, err)) {
            MLR_LOGW(kTag, "Particle kernels: %s cannot be read (%s)", path.c_str(), err.empty() ? "open failed" : err.c_str());
            continue;
        }
        work->files.push_back(id);
        if (!known) known = known_kernels();
        for (MetallibFunction& f : lib.functions) {
            if (f.stage != ShaderStage::Compute) continue;
            const KernelKind kind = kernel_kind(f.name, f.bitcode.data(), f.bitcode.size());
            if (kind == KernelKind::None) continue;
            const uint64_t key = psolib_fn_key_of(f);
            if (!listed.insert(key).second) continue;
            ++found;
            shared += kind != KernelKind::Particles;
            if (const auto u = known->sizes.find(key); u != known->sizes.end()) {
                // A dispatch of an earlier run had it: it is in the driver's cache, or the warm-up has put it there.
                ++used;
                for (const auto& s : u->second) {
                    if (kind == KernelKind::Particles && s[1] == 1 && s[2] == 1) ++sizes_used[s[0]];
                }
            } else if (g_pack.settled(key)) {
                ++settled;
            } else {
                work->kernels.push_back({key, kind, std::move(f)});
            }
        }
    }
    uint32_t most = 0;
    for (const auto& [size, n] : sizes_used) {
        if (n > most) most = n, work->assumed = size;
    }
    find_in_library(*work);
    const bool many = found > kMaxKernels;
    const auto rank = [&known, many](const Kernel& k) {
        return build_rank(k.kind, known && known->made.count(k.key) != 0, many);
    };
    std::stable_sort(work->kernels.begin(), work->kernels.end(),
                     [&rank](const Kernel& a, const Kernel& b) { return rank(a) < rank(b); });
    const size_t left = work->kernels.size();
    while (work->first < left && rank(work->kernels[work->first]) < 2) ++work->first;
    size_t never = 0;
    if (many) {  // their files are done without them
        never = left - work->first;
        work->kernels.resize(work->first);
    }
    if (!game_follows || !gfx_no_wait() || !g_vk->supports_cache_control()) work->first = work->kernels.size();
    if (work->kernels.size() > kMaxKernels) {
        work->kernels.resize(kMaxKernels);
        work->first = std::min(work->first, kMaxKernels);
        work->all_listed = false;
    }
    if (files.empty() && left == 0) return work;
    MLR_LOGI(kTag, "Particle kernels: %zu shader file(s) in the bundle, %u settled in an earlier run; %u kernels in the others "
             "(%u shared by many effects): %u used by the game before, %u settled, %zu to build: %zu before the start, %zu while "
             "the game runs, %zu only when their effect first plays (too many to build ahead) "
             "(found in %.0f ms; the file of built ones has %zu, %.1f MiB)",
             files.size(), files_settled, found, shared, used, settled, left, work->first, work->kernels.size() - work->first,
             never, static_cast<double>(steady_now_ns() - work->t0) * 1e-6, g_pack.pipelines(),
             static_cast<double>(g_pack.bytes()) / 1048576.0);
    return work;
}

// --- Building them ---
// The first pipeline of a run is asked for again from the file: a driver that does not find it there would make all of
// this useless work.
bool driver_knows_it_again(MlrMTLFunction* fn, PipelinePack::Size size, int64_t compile_ns) {
    const uint64_t used = g_used.load(), used_ns = g_used_ns.load();
    const int64_t t0 = steady_now_ns();
    const VkPipeline p = create_compute_pipeline(fn, size.x, size.y, size.z);
    const int64_t ns = steady_now_ns() - t0;
    if (p != VK_NULL_HANDLE) vkDestroyPipeline(g_vk->device(), p, nullptr);
    const bool ok = g_used.load() != used && (g_vk->supports_cache_control() || ns < compile_ns / 2);
    g_used.store(used);
    g_used_ns.store(used_ns);
    MLR_LOGI(kTag, "Particle kernels: the first one took %.0f ms to build (%zu words, %ux%ux%u) and %.1f ms from the file%s",
             static_cast<double>(compile_ns) * 1e-6, fn_words(fn), size.x, size.y, size.z, static_cast<double>(ns) * 1e-6,
             ok ? "" : ": the driver does not find it there, the rest is left alone");
    return ok;
}

// False = no more of them: the driver keeps nothing that could be used later.
bool build(Work& w, Kernel&& k) {
    auto fn = std::make_unique<MlrMTLFunction>();
    fn->isa = g_cls_function;
    fn->meta = std::move(k.meta);
    std::string err;
    ShaderTranslateInfo info;
    // From the library: what its name promised, and made without constant values, for the game's function is looked for by
    // key_of().
    const bool from_library = fn->meta.bitcode.empty();
    bool ok = !from_library || (psolib_load_fn(g_debug_opts.pso_library_dir, k.key, fn->meta) &&
                                kernel_kind(fn->meta.name, fn->meta.bitcode.data(), fn->meta.bitcode.size()) == k.kind &&
                                key_of(fn->meta) == k.key);
    if (!ok) err = "not the kernel its name says";
    try {
        const Watch watch(k.key, fn.get(), "the translation", &fn->meta);
        ok = ok && translate_air_to_spirv(fn->meta, fn->spirv, err, &info) && !info.fallback;
    } catch (const std::exception& ex) {
        ok = false;
        err = ex.what();
    }
    auto give_up = [&w, &k](const char* why) {
        g_pack.unusable(k.key);
        if (w.failed.fetch_add(1) < 8) {
            MLR_LOGW(kTag, "Particle kernels: %016llx is not built ahead: %s", static_cast<unsigned long long>(k.key), why);
        }
        return true;
    };
    if (!ok) return give_up(err.empty() ? "not translated" : err.c_str());
    realize_constexpr_samplers();
    uint32_t threads = kernel_kind_threads(k.kind);
    GroupSize group;
    if (k.kind == KernelKind::GraphStep || k.kind == KernelKind::GraphOther) {
        air::AirModule mod;  // its AIR says it; its group arrays have several elements per thread
        if (std::string why; air::decode_air_declarations(fn->meta, mod, why)) group = usual_group(group_class_of(mod));
        if (!group) return give_up("its AIR does not tell its group size");
        threads = group.x * group.y * group.z;
    }
    if (!threads) threads = threadgroup_array_length(fn->spirv);
    if (!threads) threads = w.assumed;
    if (!threads && fn->meta.name.rfind("Simulate", 0) == 0) threads = kSimulationThreads;
    if (!threads) {
        w.no_size.fetch_add(1);
        return true;
    }
    const ComputeLimits& lim = compute_limits();
    if (threads > lim.max_size[0] || threads > lim.max_invocations) return give_up("its group is larger than the device allows");
    const PipelinePack::Size size = group ? PipelinePack::Size{group.x, group.y, group.z} : PipelinePack::Size{threads, 1, 1};
    fn->pack_key = k.key;
    fn->spirv_words = static_cast<uint32_t>(fn->spirv.size());
    fn->kind = k.kind;
    if (make_translated_module(fn->spirv, &fn->module) != VK_SUCCESS) return give_up("no shader module");
    const VkPipelineCache cache = make_cache({});
    if (cache == VK_NULL_HANDLE) return give_up("no pipeline cache");
    g_pack.begin(k.key);
    const int64_t t0 = steady_now_ns();
    const VkPipeline pipe = create_compute_pipeline(fn.get(), size.x, size.y, size.z, nullptr, cache);
    const int64_t ns = steady_now_ns() - t0;
    // A driver with files of its own (Turnip with Mesa's disk cache) has put it there: only that it did is noted.
    const bool driver_has_it = g_vk->driver_keeps_pipelines();
    std::vector<uint8_t> data;
    size_t n = 0;
    if (pipe != VK_NULL_HANDLE && !driver_has_it && vkGetPipelineCacheData(g_vk->device(), cache, &n, nullptr) == VK_SUCCESS && n) {
        data.resize(n);
        if (vkGetPipelineCacheData(g_vk->device(), cache, &n, data.data()) != VK_SUCCESS) n = 0;
        data.resize(n);
    }
    vkDestroyPipelineCache(g_vk->device(), cache, nullptr);
    if (pipe == VK_NULL_HANDLE) return give_up("the driver does not build it");
    vkDestroyPipeline(g_vk->device(), pipe, nullptr);
    if (!driver_has_it && data.size() < kMinCacheData) {
        if (!w.no_use.exchange(true)) {
            MLR_LOGW(kTag, "Particle kernels: the driver's cache data of a pipeline is %zu bytes: nothing is built ahead", data.size());
        }
        return false;
    }
    if (!(driver_has_it ? g_pack.keep(k.key, size) : g_pack.add(k.key, size, data))) {
        MLR_LOGW(kTag, "Particle kernels: the file of built pipelines cannot be written (%s)", std::strerror(errno));
        return false;
    }
    w.built.fetch_add(1);
    w.build_ns.fetch_add(static_cast<uint64_t>(ns));
    if (driver_has_it || w.checked.exchange(true) || driver_knows_it_again(fn.get(), size, ns)) return true;
    w.no_use = true;
    return false;
}

void finished(Work& w) {
    const bool complete = !w.stop && w.next == w.kernels.size() && w.all_listed;
    if (w.no_use) {  // nor at the next start
        for (const uint64_t f : w.files) g_pack.file_done(f, 0, w.states);
    } else if (complete) {
        for (const uint64_t f : w.files) g_pack.file_done(f, w.no_size.load(), w.states);
    }
    const uint32_t built = w.built.load();
    MLR_LOGI(kTag, "Particle kernels: %s%s: %u built in %.1f s (%.0f ms each on one thread), %u cannot be, %u without a known "
             "group size, %zu left; the file of built ones has %zu, %.1f MiB",
             complete ? "done" : w.stop ? "stopped" : "done for this run", w.in_game ? " while the game runs" : "", built,
             static_cast<double>(steady_now_ns() - w.t0) * 1e-9,
             built ? static_cast<double>(w.build_ns.load()) * 1e-6 / built : 0.0, w.failed.load(), w.no_size.load(),
             w.kernels.size() - w.next, g_pack.pipelines(), static_cast<double>(g_pack.bytes()) / 1048576.0);
    compile_gov::log_summary("the particle kernels");
}

void worker(std::shared_ptr<Work> work, uint32_t index) {
    Work& w = *work;
    char name[16];
    std::snprintf(name, sizeof(name), "mlr-ptcl-%u", index);
    pthread_setname_np(pthread_self(), name);
    darwin::apply_compile_thread_policy(CompileCores::kBulk, name, 5);
    t_psolib_warmup = true;  // nothing it makes is a state of the game
    bool in_game = false;
    std::unique_lock lock(w.mtx);
    while (!w.stop && w.next < w.kernels.size() && (index == 0 || (!w.in_game && w.next < w.first))) {
        if (!w.in_game && w.next >= w.first) {  // the others still build: the game starts after them
            w.cv.wait_for(lock, std::chrono::milliseconds(200));
            continue;
        }
        if (w.in_game) {
            if (!in_game) {
                in_game = true;
                darwin::apply_compile_thread_policy(CompileCores::kSlow, name, 19);
            }
            if (pso_pool_busy() || bg_queued() != 0) {  // what the game has asked for goes first
                w.cv.wait_for(lock, std::chrono::milliseconds(50));
                continue;
            }
        }
        Kernel k = std::move(w.kernels[w.next++]);
        lock.unlock();
        std::optional<compile_gov::Slot> slot;
        slot.emplace(/*beside_game=*/in_game);
        lock.lock();
        if (w.stop) {
            lock.unlock();
            slot.reset();
            lock.lock();
            break;
        }
        ++w.building;
        lock.unlock();
        const int64_t t0 = steady_now_ns();
        const bool go_on = build(w, std::move(k)) && g_pack.bytes() < kMaxPackBytes;
        const int64_t ns = steady_now_ns() - t0;
        lock.lock();
        --w.building;
        ++w.done;
        if (!go_on) w.stop = true;
        w.cv.notify_all();
        lock.unlock();
        slot.reset();  // rests here, on a hot phone for many seconds: stop() does not wait for that
        lock.lock();
        // At most half of one core's time while the game runs.
        if (in_game) w.cv.wait_for(lock, std::chrono::nanoseconds(ns), [&w] { return w.stop; });
    }
    if (--w.threads == 0 && !std::exchange(w.ended, true)) finished(w);
    w.cv.notify_all();
}

// The file of what earlier runs built, for from_pack() and prepare().
void open() {
    const std::string& cache_path = g_debug_opts.pipeline_cache_path;
    if (cache_path.empty() || g_debug_opts.pso_library_dir.empty() || vfs::active() || !g_vk ||
        g_vk->device() == VK_NULL_HANDLE || !ensure_bindless_infra()) {
        return;
    }
    // Of a driver that keeps its pipelines itself only a list, and in a file of its own: should it stop doing so, all of
    // them have to be built again.
    const std::string with_data = std::filesystem::path(cache_path).replace_extension(".particles.pack").string();
    std::string path = with_data;
    if (g_vk->driver_keeps_pipelines()) {
        path = std::filesystem::path(cache_path).replace_extension(".particles.ondisk.pack").string();
        std::remove(with_data.c_str());  // up to 400 MB that nothing reads any more
    }
    if (!g_pack.open(path)) {
        MLR_LOGW(kTag, "Particle kernels: %s cannot be opened (%s): none are built ahead", path.c_str(), std::strerror(errno));
    }
}

void prepare(const std::vector<std::string>& files, bool game_follows) {
    if (!g_pack.is_open()) return;
    std::error_code ec;
    const auto space = std::filesystem::space(std::filesystem::path(g_debug_opts.pipeline_cache_path).parent_path(), ec);
    if (ec || space.available < kMinFreeBytes || g_pack.bytes() >= kMaxPackBytes) {
        MLR_LOGI(kTag, "Particle kernels: no more are built ahead: %.1f GiB free on the disk, %.0f MiB of them there",
                 ec ? 0.0 : static_cast<double>(space.available) / 1073741824.0, static_cast<double>(g_pack.bytes()) / 1048576.0);
        return;
    }
    const std::shared_ptr<Work> work = find_kernels(files, game_follows);
    if (work->kernels.empty()) {
        if (!files.empty()) set_startup_stage(StartupStage::LoadingGame);
        for (const uint64_t f : work->files) g_pack.file_done(f, 0, work->states);
        return;
    }
    {
        std::lock_guard lock(g_work_mtx);
        g_work = work;
    }
    const auto total = static_cast<uint32_t>(work->first);
    const uint32_t threads = std::clamp(total, 1u, compile_gov::pool_threads());
    work->threads = threads;
    work->in_game = total == 0 || (game_follows && g_skip_compiling);
    const auto sure = static_cast<uint32_t>(std::count_if(work->kernels.begin(), work->kernels.begin() + total,
                                                          [](const Kernel& k) { return !use_is_unsure(k.kind); }));
    if (total) set_startup_stage(static_cast<StartupStage>(kStartupStageParticles), 0, total);
    for (uint32_t i = 0; i < threads; ++i) std::thread(worker, work, i).detach();
    std::unique_lock lock(work->mtx);
    const int64_t began = steady_now_ns();
    int64_t last_log = began, only_unsure = 0;
    while (work->threads != 0 && !work->in_game) {
        work->cv.wait_for(lock, std::chrono::milliseconds(200));
        // A thread that stands in the driver with the last of them is not waited for once the time is up.
        if (work->first < work->kernels.size() && work->done >= work->first) work->in_game = true;
        if (game_follows) {
            const int64_t now = steady_now_ns();
            if (!only_unsure && sure < total && work->done >= sure) only_unsure = now;
            const int64_t left = start_wait_left(now - began, only_unsure ? now - only_unsure : -1);
            if (left == 0 || g_skip_compiling) work->in_game = true;
            g_seconds_left = std::max(1u, static_cast<uint32_t>(left / 1'000'000'000));
        }
        set_startup_stage(static_cast<StartupStage>(kStartupStageParticles), work->done, total);
        if (steady_now_ns() - last_log > 5'000'000'000) {
            last_log = steady_now_ns();
            MLR_LOGI(kTag, "Particle kernels: %u/%u", work->done, total);
        }
    }
    if (work->threads != 0) {
        size_t last = work->next, held = 0;
        while (last < work->kernels.size() && last - work->next < kMaxInGame && held < kMaxInGameBytes) {
            held += work->kernels[last++].meta.bitcode.size();
        }
        if (last < work->kernels.size()) {
            work->kernels.resize(last);
            work->all_listed = false;
        }
        work->cv.notify_all();
        MLR_LOGI(kTag, "Particle kernels: the game starts with %u of %u built; one thread goes on with up to %zu while it runs",
                 work->done, total, work->kernels.size() - work->next);
        if (sure < total && !g_skip_compiling && work->done < total) {
            MLR_LOGI(kTag, "Particle kernels: %u of them belong to effects the game may never show: the start waits %lld s for those, "
                     "all are built by the launcher's \"Compile now\"", total - sure, static_cast<long long>(kMaxWaitUnsureNs / 1'000'000'000));
        }
    }
    g_seconds_left = 0;
    set_startup_stage(StartupStage::LoadingGame);
}

// shutdown_flush: no thread may be inside the driver once the device goes. Those that rest are left to it: they do not come
// near the driver again. 0.4.20 waited for them too, and Android ended the process in that time, before the pipeline cache
// of a driver without one of its own was saved (log 153752).
void stop() {
    std::shared_ptr<Work> work;
    {
        std::lock_guard lock(g_work_mtx);
        work = g_work;
    }
    if (work) {
        std::unique_lock lock(work->mtx);
        work->stop = true;
        work->cv.notify_all();
        work->cv.wait_for(lock, std::chrono::seconds(5), [&work] { return work->building == 0; });
        if (!std::exchange(work->ended, true)) finished(*work);
    }
}

}  // namespace particles
