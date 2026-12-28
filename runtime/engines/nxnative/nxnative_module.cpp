// Apps packed by nxnative: the runtime starts the game's program (dmhost) in place of the shell in front of it
// (nxnative_launch.hpp says why), and gives that program what it takes for granted on a Mac:
//
//  - It maps the game's rewritten code itself, and that code reads the Mac's thread register (TPIDRRO_EL0): the reads
//    are patched when the program makes the memory executable, as those of a mapped image are. So is pointer signing with
//    the key IA, which a console and a Mac do not change from thread to thread (pac_a_key.hpp).
//  - It finds out what the game wrote by making pages read-only and taking the fault, wherever the write came from (its
//    own code, the game's, the C library's memcpy): faults go to its handler first.
//  - The GPU works in the game's own memory (newBufferWithBytesNoCopy over the game's memory pools): such a pool moves
//    into memory both see, at the address it has (metal_runtime_shared_memory.inl).
//  - It draws with Metal 4 only (metal_runtime_mtl4.inl).
//  - It is built with ARC, and what it no longer needs goes through the -dealloc of its own classes: a texture's heap goes
//    back to the ones for reuse there, the residency set forgets it, a texture's upload memory is given back
//    (objc::set_arc_program). Until 0.5.68 none of that ran: Mario Kart 8, whose targets change size with nearly every
//    frame, had 2700 heaps and 4.6 GB of targets after two minutes, and Android ended it.
//  - Its movies come without the neural network that touches them up (nxnative_movies.hpp).
//
// The first start of such an app in a log: 2026-12-22, the shell ended with exit(1). Started directly the same day, dmhost
// came as far as the game's first call of the graphics and stopped itself for want of Metal 4.

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include "../../core/logger.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../darwin/thread_placement.hpp"
#include "../../game/cpu_compat.hpp"
#include "../../game/engine_module.hpp"
#include "../../game/stub_pool.hpp"
#include "../../objc/objc_runtime.hpp"
#include "nxnative_launch.hpp"
#include "nxnative_movies.hpp"

