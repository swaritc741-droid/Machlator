// GoogleTest tests of runtime/engines/nxnative/nxnative_launch.cpp: what the runtime prepares in place of the shell of
// an app packed by nxnative. Run on the PC by run_nxnative_launch_test.py (in an empty folder of its own).

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "engines/nxnative/nxnative_launch.hpp"

using namespace machlator::engines::nxnative;
namespace fs = std::filesystem;

namespace {

void put(const std::string& path, const std::string& text = "x") {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

const char* kPlist =
    "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>\n<key>CFBundleName</key>\n<string>Some Game</string>\n"
    "<key>DMTitleID</key>\n<string>0100000000001000</string>\n<key>DMLanguage</key><string>ru</string>\n</dict></plist>";

const char* kSettings = R"({
 "schema": 1, "game": "some", "extra": {"deep": [1, -2.5e3, {"a": null}, []], "yes": true},
 "settings": [
  {"env": "DM_RES", "kind": "choice", "label": "Resolution \"x\"", "options": [["1", "one"], ["2", "two"]], "default": "2"},
  {"env": "DM_VSYNC", "kind": "toggle", "note": "\u0422\ud83d\ude00", "default": "1", "on": "1", "off": "0"},
  {"env": "DM_NO_DEFAULT", "kind": "text"},
  {"env": "DM_MINE", "default": "app"},
  {"env": "DM_FROM_FILE", "default": "app"},
  {"env": "DM_EMPTY", "default": ""}
 ], "after": 3
})";

struct App {
    std::string root, contents, home;
    std::map<std::string, std::string> env;

    explicit App(const std::string& name) {
        root = (fs::current_path() / name).generic_string();
        fs::remove_all(root);
        contents = root + "/Some.app/Contents";
        home = root + "/home";
        put(contents + "/MacOS/some");
        put(contents + "/MacOS/dmhost");
        put(contents + "/Info.plist", kPlist);
        put(contents + "/Resources/dm/launcher.json", kSettings);
        put(contents + "/PlugIns/GameData.bundle/Contents/Resources/romfs.img");
    }
    LaunchPlan plan() {
        return plan_launch(contents, home, [this](const char* k) -> const char* {
            auto it = env.find(k);
            return it == env.end() ? nullptr : it->second.c_str();
        });
    }
};

// The plan's variables as the program will see them (the last one wins).
std::map<std::string, std::string> as_map(const App& a, const LaunchPlan& p) {
    std::map<std::string, std::string> m = a.env;
    for (const auto& [k, v] : p.env) m[k] = v;
    return m;
}

TEST(NxLaunch, RecognisesTheShell) {
    App a("shell");
    EXPECT_TRUE(is_shell(a.contents + "/MacOS/some"));
    EXPECT_TRUE(is_shell(a.contents + "/MacOS/dmhost"));        // the program itself, chosen in the launcher
    EXPECT_FALSE(is_shell(a.contents + "/MacOS/sub/some"));
    EXPECT_FALSE(is_shell(a.root + "/some"));
    fs::remove(a.contents + "/MacOS/dmhost");
    EXPECT_FALSE(is_shell(a.contents + "/MacOS/some"));
}

TEST(NxLaunch, DefaultsOfTheSettings) {
    const auto d = setting_defaults(kSettings);
    ASSERT_EQ(d.size(), 5u);
    EXPECT_EQ(d[0], (std::pair<std::string, std::string>{"DM_RES", "2"}));
    EXPECT_EQ(d[1], (std::pair<std::string, std::string>{"DM_VSYNC", "1"}));
    EXPECT_EQ(d[4], (std::pair<std::string, std::string>{"DM_EMPTY", ""}));
    EXPECT_TRUE(setting_defaults("").empty());
    EXPECT_TRUE(setting_defaults("{\"settings\": [{\"env\": \"A\", \"default\": \"1\"}").empty());  // cut off
    EXPECT_TRUE(setting_defaults("{\"settings\": []}").empty());
    EXPECT_TRUE(setting_defaults("{\"settings\": {\"env\": \"A\"}}").empty());
    EXPECT_TRUE(setting_defaults(std::string(100, '[')).empty());
}

