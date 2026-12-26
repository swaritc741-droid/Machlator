// The kernels of Unreal Engine's particles (Niagara GPU emitters), built before the game dispatches them: simulation,
// sorting, and putting mesh particles into the scene. And those of RE Engine's: its section below.
//
// Why: the engine creates such a kernel at the moment an effect first plays, or dispatches it only then, in the same
// frame. Each is large (25 000 - 40 000 words of SPIR-V, 0.5 s in the driver): the frame waits for it. Nothing the game
// does announces the kernel, but the files its shaders are in lie in the bundle, and the kernels can be told there:
//   * the argument names stay in the AIR, and each family has names no other kernel has;
//   * the thread group size is not in the AIR (Metal gets it with the dispatch). All but the simulations have it as a
//     constant of the engine. A simulation adds up a running index over the group in threadgroup arrays, and the largest
//     of those has one element per thread.
//
// RE Engine makes one kernel that emits and one that moves the particles for each effect, 816 in Resident Evil Village,
// all of them when it starts: 120 000 - 200 000 words of SPIR-V each, 0.5 - 1 s in the driver. It dispatches a few of them
// minutes later, in the frame the effect first plays, and the frame stood still for up to 1.5 s (0.4.16, log 115400).
// Its shaders lie inside its .pak archives, which nothing here reads; but the PSO library keeps every function a game has
// made. So these are built from there, from the second start on.
//
// Path of Exile 2 writes such a kernel for each effect from a graph of nodes around a common part, and Apple's shader converter
// leaves the name of the common part's group memory in the AIR (a node's name only where it was a function of its own: 0.5.69
// asked for one, and knew none of the 27 effects it stood still for, log 190210). 20 000 - 90 000 words of SPIR-V, 0.1 - 1.4 s
// in the driver; the game makes them as it loads an area and
// dispatches them when the effect first plays, up to 22 in one frame, which stood still for 4.1 s (0.5.68, log 175931). Its
// shaders lie in its own archives: these too are built from the PSO library. And their dispatches can be left out: a kernel
// first drops particles that are not of its emitter or not alive, and what is drawn is what it has counted in this frame.
// It has as many large kernels again without that group memory (GraphOther): 35 to 94 of them held up a run for 13 to 22 s
// (0.5.69, 0.5.71). Those are built ahead in the same way, but not left out.
//
// This file: these tests and the file the built pipelines are kept in. No Vulkan here, so tests/test_metal_logic runs
// it on a PC; metal_runtime_particles.inl uses it.
#pragma once

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace machlator::gfx::metal {

struct PipelineWarmupResult;  // metal_api.hpp

// --- What the launcher and the runner call (metal_runtime.cpp) ---
// Builds what is not built yet, before the game starts, in this order:
//   1. recorded pipelines the game would stand still for: their work cannot be left out until they are there;
//   2. the kernels of this file in `shader_files` (the game's .metallib files that lie in its bundle) that the game would
//      stand still for. When the game follows, five minutes of one start at most, and half a minute for those that will most
//      likely not be needed (use_is_unsure): one thread then goes on while it runs;
//   3. the other recorded pipelines: the game goes on without them until they are there.
// How much of it (a setting of the game in the launcher, LiveSettings.START_*):
enum class StartupBuild : int {
    kLeast = 0,       // part 1; what else the game needs is built when it asks for it
    kEffects = 1,     // parts 1 and 2
    kRestInGame = 2,  // parts 1 and 2, and part 3 while the game runs: on the slowest cores, after all it asks for itself
    kAll = 3,         // all three, then the game
};
PipelineWarmupResult build_before_start(const std::vector<std::string>& shader_files, StartupBuild how, bool game_follows);

// Of PipelineHudStats::queue_background, what the start has left for the running game: nothing on the screen waits for it.
uint32_t pipelines_left_by_start();
// The start screen's "Skip compiling", for parts 2 and 3: the shaders and pipelines in work are finished and kept, the game
// starts, and the others are built while it runs. False = it is not the time for it, or it was asked for already: nothing
// happens.
bool skip_startup_compiling();
// Of part 2: the start goes on after so many seconds at the latest, whatever is built by then. 0 = after all of them.
uint32_t startup_seconds_left();
// The start-up stages of parts 2 and 1, with a count (the values of StartupStage end at 4; part 3 has 1 and 2).
constexpr int kStartupStageParticles = 5;
constexpr int kStartupStageFirst = 6;
// Threads of the game that stand still at this moment until a pipeline is built.
uint32_t pipelines_holding_frame();

// --- Recognising a kernel ---
inline bool bytes_contain(const uint8_t* p, size_t n, const char* text) {
    return n != 0 && memmem(p, n, text, std::strlen(text)) != nullptr;
}
enum class KernelKind : uint8_t {
    None,
    Sort,       // the radix sort of particles: every effect whose sprites are drawn far to near needs it
    SortKeys,   // what that sorts by
    IntoScene,  // effects made of meshes: their instances go into the scene's buffers
    Particles,  // the simulation of one effect
    EffectStart,  // RE Engine: makes the particles of an emitter ready; a few, shared by all effects
    EffectStep,   // RE Engine: emits or moves the particles of one effect
    GraphStep,    // Path of Exile 2: moves the particles of one effect and counts those to draw
    GraphOther,   // its other large kernels, which have no group memory: what they do is not known, so the game waits for them
    // Vertex functions (vertex_kind, metal_runtime_scene_detail.hpp):
    Skinned,  // of something with bones
    Swaying,  // of a plant in the wind
};
// May the dispatches of such a kernel be left out until its pipeline is built (simulation_may_wait)?
constexpr bool may_be_left_out(KernelKind k) { return k == KernelKind::Particles || k == KernelKind::GraphStep; }

// How many one start builds at most; of a game that brings more, no simulation is built ahead.
constexpr size_t kMaxKernels = 3000;
// In which order they are built, and what a start waits for (0 and 1). First the few that many effects share, then RE
// Engine's and the simulations the game has made a function of before, then the other simulations. `many`: the game
// brings more than kMaxKernels. Such a game makes them all as it loads and uses a few, so that says nothing.
inline int build_rank(KernelKind kind, bool made_before, bool many) {
    if (kind == KernelKind::EffectStep || kind == KernelKind::GraphStep) return 1;
    return kind != KernelKind::Particles ? 0 : made_before && !many ? 1 : 2;
}
// RE Engine makes the kernels of every effect it has as it starts, and a run dispatches a few of them: 2 of 816 in the first
// eight minutes of Resident Evil Village (0.5.94, log 231715), 11 in all the runs before log 153752. That the game has made
// one says nothing, and each that is missing costs one stop of 0.3 to 1 s; the second start waited more than three and a
// half minutes for the other 814 (0.5.95, log 000628).
constexpr bool use_is_unsure(KernelKind k) { return k == KernelKind::EffectStep; }
constexpr int64_t kMaxWaitNs = 300'000'000'000;      // a start with a game waits for its kernels no longer than that
constexpr int64_t kMaxWaitUnsureNs = 30'000'000'000;  // and for those of unsure use no longer than that
// How long the start still waits at most. `waited`: since it began to. `unsure`: of that, since only kernels of unsure use were
// left; below 0 = there are others.
constexpr int64_t start_wait_left(int64_t waited, int64_t unsure) {
    const int64_t all = kMaxWaitNs - waited;
    return std::max<int64_t>(0, unsure < 0 ? all : std::min(all, kMaxWaitUnsureNs - unsure));
}
// A change of what kernel_kind() answers: the function index (FunctionRecord::kind) is started anew.
constexpr int kKernelKindVersion = 6;
// Path of Exile 2 calls every kernel "main": those of effects are told by their AIR, and small ones are built in no time.
constexpr uint32_t kGraphStepBytes = 16u << 10;
inline bool may_be_graph_step(const std::string& name, uint32_t air_bytes) { return name == "main" && air_bytes >= kGraphStepBytes; }
// RE Engine's kernels by their function's name.
inline KernelKind effect_kernel_named(const std::string& name) {
    if (name == "InitializeParticleItemCS") return KernelKind::EffectStart;
    return name == "EmitCS" || name == "UpdateCS" ? KernelKind::EffectStep : KernelKind::None;
}
inline KernelKind kernel_kind(const uint8_t* bitcode, size_t size) {
    const auto has = [bitcode, size](const char* name) { return bytes_contain(bitcode, size, name); };
    if (has("RWInstanceCounts")) {
        return has("RWOutputFloat") || has("RWOutputHalf") || has("RWOutputInt") ? KernelKind::Particles : KernelKind::None;
    }
    if (has("RadixSortUB")) return KernelKind::Sort;
    if (has("OutParticleIndices")) return has("OutKeys") ? KernelKind::SortKeys : KernelKind::None;
    if (has("GPUSceneInstancePayloadDataRW")) return KernelKind::IntoScene;
    if (has("gpu_particle_group_data")) return size >= kGraphStepBytes ? KernelKind::GraphStep : KernelKind::None;
    // Others have the constants of an emitter as well (PostUpdateRibbonLengthCS), and group sizes that are not known.
    if (has("type_Emitter") && has("cbSpawnNum")) {
        if (has("InitializeParticleItemCS")) return KernelKind::EffectStart;
        if (has("EmitCS") || has("UpdateCS")) return KernelKind::EffectStep;
    }
    return KernelKind::None;
}
// With the function's name. Unreal Engine 5 can have its shaders made by Apple's Metal shader converter (RoboCop: Rogue City):
// then no argument has a name, but the function keeps the one it had in HLSL, with its size and checksum behind it.
inline KernelKind kernel_kind(const std::string& name, const uint8_t* bitcode, size_t size) {
    if (name.rfind("SimulateMainComputeCS", 0) == 0) return KernelKind::Particles;
    const KernelKind kind = kernel_kind(bitcode, size);
    if (kind == KernelKind::None && may_be_graph_step(name, static_cast<uint32_t>(size)) &&
        bytes_contain(bitcode, size, "struct.top_level_global_ab") && bytes_contain(bitcode, size, "air.max_work_group_size")) {
        return KernelKind::GraphOther;
    }
    return kind;
}
// The group size of an Unreal Engine simulation that tells none: the engine's constant on desktop GPUs.
constexpr uint32_t kSimulationThreads = 64;
inline const char* kernel_kind_name(KernelKind k) {
    switch (k) {
        case KernelKind::Sort: return "particle sorting";
        case KernelKind::SortKeys: return "particle sort keys";
        case KernelKind::IntoScene: return "mesh particles into the scene";
        case KernelKind::Particles: return "a particle simulation";
        case KernelKind::EffectStart: return "the start of particle effects";
        case KernelKind::EffectStep: return "a step of a particle effect";
        case KernelKind::GraphStep: return "the particles of an effect";
        case KernelKind::GraphOther: return "a large kernel without group memory";
        case KernelKind::Skinned:
        case KernelKind::Swaying:
        case KernelKind::None: break;
    }
    return "no particle kernel";
}
// The engine's constant for the kind; 0 = the kernel itself tells it (threadgroup_array_length).
inline uint32_t kernel_kind_threads(KernelKind k) {
    if (k == KernelKind::Sort) return 128;
    if (k == KernelKind::EffectStart || k == KernelKind::EffectStep) return 32;
    return k == KernelKind::SortKeys || k == KernelKind::IntoScene ? 64 : 0;
}
// For the log, what the AIR says of a kernel's arguments: their names and types as they lie there, with nothing between. A
// kernel of Apple's shader converter has none; the names of its group memory are HLSL's: "?name@@3...".
inline std::string argument_text(const uint8_t* bitcode, size_t size, size_t most) {
    static constexpr char kMark[] = "air.arg_name";
    std::string text;
    const uint8_t* const end = bitcode + size;
    if (bytes_contain(bitcode, size, "struct.top_level_global_ab")) {
        for (const uint8_t* at = bitcode; text.size() < most;) {
            at = static_cast<const uint8_t*>(memmem(at, static_cast<size_t>(end - at), "@@3", 3));
            if (!at) break;
            const uint8_t* from = at;
            while (from != bitcode && at - from < 80 && (std::isalnum(from[-1]) || from[-1] == '_')) --from;
            if (from != at && from != bitcode && from[-1] == '?') {
                const std::string name(from, at);
                if ((" " + text + " ").find(" " + name + " ") == std::string::npos) text += (text.empty() ? "" : " ") + name;
            }
            at += 3;
        }
        return text.empty() ? "no group memory" : "group memory " + text.substr(0, most);
    }
    const auto* at = size ? static_cast<const uint8_t*>(memmem(bitcode, size, kMark, sizeof(kMark) - 1)) : nullptr;
    if (!at) return text;
    for (at += sizeof(kMark) - 1; at != end && text.size() < most && *at > 0x20 && *at < 0x7f; ++at) {
        text += static_cast<char>(*at);
    }
    return text;
}

// The length of the longest threadgroup array of a translated kernel, when it can be a group size; else 0.
inline uint32_t threadgroup_array_length(const std::vector<uint32_t>& spirv) {
    constexpr uint32_t kOpTypeArray = 28, kOpTypePointer = 32, kOpConstant = 43, kOpVariable = 59, kOpFunction = 54;
    constexpr uint32_t kWorkgroup = 4;
    std::unordered_map<uint32_t, uint32_t> constants, array_length, pointee;  // by result id
    uint32_t longest = 0;
    for (size_t i = 5; i < spirv.size();) {
        const uint32_t len = spirv[i] >> 16, op = spirv[i] & 0xffff;
        if (len == 0 || i + len > spirv.size() || op == kOpFunction) break;
        const uint32_t* w = &spirv[i];
        if (op == kOpConstant && len == 4) {
            constants[w[2]] = w[3];
        } else if (op == kOpTypeArray && len == 4) {
            if (const auto c = constants.find(w[3]); c != constants.end()) array_length[w[1]] = c->second;
        } else if (op == kOpTypePointer && len == 4 && w[2] == kWorkgroup) {
            pointee[w[1]] = w[3];
        } else if (op == kOpVariable && len >= 4 && w[3] == kWorkgroup) {
            const auto p = pointee.find(w[1]);
            const auto a = p != pointee.end() ? array_length.find(p->second) : array_length.end();
            if (a != array_length.end()) longest = std::max(longest, a->second);
        }
        i += len;
    }
    const bool power_of_two = longest != 0 && (longest & (longest - 1)) == 0;
    return power_of_two && longest >= 32 && longest <= 1024 ? longest : 0;
}

// --- The file of built pipelines ---
// One per driver, next to its VkPipelineCache. Each record holds the cache data of a single pipeline, read when a
// dispatch needs it: thousands of them in the VkPipelineCache itself would stay in memory for the whole run (100 KiB
// each). Records are only ever appended; one that was cut off (the process was killed) is dropped with what follows it.
class PipelinePack {
public:
    struct Size {
        uint32_t x = 0, y = 0, z = 0;
        bool operator==(const Size& o) const { return x == o.x && y == o.y && z == o.z; }
    };

    ~PipelinePack() { close(); }

    // Reads the index of the file, making the file when there is none.
    bool open(const std::string& path) {
        std::lock_guard lock(mtx_);
        close();
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) return false;
        struct stat st{};
        if (::fstat(fd_, &st) != 0) {
            close();
            return false;
        }
        const auto size = static_cast<uint64_t>(st.st_size);
        uint64_t magic = 0;
        if (size >= sizeof(magic) && ::pread(fd_, &magic, sizeof(magic), 0) == sizeof(magic) && magic == kFileMagic) {
            end_ = sizeof(magic);
        } else {
            end_ = 0;
        }
        while (end_ != 0) {
            Record r;
            if (end_ + sizeof(r) > size || ::pread(fd_, &r, sizeof(r), static_cast<off_t>(end_)) != sizeof(r)) break;
            if (r.magic != kRecordMagic || r.check != check_of(r) || end_ + sizeof(r) + r.bytes > size) break;
            note(r, end_ + sizeof(r));
            end_ += sizeof(r) + r.bytes;
        }
        if (end_ == 0) {
            if (::ftruncate(fd_, 0) != 0 || ::pwrite(fd_, &kFileMagic, sizeof(kFileMagic), 0) != sizeof(kFileMagic)) {
                close();
                return false;
            }
            end_ = sizeof(kFileMagic);
        } else if (end_ < size && ::ftruncate(fd_, static_cast<off_t>(end_)) != 0) {
            close();
            return false;
        }
        return true;
    }

    bool is_open() const {
        std::lock_guard lock(mtx_);
        return fd_ >= 0;
    }
    uint64_t bytes() const {
        std::lock_guard lock(mtx_);
        return end_;
    }
    size_t pipelines() const {
        std::lock_guard lock(mtx_);
        size_t n = 0;
        for (const auto& [k, e] : entries_) n += e.bytes != 0 || e.kept;
        return n;
    }

    bool has(uint64_t fn, Size s) const {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(fn);
        return it != entries_.end() && it->second.bytes != 0 && it->second.size == s;
    }

    // Nothing left to do for this kernel: it is built, cannot be, its build does not end, or it was being built both times
    // the process ended.
    bool settled(uint64_t fn) const {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(fn);
        return it != entries_.end() &&
               (it->second.bytes != 0 || it->second.kept || it->second.unusable || it->second.endless || it->second.begun >= 2);
    }
    // Built, and the driver has it in files of its own.
    bool kept(uint64_t fn, Size s) const {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(fn);
        return it != entries_.end() && it->second.kept && it->second.size == s;
    }

    // The pipeline's cache data; empty when there is none or the file does not give back what was written.
    std::vector<uint8_t> read(uint64_t fn, Size s) const {
        Entry e;
        int fd = -1;
        {
            std::lock_guard lock(mtx_);
            const auto it = entries_.find(fn);
            if (it == entries_.end() || it->second.bytes == 0 || !(it->second.size == s)) return {};
            e = it->second;
            fd = fd_;  // stays open for the whole run
        }
        std::vector<uint8_t> data(e.bytes);
        if (::pread(fd, data.data(), data.size(), static_cast<off_t>(e.at)) != static_cast<ssize_t>(data.size())) return {};
        if (hash(data.data(), data.size()) != e.sum) return {};
        return data;
    }

    // A thread starts on the kernel: a driver whose compiler takes the process down does it only twice.
    void begin(uint64_t fn) { append(kBegun, fn, {}, nullptr, 0); }
    void unusable(uint64_t fn) { append(kUnusable, fn, {}, nullptr, 0); }
    // Its build went on without an end, or (false) it did end after all.
    void set_endless(uint64_t fn, bool yes) { append(kEndless, fn, {yes ? 1u : 0u, 0, 0}, nullptr, 0); }
    bool endless(uint64_t fn) const {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(fn);
        return it != entries_.end() && it->second.endless;
    }
    bool add(uint64_t fn, Size s, const std::vector<uint8_t>& data) {
        return !data.empty() && append(kPipeline, fn, s, data.data(), data.size());
    }
    bool keep(uint64_t fn, Size s) { return append(kKept, fn, s, nullptr, 0); }

    // A shader file whose kernels are all settled, except `unknown` of them, whose group size nothing told. `states`: how
    // many compute pipelines the game was known to use then; with more of them another reading may tell that size.
    void file_done(uint64_t file, uint32_t unknown, uint32_t states) {
        append(kFileDone, file, {unknown, states, 0}, nullptr, 0);
    }
    bool file_is_done(uint64_t file, uint32_t* unknown, uint32_t* states) const {
        std::lock_guard lock(mtx_);
        const auto it = files_.find(file);
        if (it == files_.end()) return false;
        *unknown = it->second.x;
        *states = it->second.y;
        return true;
    }

    static uint64_t hash(const void* data, size_t n, uint64_t h = 0xcbf29ce484222325ULL) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
        return h;
    }

