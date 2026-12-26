#include "nxnative_launch.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <sstream>
#include <system_error>

#include "../../game/program_image.hpp"

namespace machlator::engines::nxnative {
namespace {

namespace fs = std::filesystem;

bool is_dir(const std::string& p) {
    std::error_code ec;
    return fs::is_directory(fs::path(p), ec);
}
bool is_file(const std::string& p) {
    std::error_code ec;
    return fs::is_regular_file(fs::path(p), ec);
}
bool exists(const std::string& p) {
    std::error_code ec;
    return fs::exists(fs::path(p), ec);
}
std::string read_text(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    if (f) s << f.rdbuf();
    return s.str();
}

// Data lies in signed bundles of Contents/PlugIns; older apps have it in Contents/Resources.
std::string in_plugin(const std::string& contents, const char* bundle, const char* name) {
    return contents + "/PlugIns/" + bundle + ".bundle/Contents/Resources/" + name;
}
// The folder `name`, where it is; `found` tells whether it is anywhere (the second place is returned when not).
std::string data_folder(const std::string& contents, const char* bundle, const char* name, bool& found) {
    const std::string nested = in_plugin(contents, bundle, name);
    if ((found = is_dir(nested))) return nested;
    const std::string plain = contents + "/Resources/" + name;
    found = is_dir(plain);
    return plain;
}

// A JSON reader for launcher.json: only what it takes to walk the text and to read strings.
class Json {
public:
    explicit Json(const std::string& t) : t_(t) {}

    char peek() {
        while (at_ < t_.size() && (t_[at_] == ' ' || t_[at_] == '\t' || t_[at_] == '\n' || t_[at_] == '\r')) ++at_;
        return at_ < t_.size() ? t_[at_] : '\0';
    }
    bool take(char c) {
        if (peek() != c) return false;
        ++at_;
        return true;
    }
    bool string(std::string& out) {
        out.clear();
        if (!take('"')) return false;
        while (at_ < t_.size()) {
            const char c = t_[at_++];
            if (c == '"') return true;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (at_ >= t_.size()) return false;
            const char e = t_[at_++];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && t_.compare(at_, 2, "\\u") == 0) {
                        at_ += 2;
                        uint32_t low = 0;
                        if (!hex4(low)) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + ((low - 0xDC00) & 0x3FF);
                    }
                    utf8(cp, out);
                    break;
                }
                default: out += e; break;  // \" \\ \/
            }
        }
        return false;
    }
    // Any value; `scalar` gets a string's, number's or word's text.
    bool value(std::string* scalar, int depth = 0) {
        if (depth > 32) return false;
        const char c = peek();
        if (c == '"') {
            std::string s;
            if (!string(s)) return false;
            if (scalar) *scalar = std::move(s);
            return true;
        }
        if (c == '{' || c == '[') {
            const char end = c == '{' ? '}' : ']';
            ++at_;
            if (take(end)) return true;
            do {
                if (c == '{') {
                    std::string key;
                    if (!string(key) || !take(':')) return false;
                }
                if (!value(nullptr, depth + 1)) return false;
            } while (take(','));
            return take(end);
        }
        const size_t from = at_;
        while (at_ < t_.size() && t_[at_] != ',' && t_[at_] != '}' && t_[at_] != ']' && t_[at_] > ' ') ++at_;
        if (at_ == from) return false;
        if (scalar) *scalar = t_.substr(from, at_ - from);
        return true;
    }

private:
    bool hex4(uint32_t& out) {
        if (at_ + 4 > t_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char h = t_[at_++];
            const int v = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
            if (v < 0) return false;
            out = out * 16 + static_cast<uint32_t>(v);
        }
        return true;
    }
    static void utf8(uint32_t cp, std::string& out) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    const std::string& t_;
    size_t at_ = 0;
};

// The variables as they will be: what is set already, then what the plan adds.
class Vars {
public:
    Vars(LaunchPlan& plan, const std::function<const char*(const char*)>& get) : plan_(plan), get_(get) {}

    const std::string* find(const std::string& key) {
        if (auto it = known_.find(key); it != known_.end()) return &it->second;
        const char* v = get_(key.c_str());
        return v ? &known_.emplace(key, v).first->second : nullptr;
    }
    bool set(const std::string& key, const std::string& value) {  // unless it is set
        if (find(key)) return false;
        replace(key, value);
        return true;
    }
    void replace(const std::string& key, const std::string& value) {
        known_[key] = value;
        plan_.env.emplace_back(key, value);
    }

private:
    LaunchPlan& plan_;
    const std::function<const char*(const char*)>& get_;
    std::map<std::string, std::string> known_;
};

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

}  // namespace

bool is_shell(const std::string& exe_path) {
    const size_t macos = exe_path.rfind("/Contents/MacOS/");
    if (macos == std::string::npos) return false;
    const std::string file = exe_path.substr(macos + sizeof("/Contents/MacOS/") - 1);
    if (file.empty() || file.find('/') != std::string::npos) return false;
    const std::string contents = exe_path.substr(0, macos) + "/Contents";
    return is_file(contents + "/MacOS/dmhost") && is_dir(contents + "/Resources/dm");
}