TEST(NxLaunch, EnvFileLines) {
    const auto l = env_lines("# comment\n  A = 1 \r\nB=x=y\n=no\nnone\n\n  # C=1\nD=\n");
    ASSERT_EQ(l.size(), 3u);
    EXPECT_EQ(l[0], (std::pair<std::string, std::string>{"A", " 1"}));  // the shell keeps the blank after '=' too
    EXPECT_EQ(l[1], (std::pair<std::string, std::string>{"B", "x=y"}));
    EXPECT_EQ(l[2], (std::pair<std::string, std::string>{"D", ""}));
}

TEST(NxLaunch, OrderOfTheSources) {
    App a("order");
    const std::string sup = a.home + "/Library/Application Support/nxnative/0100000000001000";
    a.env = {{"DM_MINE", "player"}, {"DM_WINDOW", "0"}};
    put(sup + "/env.txt", "DM_FROM_FILE=player file\nDM_MINE=no\n");
    put(a.contents + "/Resources/dm/env.txt", "DM_FROM_FILE=no\nDM_APP_FILE=app file\n");
    const LaunchPlan p = a.plan();
    ASSERT_TRUE(p.ok) << p.why;
    auto m = as_map(a, p);
    EXPECT_EQ(m["DM_MINE"], "player");
    EXPECT_EQ(m["DM_WINDOW"], "0");
    EXPECT_EQ(m["DM_FROM_FILE"], "player file");
    EXPECT_EQ(m["DM_APP_FILE"], "app file");
    EXPECT_EQ(m["DM_ENV_FILE_KEYS"], "DM_FROM_FILE DM_APP_FILE");
    EXPECT_EQ(m["DM_RES"], "2");
    EXPECT_EQ(m.count("DM_NO_DEFAULT"), 0u);
    EXPECT_EQ(p.from_files, 2u);
    EXPECT_EQ(p.from_defaults, 3u);  // DM_RES, DM_VSYNC, DM_EMPTY
}

TEST(NxLaunch, MetalFxOnlyWhenChosen) {
    App a("metalfx");
    const std::string file = a.home + "/Library/Application Support/nxnative/0100000000001000/env.txt";
    EXPECT_FALSE(a.plan().metalfx);
    EXPECT_EQ(as_map(a, a.plan()).count("DM_PSO_MTL4"), 0u);
    put(file, "DM_PRESENT_UPSCALE=off\nDM_UPSCALER=game\n");
    EXPECT_FALSE(a.plan().metalfx);
    for (const char* text : {"DM_PRESENT_UPSCALE=metalfx\n", "DM_PRESENT_UPSCALE=1\n", "DM_UPSCALER=metalfx\n",
                             "DM_UPSCALER=metalfx\nDM_PSO_MTL4=1\n"}) {
        put(file, text);
        EXPECT_TRUE(a.plan().metalfx) << text;
        EXPECT_EQ(as_map(a, a.plan())["DM_PSO_MTL4"], "0") << text;  // the compiler is the scaler's alone
    }
    a.env = {{"DM_UPSCALER", "game"}};  // the launcher's own variables go first
    EXPECT_FALSE(a.plan().metalfx);
    a.env = {{"MACHLATOR_METAL4_SCALER", "0"}};  // the switch
    const LaunchPlan off = a.plan();
    EXPECT_FALSE(off.metalfx);
    EXPECT_EQ(as_map(a, off)["DM_PSO_MTL4"], "1");  // as the player's file has it
}

TEST(NxLaunch, DlssThroughMetalFx) {
    App a("dlss");
    EXPECT_TRUE(a.plan().dlss);
    EXPECT_EQ(as_map(a, a.plan()).count("DM_PSO_MTL4"), 0u);  // the program's way to its pipelines is left alone
    a.env = {{"MACHLATOR_METAL4_DLSS", "0"}};
    EXPECT_FALSE(a.plan().dlss);
}

