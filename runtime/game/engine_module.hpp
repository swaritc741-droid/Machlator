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

// What an engine family needs done to one of its own libraries, whatever the bundle looks like (Unity's player): called
// for every dylib and bundle of the game once it is mapped and bound, before its initializers. The hook recognises its
// library by itself. Registered like a module, so the core builds without any.
using ImageHook = void (*)(loader::LoadedImage& img, const RunnerConfig& cfg);
void register_image_hook(ImageHook hook);
void run_image_hooks(loader::LoadedImage& img, const RunnerConfig& cfg);

struct ImageHookRegistration {
    explicit ImageHookRegistration(ImageHook hook) { register_image_hook(hook); }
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

// A log the game writes by itself, copied into the runtime's log while it grows: every different line once (an error
// repeated every frame comes once), up to a limit, and what is left at the process's end. `tag` is the lines' log tag.
// One file per run; a second call is ignored.
void copy_game_log(const std::string& path, const char* tag);

}  // namespace machlator::game
