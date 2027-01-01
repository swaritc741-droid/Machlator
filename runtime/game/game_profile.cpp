#include "game_profile.hpp"
#include "engine_module.hpp"
#include "../x86/guest.hpp"

#include <atomic>

namespace machlator::game {
namespace {

// Filled by static initializers of the profiles' source files: a function-local static, so it exists whichever
// file's initializers run first.
std::vector<GameProfile*>& registry() {
    static std::vector<GameProfile*> profiles;
    return profiles;
}

std::atomic<GameProfile*> g_active{nullptr};

}  // namespace

void register_profile(GameProfile* profile) {
    if (profile) registry().push_back(profile);
}

GameProfile* find_profile(const std::string& id_or_bundle_id) {
    if (id_or_bundle_id.empty()) return nullptr;
    for (GameProfile* p : registry()) {
        if (id_or_bundle_id == p->id() || p->is_bundle(id_or_bundle_id)) return p;
    }
    return nullptr;
}

std::string registered_profile_ids() {
    std::string out;
    for (GameProfile* p : registry()) {
        if (!out.empty()) out += ", ";
        out += p->id();
    }
    return out;
}

// --- engine modules (engine_module.hpp) ---------------------------------------------------------------------------

namespace {
std::vector<EngineModule*>& engines() {
    static std::vector<EngineModule*> list;
    return list;
}
struct RegisteredHook {
    ImageHook hook;
    HookFor what;
};
std::vector<RegisteredHook>& image_hooks() {
    static std::vector<RegisteredHook> list;
    return list;
}
}  // namespace

void register_image_hook(ImageHook hook, HookFor what) {
    if (hook) image_hooks().push_back({hook, what});
}

namespace {
loader::SymbolResolver* g_host_symbols = nullptr;
}  // namespace
loader::SymbolResolver* host_symbols() { return g_host_symbols; }
void set_host_symbols(loader::SymbolResolver* resolver) { g_host_symbols = resolver; }

void run_image_hooks(loader::LoadedImage& img, const RunnerConfig& cfg) {
    const bool intel = x86::active();
    for (const RegisteredHook& h : image_hooks()) {
        if (!intel || h.what == HookFor::kAnyProcessor) h.hook(img, cfg);
    }
}

namespace {
std::vector<ClassesHook>& classes_hooks() {
    static std::vector<ClassesHook> list;
    return list;
}
}  // namespace

void register_classes_hook(ClassesHook hook) {
    if (hook) classes_hooks().push_back(hook);
}

void run_classes_hooks(const loader::LoadedImage& img) {
    for (ClassesHook h : classes_hooks()) h(img);
}

namespace {
std::vector<LaunchArgsHook>& launch_args_hooks() {
    static std::vector<LaunchArgsHook> v;
    return v;
}
}  // namespace

void register_launch_args_hook(LaunchArgsHook hook) {
    if (hook) launch_args_hooks().push_back(hook);
}

void run_launch_args_hooks(LaunchArgs& la) {
    for (LaunchArgsHook h : launch_args_hooks()) h(la);
}

namespace {
std::vector<StartProgramHook>& start_program_hooks() {
    static std::vector<StartProgramHook> v;
    return v;
}
}  // namespace

void register_start_program_hook(StartProgramHook hook) {
    if (hook) start_program_hooks().push_back(hook);
}

bool run_start_program_hooks(const std::string& exe_path, StartProgram& out) {
    for (StartProgramHook h : start_program_hooks()) {
        if (h(exe_path, out)) return true;
        out = {};
    }
    return false;
}

void register_engine(EngineModule* engine) {
    if (engine) engines().push_back(engine);
}

EngineModule* find_engine_for(const std::string& app_bundle_dir) {
    for (EngineModule* e : engines()) {
        if (e->matches(app_bundle_dir)) return e;
    }
    return nullptr;
}

GameProfile* active_profile() { return g_active.load(std::memory_order_acquire); }

void set_active_profile(GameProfile* profile) { g_active.store(profile, std::memory_order_release); }

}  // namespace machlator::game