std::vector<std::pair<std::string, std::string>> setting_defaults(const std::string& json) {
    std::vector<std::pair<std::string, std::string>> out;
    Json j(json);
    if (!j.take('{')) return out;
    do {
        std::string key;
        if (!j.string(key) || !j.take(':')) return {};
        if (key != "settings" || j.peek() != '[') {
            if (!j.value(nullptr)) return {};
            continue;
        }
        j.take('[');
        if (j.take(']')) continue;
        do {
            if (!j.take('{')) return {};
            std::string env, def;
            bool has_default = false;
            if (!j.take('}')) {
                do {
                    std::string field;
                    if (!j.string(field) || !j.take(':')) return {};
                    std::string text;
                    const bool is_text = j.peek() == '"';
                    if (!j.value(&text)) return {};
                    if (field == "env" && is_text) env = text;
                    if (field == "default" && is_text) {
                        def = text;
                        has_default = true;
                    }
                } while (j.take(','));
                if (!j.take('}')) return {};
            }
            if (!env.empty() && has_default) out.emplace_back(env, def);
        } while (j.take(','));
        if (!j.take(']')) return {};
    } while (j.take(','));
    return j.take('}') ? out : std::vector<std::pair<std::string, std::string>>{};
}

std::vector<std::pair<std::string, std::string>> env_lines(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::string s = trim(line);
        const size_t eq = s.find('=');
        if (s.empty() || s[0] == '#' || eq == std::string::npos || eq == 0) continue;
        out.emplace_back(trim(s.substr(0, eq)), s.substr(eq + 1));
    }
    return out;
}

std::string fill_programs(const std::string& table, const std::string& resources, const std::string& contents,
                          const std::string& support) {
    std::string out;
    for (size_t i = 0; i < table.size(); ++i) {
        if (table[i] == '@' && i + 2 < table.size() && table[i + 2] == '@') {
            const char k = table[i + 1];
            const std::string* v = k == 'R' ? &resources : k == 'C' ? &contents : k == 'S' ? &support : nullptr;
            if (v) {
                out += *v;
                i += 2;
                continue;
            }
        }
        out += table[i];
    }
    return out;
}