namespace machlator::engines::nxnative {
namespace {

constexpr const char* kTag = "MLR_NXNATIVE";

void make_folders(const std::string& path) {
    for (size_t at = path.find('/', 1); ; at = path.find('/', at + 1)) {
        const std::string part = path.substr(0, at);
        if (::mkdir(part.c_str(), 0755) != 0 && errno != EEXIST && at == std::string::npos) {
            MLR_LOGW(kTag, "Folder '%s' cannot be made (errno %d)", part.c_str(), errno);
        }
        if (at == std::string::npos) return;
    }
}

// Super Mario 3D All-Stars: the table of its programs, with this app's paths in it.
void write_programs_table(const std::string& contents, const std::string& support) {
    std::ifstream in(contents + "/Resources/dm/programs.tsv", std::ios::binary);
    if (!in) return;
    std::stringstream text;
    text << in.rdbuf();
    const std::string path = support + "/programs.tsv";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << fill_programs(text.str(), contents + "/Resources", contents, support);
    out.close();
    if (!out) {
        MLR_LOGW(kTag, "'%s' cannot be written", path.c_str());
        return;
    }
    ::setenv("DM_PROGRAMS", path.c_str(), 0);
}

bool start_program(const std::string& exe_path, game::StartProgram& out) {
    if (!is_shell(exe_path)) return false;
    const std::string contents = exe_path.substr(0, exe_path.rfind("/MacOS/"));
    const char* home = std::getenv("HOME");
    const LaunchPlan plan = plan_launch(contents, home ? home : "", [](const char* k) { return std::getenv(k); });
    if (!plan.ok) {
        MLR_LOGE(kTag, "An app packed by nxnative, but dmhost cannot be started directly: %s. Its shell runs instead "
                 "(it needs SwiftUI, which this runtime does not have)", plan.why.c_str());
        return false;
    }
    for (const std::string& f : plan.folders) make_folders(f);
    for (const auto& [key, value] : plan.env) {
        ::setenv(key.c_str(), value.c_str(), 1);  // the plan leaves out what was set already
        MLR_LOGI(kTag, "%s=%s", key.c_str(), value.c_str());
    }
    write_programs_table(contents, plan.cwd);
    if (::chdir(plan.cwd.c_str()) != 0) MLR_LOGW(kTag, "chdir('%s') failed (errno %d)", plan.cwd.c_str(), errno);
    MLR_LOGI(kTag, "An app packed by nxnative: %s (%s). Its shell only shows a settings window (SwiftUI) and starts "
             "dmhost: dmhost is started directly, with %zu variables of the env files and %zu settings of "
             "launcher.json. The player's own: %s/env.txt or the game's environment variables in the launcher",
             plan.name.c_str(), plan.title.c_str(), plan.from_files, plan.from_defaults, plan.cwd.c_str());

    // The threads a frame waits for that neither commit nor present: the game's own main thread (the program names its
    // threads after the game's: "0x1001 main thread") and the one that turns its command lists into Metal.
    darwin::placement::add_frame_prefix("0x1001 main");
    darwin::placement::add_frame_prefix("NVN queue repl");
    darwin::set_exec_memory_hook(&game::patch_memory_made_executable, &game::add_stub_room);
    darwin::set_guest_takes_page_faults(true);
    darwin::set_memory_pressure_events(true);  // it gives back idle textures and heaps then (DM_NVN_MEM_PRESSURE)
    const char* const objects = std::getenv("MACHLATOR_ENGINE_OBJECTS");
    const bool freed = !(objects && objects[0] == '0');
    objc::set_arc_program(freed);
    if (!freed) MLR_LOGW(kTag, "MACHLATOR_ENGINE_OBJECTS=0: the program's own objects are not freed, memory grows");
    const char* const made = std::getenv("MACHLATOR_FACTORY_OBJECTS");
    objc::set_fresh_objects_freed(!(made && made[0] == '0'));
    if (made && made[0] == '0') MLR_LOGW(kTag, "MACHLATOR_FACTORY_OBJECTS=0: data and texts made for the program are not freed, memory grows");
    // Its shaders are a console's, which count on not-a-number and the infinities, and it has them compiled as Relaxed.
    // Not through the variable: the runner has read it by now (up to 0.6.20 this set it, and nothing came of it).
    const char* const nan = std::getenv("MACHLATOR_HONEST_NAN");
    out.honest_nan = !(nan && nan[0] == '0');
    if (!out.honest_nan) MLR_LOGW(kTag, "MACHLATOR_HONEST_NAN=0: the driver may leave not-a-number and the infinities out of account");
    out.path = plan.program;
    out.argv = plan.argv;
    out.gpu_in_game_memory = true;
    out.metal4 = true;
    out.metal4_scaler = plan.metalfx;
    out.metal4_temporal = plan.dlss;
    if (!plan.dlss) MLR_LOGW(kTag, "MACHLATOR_METAL4_DLSS=0: DLSS pictures are enlarged bilinearly");
    // Its libraries are loaded when the game makes a program, its pipelines made at the first draw.
    const char* const ahead = std::getenv("MACHLATOR_SHADERS_AHEAD");
    out.shaders_ahead = !(ahead && ahead[0] == '0');
    if (!out.shaders_ahead) MLR_LOGW(kTag, "MACHLATOR_SHADERS_AHEAD=0: a shader is compiled at the first draw that needs it");
    // A console's kernel tells its group with the program, not in the shader. Every one dispatched in the runs of two games
    // had 32x1x1 (2026-12-22); another size is learnt from the dispatches, and costs one background build.
    out.thread_group[0] = 32;
    out.thread_group[1] = out.thread_group[2] = 1;
    // A console's game has no pipelines to make ahead: the program makes them out of the state of the draws it meets, some on
    // threads of its own, and the thread that turns the frame into Metal waits for those.
    out.pipelines_for_draws = true;
    // Its present thread asks for the drawable when the frame is recorded, and the game's next frame waits until the picture
    // before is reported shown.
    const char* const limit = std::getenv("MACHLATOR_LIMIT_AT_PRESENT");
    out.own_present_thread = !(limit && limit[0] == '0');
    if (!out.own_present_thread) MLR_LOGW(kTag, "MACHLATOR_LIMIT_AT_PRESENT=0: a frame rate limit is held in nextDrawable");
    const char* const network = std::getenv("MACHLATOR_MOVIE_NETWORK");
    if (network && network[0] == '1') MLR_LOGW(kTag, "MACHLATOR_MOVIE_NETWORK=1: movies go through the neural network");
    else out.library_stand_in = &plain_movie_kernels;
    return true;
}

game::StartProgramHookRegistration g_registration(&start_program);

}  // namespace
}  // namespace machlator::engines::nxnative