private:
    static constexpr uint64_t kFileMagic = 0x3130'4B43'4150'4C4DULL;  // "MLPACK01"
    static constexpr uint32_t kRecordMagic = 0x4345524B;              // "KREC"
    enum Kind : uint32_t { kPipeline = 1, kBegun = 2, kUnusable = 3, kFileDone = 4, kKept = 5, kEndless = 6 };
    struct Record {
        uint32_t magic = kRecordMagic;
        uint32_t kind = 0;
        uint64_t key = 0;
        Size size;
        uint32_t bytes = 0;  // of data after the record
        uint64_t sum = 0;    // of that data
        uint64_t check = 0;  // of the record itself
    };
    static_assert(sizeof(Record) == 48);
    struct Entry {
        uint64_t at = 0, sum = 0;
        uint32_t bytes = 0;
        uint32_t begun = 0;
        bool unusable = false;
        bool kept = false;
        bool endless = false;
        Size size;
    };

    static uint64_t check_of(const Record& r) { return hash(&r, offsetof(Record, check)); }

    void close() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        end_ = 0;
        entries_.clear();
        files_.clear();
    }

    void note(const Record& r, uint64_t data_at) {
        if (r.kind == kFileDone) {
            files_[r.key] = r.size;
            return;
        }
        Entry& e = entries_[r.key];
        if (r.kind == kBegun) ++e.begun;
        if (r.kind == kUnusable) e.unusable = true;
        if (r.kind == kEndless) e.endless = r.size.x != 0;
        if (r.kind == kKept) {
            e.kept = true;
            e.size = r.size;
        }
        if (r.kind == kPipeline) {
            e.at = data_at;
            e.sum = r.sum;
            e.bytes = r.bytes;
            e.size = r.size;
        }
    }

    bool append(Kind kind, uint64_t key, Size size, const uint8_t* data, size_t n) {
        Record r;
        r.kind = kind;
        r.key = key;
        r.size = size;
        r.bytes = static_cast<uint32_t>(n);
        r.sum = n ? hash(data, n) : 0;
        r.check = check_of(r);
        std::vector<uint8_t> all(sizeof(r) + n);
        std::memcpy(all.data(), &r, sizeof(r));
        if (n) std::memcpy(all.data() + sizeof(r), data, n);
        std::lock_guard lock(mtx_);
        if (fd_ < 0) return false;
        if (::pwrite(fd_, all.data(), all.size(), static_cast<off_t>(end_)) != static_cast<ssize_t>(all.size())) {
            (void)!::ftruncate(fd_, static_cast<off_t>(end_));  // no room: what is there stays readable
            return false;
        }
        note(r, end_ + sizeof(r));
        end_ += all.size();
        return true;
    }

    mutable std::mutex mtx_;
    int fd_ = -1;
    uint64_t end_ = 0;
    std::unordered_map<uint64_t, Entry> entries_;
    std::unordered_map<uint64_t, Size> files_;
};

}  // namespace machlator::gfx::metal