TEST(NxLaunch, FoldersAndProgram) {
    App a("folders");
    put(a.contents + "/PlugIns/ShaderLibraries.bundle/Contents/Resources/msl/a.metallib");
    put(a.contents + "/Resources/pso/index");
    put(a.contents + "/Resources/dm/shader_map.tsv");
    put(a.contents + "/Resources/control.nacp");
    const LaunchPlan p = a.plan();
    ASSERT_TRUE(p.ok) << p.why;
    const std::string sup = a.home + "/Library/Application Support/nxnative/0100000000001000";
    EXPECT_EQ(p.program, a.contents + "/MacOS/dmhost");
    ASSERT_EQ(p.argv.size(), 2u);
    EXPECT_EQ(p.argv[1], a.contents + "/Resources/dm");
    EXPECT_EQ(p.cwd, sup);
    EXPECT_EQ(p.name, "Some Game");
    auto m = as_map(a, p);
    EXPECT_EQ(m["DM_ROOT"], sup);
    EXPECT_EQ(m["DM_SAVE"], sup + "/save");
    EXPECT_EQ(m["DM_ROMFS"], a.contents + "/PlugIns/GameData.bundle/Contents/Resources/romfs.img");
    EXPECT_EQ(m["DM_MSL_DIR"], a.contents + "/PlugIns/ShaderLibraries.bundle/Contents/Resources/msl");
    EXPECT_EQ(m["DM_PSO_BUNDLE"], a.contents + "/Resources/pso");
    EXPECT_EQ(m["DM_NVN_SHMAP"], a.contents + "/Resources/dm/shader_map.tsv");
    EXPECT_EQ(m["DM_CONTROL_NACP"], a.contents + "/Resources/control.nacp");
    EXPECT_EQ(m["DM_LANG"], "ru");
    EXPECT_EQ(m["DM_AUDIO"], "1");
    for (const char* off : {"DM_NVN_SLICE_MERGE", "DM_NVN_LEVEL_GROUP", "DM_NVN_FACE_SPLIT", "DM_NVN_VBAR_PASS", "DM_GPU_KEEP",
                            "DM_NVN_CUT_BUSY", "DM_NVN_SUB_MERGE"}) {
        EXPECT_EQ(m[off], "0") << off;
    }
    EXPECT_EQ(m.count("DM_AOC_DIR"), 0u);
    EXPECT_EQ(m.count("DM_HTML"), 0u);
    EXPECT_EQ(m.count("DM_ROMFS_OVERLAY"), 0u);
}

TEST(NxLaunch, SaveFolderAndMods) {
    App a("save");
    const std::string sup = a.home + "/Library/Application Support/nxnative/0100000000001000";
    const std::string mods = a.contents + "/Resources/mods";
    put(mods + "/002/f");
    put(mods + "/001/f");
    put(mods + "/.hidden/f");
    put(mods + "/file");
    a.env = {{"DM_SAVE", "other"}, {"DM_ROMFS_OVERLAY", "/mine"}};
    auto m = as_map(a, a.plan());
    EXPECT_EQ(m["DM_SAVE"], sup + "/other");
    EXPECT_EQ(m["DM_ROMFS_OVERLAY"], "/mine:" + mods + "/001:" + mods + "/002");
    a.env = {{"DM_SAVE", "/full/path"}};
    m = as_map(a, a.plan());
    EXPECT_EQ(m["DM_SAVE"], "/full/path");
    EXPECT_EQ(m["DM_ROMFS_OVERLAY"], mods + "/001:" + mods + "/002");
}

TEST(NxLaunch, SaysWhatIsMissing) {
    App a("missing");
    fs::remove_all(a.contents + "/PlugIns");
    EXPECT_FALSE(a.plan().ok);
    EXPECT_NE(a.plan().why.find("romfs"), std::string::npos);
    put(a.contents + "/Resources/romfs/data");  // an older app: a plain folder
    const LaunchPlan p = a.plan();
    ASSERT_TRUE(p.ok) << p.why;
    EXPECT_EQ(as_map(a, p)["DM_ROMFS"], a.contents + "/Resources/romfs");
    put(a.contents + "/Info.plist", "<plist><dict></dict></plist>");
    EXPECT_FALSE(a.plan().ok);
}

TEST(NxLaunch, ProgramsTable) {
    EXPECT_EQ(fill_programs("a\t@R@/x\t@C@\n@S@/y @Z@ m@il @R", "/res", "/con", "/sup"),
              "a\t/res/x\t/con\n/sup/y @Z@ m@il @R");
}

}  // namespace
