// Writes a Steam appinfo.vdf (version 29: keys named through a string table) for app 1 with the Steam Cloud rules
// cloud_test.sh imports and syncs Windows saves by: fake_appinfo <file>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace {
std::vector<std::string> names;
std::string kv;

void u32(std::string& out, uint32_t v) { out.append(reinterpret_cast<const char*>(&v), 4); }
void key(uint8_t type, const std::string& k) {
    kv.push_back(static_cast<char>(type));
    uint32_t i = 0;
    while (i < names.size() && names[i] != k) ++i;
    if (i == names.size()) names.push_back(k);
    u32(kv, i);
}
void str(const std::string& k, const std::string& v) {
    key(1, k);
    kv += v;
    kv.push_back('\0');
}
void open(const std::string& k) { key(0, k); }
void close() { kv.push_back('\x08'); }
void fields(std::initializer_list<std::pair<const char*, const char*>> f) {
    for (const auto& [k, v] : f) str(k, v);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    open("appinfo");
    open("ufs");
    open("savefiles");
    open("0");  // a Unity game: per-account folder, top level only, its Mac home elsewhere (a transform with a token)
    fields({{"root", "WinAppDataLocalLow"}, {"path", "Team Cherry/Game/{Steam3AccountID}"}, {"pattern", "*.dat"}});
    close();
    open("1");  // a Feral port: Windows separators, its saves in Application Support
    fields({{"root", "WinMyDocuments"}, {"path", "My Games\\Game\\Saves"}, {"pattern", "*.*"}, {"recursive", "1"}});
    close();
    open("2");  // a rule whose Mac path would leave the home
    fields({{"root", "WinAppDataRoaming"}, {"path", "Escape"}, {"pattern", "*"}});
    close();
    open("3");  // CrossCode's shape: the root itself as ".", the Mac folder by addpath with the account's 64-bit ID
    fields({{"root", "WinAppDataLocal"}, {"path", "."}, {"pattern", "cc.sav*"}});
    open("platforms");
    str("1", "all");
    close();
    close();
    open("4");  // settings Steam keeps to Windows
    fields({{"root", "WinAppDataLocal"}, {"path", "Settings"}, {"pattern", "*"}});
    open("platforms");
    str("1", "Windows");
    close();
    close();
    open("5");  // a root that would leave Steam's Auto-Cloud folder
    fields({{"root", "WinAppDataLocal/../.."}, {"path", "esc"}, {"pattern", "*"}});
    close();
    open("6");  // Cult of the Lamb's shape: the install folder, placed elsewhere on each system by an override
    fields({{"root", "gameinstall"}, {"path", "saves"}, {"pattern", "*.json"}});
    open("platforms");
    str("1", "Windows");
    str("2", "MacOS");
    close();
    close();
    open("7");  // a root the game gives no Mac place
    fields({{"root", "WinSavedGames"}, {"path", "NoMac"}, {"pattern", "*"}});
    close();
    open("8");  // The Drifter's shape: files at the root, put in a folder by a transform with an empty `find`
    fields({{"root", "WinMyPictures"}, {"path", ""}, {"pattern", "*.sav"}});
    close();
    open("9");  // an empty `find` with a path below the root: unknown, left out
    fields({{"root", "WinMyVideos"}, {"path", "sub"}, {"pattern", "*"}});
    close();
    open("10");  // two rules that can name the same file: the second is left out of the two-way sync
    fields({{"root", "WinMyMusic"}, {"path", "Over"}, {"pattern", "*.sav"}});
    close();
    open("11");
    fields({{"root", "WinMyMusic"}, {"path", "Over"}, {"pattern", "slot*"}});
    close();
    close();
    open("rootoverrides");
    open("0");
    fields({{"root", "WinAppDataLocalLow"}, {"os", "MacOS"}, {"oscompare", "="}, {"useinstead", "MacHome"}});
    open("pathtransforms");
    open("0");
    fields({{"find", "Team Cherry/Game/{Steam3AccountID}"},
            {"replace", "/Library/Application Support/unity.Team-Cherry.Game/{Steam3AccountID}"}});
    close();
    close();
    close();
    open("1");
    fields({{"root", "WinMyDocuments"}, {"os", "macos"}, {"oscompare", "="}, {"useinstead", "MacAppSupport"},
            {"addpath", "Feral/Game"}});
    open("pathtransforms");
    open("0");
    fields({{"find", "My Games\\Game\\"}, {"replace", ""}});
    close();
    close();
    close();
    open("2");
    fields({{"root", "WinAppDataRoaming"}, {"os", "MacOS"}, {"oscompare", "="}, {"useinstead", "MacHome"},
            {"addpath", "../../outside"}});
    close();
    open("3");
    fields({{"root", "WinAppDataLocal"}, {"os", "MacOS"}, {"oscompare", "="}, {"useinstead", "MacAppSupport"},
            {"addpath", "CrossCode/{64BitSteamID}"}});
    close();
    open("4");
    fields({{"root", "WinAppDataLocal/../.."}, {"os", "MacOS"}, {"oscompare", "="}, {"useinstead", "MacHome"},
            {"addpath", "rootesc"}});
    close();
    open("5");
    fields({{"root", "gameinstall"}, {"os", "Windows"}, {"oscompare", "="}, {"useinstead", "WinAppDataLocalLow"}});
    close();
    open("6");
    fields({{"root", "gameinstall"}, {"os", "MacOS"}, {"oscompare", "="}, {"useinstead", "MacAppSupport"}});
    open("pathtransforms");
    open("0");
    fields({{"find", "saves"}, {"replace", "Massive Monster/Cult/saves"}});
    close();
    close();
    close();
    open("7");
    fields({{"root", "WinSavedGames"}, {"os", "Linux"}, {"oscompare", "="}, {"useinstead", "LinuxHome"}});
    close();
    open("8");
    fields({{"root", "WinMyPictures"}, {"os", "MacOS"}, {"oscompare", "="}, {"useinstead", "MacAppSupport"}});
    open("pathtransforms");
    open("0");
    fields({{"find", ""}, {"replace", "com.example.Drifter"}});
    close();
    close();
    close();
    open("9");
    fields({{"root", "WinMyVideos"}, {"os", "MacOS"}, {"oscompare", "="}, {"useinstead", "MacAppSupport"}});
    open("pathtransforms");
    open("0");
    fields({{"find", ""}, {"replace", "Unknown"}});
    close();
    close();
    close();
    open("10");
    fields({{"root", "WinMyMusic"}, {"os", "MacOS"}, {"oscompare", "="}, {"useinstead", "MacAppSupport"}});
    close();
    close();
    close();
    close();
    close();

    std::string out;
    u32(out, 0x07564429);
    u32(out, 1);  // universe
    std::string entry;
    u32(entry, 1);  // app id
    u32(entry, static_cast<uint32_t>(60 + kv.size()));
    entry.append(60, '\0');  // info state, last update, access token, sha1, change number, binary sha1
    entry += kv;
    const uint64_t table = 16 + entry.size() + 4;
    out.append(reinterpret_cast<const char*>(&table), 8);
    out += entry;
    u32(out, 0);  // end of the apps
    u32(out, static_cast<uint32_t>(names.size()));
    for (const std::string& n : names) out.append(n.c_str(), n.size() + 1);
    std::ofstream(argv[1], std::ios::binary).write(out.data(), static_cast<std::streamsize>(out.size()));
    return 0;
}