LaunchPlan plan_launch(const std::string& contents, const std::string& home,
                       const std::function<const char*(const char*)>& get) {
    LaunchPlan p;
    const std::string res = contents + "/Resources", dm = res + "/dm";
    const std::string plist = read_text(contents + "/Info.plist");
    p.name = game::xml_plist_string(plist, "CFBundleName");
    p.title = game::xml_plist_string(plist, "DMTitleID");
    if (p.title.empty() || p.title.find('/') != std::string::npos) {
        p.why = "Contents/Info.plist names no title (DMTitleID)";
        return p;
    }
    if (home.empty()) {
        p.why = "no home folder";
        return p;
    }
    // The game's files: one packed image, or a folder (with the packer's marker file in it).
    std::string romfs;
    for (const std::string& f : {in_plugin(contents, "GameData", "romfs.img"), res + "/romfs.img"}) {
        if (romfs.empty() && is_file(f)) romfs = f;
    }
    if (romfs.empty()) {
        bool found = false;
        const std::string dir = data_folder(contents, "GameData", "romfs", found);
        const std::string marker = game::xml_plist_string(plist, "DMRomfsMarker");
        if (found && (marker.empty() || exists(dir + "/" + marker))) romfs = dir;
    }
    if (romfs.empty()) {
        p.why = "the game's files (romfs.img or the folder romfs) are not in the app";
        return p;
    }

    const std::string sup = home + "/Library/Application Support/nxnative/" + p.title;
    p.program = contents + "/MacOS/dmhost";
    p.argv = {p.program, dm};
    p.cwd = sup;
    p.folders = {sup, sup + "/save", sup + "/temp", home + "/Library/Logs/nxnative"};

    Vars vars(p, get);
    std::string file_keys;
    for (const std::string& file : {sup + "/env.txt", dm + "/env.txt"}) {
        for (const auto& [key, value] : env_lines(read_text(file))) {
            if (!vars.set(key, value)) continue;
            file_keys += (file_keys.empty() ? "" : " ") + key;
            ++p.from_files;
        }
    }
    vars.replace("DM_ENV_FILE_KEYS", file_keys);
    if (const std::string* save = vars.find("DM_SAVE"); !save || save->empty()) {
        vars.replace("DM_SAVE", sup + "/save");
    } else if ((*save)[0] != '/') {
        vars.replace("DM_SAVE", sup + "/" + std::string(*save));
    }
    for (const auto& [key, value] : setting_defaults(read_text(dm + "/launcher.json"))) {
        if (vars.set(key, value)) ++p.from_defaults;
    }

    // MetalFX's scaler is made with a Metal 4 compiler. This runtime's makes nothing else (offer_metal4_scaler), so the
    // program is told to build its pipelines without one, which is what it does anyway where there is none.
    const auto says = [&](const char* key, std::initializer_list<const char*> on) {
        const std::string* v = vars.find(key);
        return v && std::any_of(on.begin(), on.end(), [&](const char* s) { return *v == s; });
    };
    p.metalfx = (says("DM_PRESENT_UPSCALE", {"metalfx", "1"}) || says("DM_UPSCALER", {"metalfx"})) &&
                !says("MACHLATOR_METAL4_SCALER", {"0"});
    if (p.metalfx) vars.replace("DM_PSO_MTL4", "0");
    p.dlss = !says("MACHLATOR_METAL4_DLSS", {"0"});

    vars.set("DM_ROOT", sup);
    vars.set("DM_ROMFS", romfs);
    vars.set("DM_TEMP", sup + "/temp");
    vars.set("DM_ALBUM_DIR", home + "/Pictures/nxnative/" + p.title);
    vars.set("DM_SYSTEM_DIR", home + "/Library/Application Support/nxnative/system");
    bool found = false;
    vars.set("DM_MSL_DIR", data_folder(contents, "ShaderLibraries", "msl", found));
    vars.set("DM_FONT_DIR", dm + "/font");
    if (exists(dm + "/shader_map.tsv")) vars.set("DM_NVN_SHMAP", dm + "/shader_map.tsv");
    vars.set("DM_NVN_MISSING_KEYS", sup + "/shader_missing.txt");
    if (const std::string d = data_folder(contents, "AddOnContent", "aoc", found); found) vars.set("DM_AOC_DIR", d);
    if (const std::string mods = data_folder(contents, "Mods", "mods", found); found) {
        // In the folders' order, after the player's own.
        std::vector<std::string> names;
        std::error_code ec;
        for (fs::directory_iterator it(fs::path(mods), ec), end; !ec && it != end; it.increment(ec)) {
            const std::string n = it->path().filename().string();
            if (!n.empty() && n[0] != '.' && is_dir(mods + "/" + n)) names.push_back(n);
        }
        std::sort(names.begin(), names.end());
        const std::string* own = vars.find("DM_ROMFS_OVERLAY");
        std::string all = own ? *own : std::string();
        for (const std::string& n : names) all += (all.empty() ? "" : ":") + mods + "/" + n;
        if (!names.empty()) vars.replace("DM_ROMFS_OVERLAY", all);
    }
    if (const std::string d = data_folder(contents, "PipelineArchive", "pso", found); found) vars.set("DM_PSO_BUNDLE", d);
    if (const std::string d = data_folder(contents, "GameDataPrograms", "romfs_programs", found); found) {
        vars.set("DM_ROMFS_PROGRAMS", d);
    }
    if (is_file(res + "/control.nacp")) vars.set("DM_CONTROL_NACP", res + "/control.nacp");
    if (is_dir(res + "/html")) vars.set("DM_HTML", res + "/html");
    if (const std::string lang = game::xml_plist_string(plist, "DMLanguage"); !lang.empty()) vars.set("DM_LANG", lang);
    vars.set("DM_WINDOW", "1");
    vars.set("DM_AUDIO", "1");
    // Not the shell's: one GPU buffer per memory pool. The program otherwise covers a large pool with overlapping
    // buffers, and the runtime can give the GPU a piece of the game's own memory only once (metal shared memory).
    vars.set("DM_NVN_POOL_CHUNKS", "0");
    // Its own present thread instead of CAMetalDisplayLink, which this runtime does not have: with the link asked for and
    // none made, the layer stays with a link that never calls, and no picture is ever shown.
    vars.set("DM_PRESENT_LINK", "0");
    // Passes put together by drawing into another layer or another target than the shader names (a vertex amplification view
    // mapping, a colour attachment map): neither exists here, so each pass stays as the game made it.
    vars.set("DM_NVN_SLICE_MERGE", "0");
    vars.set("DM_NVN_LEVEL_GROUP", "0");
    vars.set("DM_NVN_FACE_SPLIT", "0");
    // What a draw's vertex shader wrote may be fetched as vertices after the game's barrier: that needs a new pass here.
    vars.set("DM_NVN_VBAR_PASS", "0");
    // Its thread that keeps a Mac's GPU busy so that the clock stays up: on a phone that is only heat.
    vars.set("DM_GPU_KEEP", "0");
    // It keeps finished parts of a frame back while the GPU still works on the part before, against a stall of Apple's kernel
    // when command buffers queue up. Here the GPU then stood idle until the program had seen that it was: 37 % of the time
    // in a race of Mario Kart 8 (log of 2026-12-22, 184538). Every part goes to the GPU as soon as it is recorded.
    vars.set("DM_NVN_CUT_BUSY", "0");
    vars.set("DM_NVN_SUB_MERGE", "0");
    // Gives back what no frame needs at the first warning, as on an iPhone: a phone has no swap to speak of.
    vars.set("DM_NVN_MEM_PRESSURE", "1");
    p.ok = true;
    return p;
}

}  // namespace machlator::engines::nxnative
