#pragma once

// An engine module: what the runtime does for every game built on one engine family (Unreal Engine 4 and 5),
// between the core (all games) and a game profile (one game). It lives in runtime/engines/<id>/ and registers itself
// (EngineRegistration at namespace scope of its own source file), so the core holds no reference to any engine and
// builds without them.
//
// The runner picks the module whose matches() recognises the game's bundle; at most one is active.

#include <string>
#include <vector>

namespace machlator::loader {
class SymbolResolver;
class DyldRuntime;
struct LoadedImage;
}

namespace machlator::game {

struct RunnerConfig;

class EngineModule {
public:
    virtual ~EngineModule() = default;

    virtual const char* id() const = 0;            // "unreal"
    virtual const char* display_name() const = 0;  // for the log

    // True when the bundle (the .app folder, absolute path) is a game of this engine. Looks at the bundle's layout
    // only (the same evidence the launcher shows on the game's card).
    virtual bool matches(const std::string& app_bundle_dir) const = 0;

    // Host implementations of what games of this engine import beyond the core's. Called after every core shim is
    // registered: a module only fills names nobody else provides.
    virtual void register_host_symbols(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld) = 0;

    // The game's shader libraries (.metallib) that lie in the bundle as files of their own, for what the runtime builds
    // before the game starts. Read only.
    virtual std::vector<std::string> shader_libraries(const std::string& /*app_bundle_dir*/) const { return {}; }
};

void register_engine(EngineModule* engine);

struct EngineRegistration {
    explicit EngineRegistration(EngineModule* engine) { register_engine(engine); }
};

// The registered module that recognises the bundle; null when none does.
EngineModule* find_engine_for(const std::string& app_bundle_dir);

// What an engine family needs done to one of its own images, whatever the bundle looks like (Unity's player library,
// eON's program): called for the executable and for every dylib and bundle of the game once it is mapped and bound,
// before its initializers. The hook recognises its image by itself. Registered like a module, so the core builds
// without any. A hook reads or changes arm64 code unless it says kAnyProcessor: only those run for an Intel program.
using ImageHook = void (*)(loader::LoadedImage& img, const RunnerConfig& cfg);
enum class HookFor { kArm64, kAnyProcessor };
void register_image_hook(ImageHook hook, HookFor what = HookFor::kArm64);
void run_image_hooks(loader::LoadedImage& img, const RunnerConfig& cfg);

// The names the runtime provides, for a hook that adds a system library only some games ask for (JavaNativeFoundation
// once a Java machine is mapped). Set before the first image is; null in a test without the runner.
loader::SymbolResolver* host_symbols();
void set_host_symbols(loader::SymbolResolver* resolver);

struct ImageHookRegistration {
    explicit ImageHookRegistration(ImageHook hook, HookFor what = HookFor::kArm64) { register_image_hook(hook, what); }
};

// What a library a game brings along needs done to its ObjC classes (a method whose own code cannot run here answered
// by the runtime): called for the executable and for every dylib and bundle once their ObjC metadata is registered,
// before their initializers. The hook recognises its classes by their names. Registered like a module.
using ClassesHook = void (*)(const loader::LoadedImage& img);
void register_classes_hook(ClassesHook hook);
void run_classes_hooks(const loader::LoadedImage& img);

struct ClassesHookRegistration {
    explicit ClassesHookRegistration(ClassesHook hook) { register_classes_hook(hook); }
};

// What an engine family adds to the game's command line (its own log written next to the runtime's), whatever the
// bundle looks like, or what one game needs there: called once the game's arguments are known, before main(). The hook
// recognises its engine or game by itself.
struct LaunchArgs {
    std::string contents_dir;         // the bundle's Contents folder; "" when the program is not inside one
    std::string log_base;             // the runtime's log file without ".log"; "" when there is none
    std::vector<std::string>* args;   // the game's arguments, argv[0] left out
};
using LaunchArgsHook = void (*)(LaunchArgs& la);
void register_launch_args_hook(LaunchArgsHook hook);
void run_launch_args_hooks(LaunchArgs& la);

struct LaunchArgsHookRegistration {
    explicit LaunchArgsHookRegistration(LaunchArgsHook hook) { register_launch_args_hook(hook); }
};

// An app whose main program is only a shell in front of the game's (a settings window, then a second process, which
// Android has no place for): called with the main program's path once the game's folders and variables are set, before
// the graphics start. A hook that recognises its app does the shell's preparation (variables, folders, the working
// folder), names the program to start in its place and returns true. Registered like a module.
struct StartProgram {
    std::string path;               // the program (absolute)
    std::vector<std::string> argv;  // its arguments, argv[0] included
    // The program gives its own memory to the GPU and goes on writing to it there (newBufferWithBytesNoCopy): the
    // Vulkan device is made with placed memory maps, and such a buffer is no copy.
    bool gpu_in_game_memory = false;
    bool metal4 = false;  // it draws with Metal 4 only (gfx::metal::offer_metal4)
    bool metal4_scaler = false;  // with it: MetalFX's spatial scaler (gfx::metal::offer_metal4_scaler)
    bool metal4_temporal = false;  // with it: the temporal scaler (gfx::metal::offer_metal4_temporal_scaler)
    bool shaders_ahead = false;  // it makes its shaders long before it draws with them (gfx::metal::compile_shaders_ahead)
    uint32_t thread_group[3] = {};  // every kernel it dispatches has groups of this size (gfx::metal::set_usual_thread_group)
    bool pipelines_for_draws = false;  // it makes a pipeline when a draw needs it (gfx::metal::set_pipelines_made_for_draws)
    bool honest_nan = false;  // its shaders count on not-a-number and the infinities (gfx::metal::keep_honest_nan)
    bool own_present_thread = false;  // it shows its pictures from a thread of its own (gfx::metal::present_from_own_thread)
    // Shader libraries of the program to be made from other Metal source (gfx::metal::set_library_stand_in).
    const char* (*library_stand_in)(const std::vector<std::string>& functions) = nullptr;
};
using StartProgramHook = bool (*)(const std::string& exe_path, StartProgram& out);
void register_start_program_hook(StartProgramHook hook);
bool run_start_program_hooks(const std::string& exe_path, StartProgram& out);

struct StartProgramHookRegistration {
    explicit StartProgramHookRegistration(StartProgramHook hook) { register_start_program_hook(hook); }
};

// A log the game writes by itself, copied into the runtime's log while it grows: every different line once (an error
// repeated every frame comes once), up to a limit, and what is left at the process's end. `tag` is the lines' log tag.
// One file per run; a second call is ignored.
void copy_game_log(const std::string& path, const char* tag);

}  // namespace machlator::game
