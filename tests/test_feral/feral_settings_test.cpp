// The settings file of a game Feral Interactive brought to the Mac (runtime/engines/feral/feral_settings.hpp): what the
// runtime writes into it before the game's first start and later. The texts are made up here.
#include <cstdio>

#include <cstring>

#include "engines/feral/feral_settings.hpp"
#include "engines/feral/glacier_resources.hpp"

using namespace machlator::engines::feral;

static int g_failed = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_failed += !ok;
}
static bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }
static size_t count(const std::string& text, const std::string& part) {
    size_t n = 0;
    for (size_t at = 0; (at = text.find(part, at)) != std::string::npos; at += part.size()) ++n;
    return n;
}

// Resources laid out as Glacier's lie in memory: the scene needs a and b, both need c, which did not load; b needs nothing where d
// should be.
static void resources_that_failed() {
    struct Ref {
        uint32_t to[2], more[2], flags;
    };
    struct Resource {
        uint64_t first, number;
        uint8_t state, flags[3];
        char type[4];
        uint64_t last_use, counts;
        const Ref* refs;
        uint32_t n, room;
    };
    static_assert(sizeof(Ref) == 0x14 && sizeof(Resource) == 0x38);
    const auto to = [](const Resource* r) {
        Ref x{};
        std::memcpy(x.to, &r, sizeof(r));
        x.flags = 0x80000000;
        return x;
    };
    static Resource c{0, 0xC, 3, {}, {'T', 'X', 'E', 'T'}, 0, 0, nullptr, 0, 0}, good{0, 0xD, 4, {}, {'E', 'T', 'A', 'M'}, 0, 0, nullptr, 0, 0};
    static Resource waiting{0, 0xE, 1, {}, {'M', 'I', 'R', 'P'}, 0, 0, nullptr, 0, 0};
    static const Ref of_a[] = {to(&good), to(&c)}, of_b[] = {to(&c), to(nullptr)}, of_e[] = {to(&good), to(nullptr), to(&waiting)};
    static Resource a{0, 0xA, 3, {}, {'P', 'M', 'E', 'T'}, 0, 0, of_a, 2, 2}, b{0, 0xB, 3, {}, {'P', 'M', 'E', 'T'}, 0, 0, of_b, 2, 2};
    static Resource e{0, 0xF, 3, {}, {'U', 'L', 'B', 'T'}, 0, 0, of_e, 3, 3};
    static const Ref of_scene[] = {to(&a), to(&b), to(&good), to(&e)};
    static Resource scene{0, 1, 3, {}, {'P', 'M', 'E', 'T'}, 0, 0, of_scene, 4, 4};
    const auto read = [](void* into, uint64_t from, size_t n) {
        std::memcpy(into, reinterpret_cast<const void*>(from), n);
        return true;
    };
    const auto at = [](const Resource& r) { return reinterpret_cast<uint64_t>(&r); };
    const std::vector<std::string> l = failed_glacier_resources(read, {at(scene)});
    check(l.size() == 3 && l[0] == "of 5 looked at failed: TBLU 1, TEMP 3, TEXT 1; the first to fail: TBLU 1, TEXT 1", "what failed below a scene");
    check(l.size() == 3 && has(l[1], "TBLU 000000000000000f, needed by TEMP 0000000000000001, 3 references; not loaded: [1: nothing, flags 80000000]") &&
              has(l[1], "[2: PRIM 000000000000000e in state 1]"), "a resource that lacks one it needs");
    check(l.size() == 3 && l[2] == "TEXT 000000000000000c, needed by TEMP 000000000000000a, 0 references", "a resource that failed by itself, once");
    const std::vector<std::string> none{"of 0 looked at failed: none; the first to fail: none"};
    check(failed_glacier_resources([](void*, uint64_t, size_t) { return false; }, {at(scene)}) == none && failed_glacier_resources(read, {0x33}) == none,
          "nothing to read there");

    // The whole table, and a scene no library has: a resource without a type.
    static Resource lost{0, 0x77, 3, {}, {}, 0, 0, nullptr, 0, 0}, library{0, 0x99, 4, {}, {'B', 'I', 'L', 'H'}, 0, 0, nullptr, 0, 0};
    struct Same {
        int32_t size, count;
        const void* where;
    };
    struct Two {
        uint8_t taken[2];
        uint8_t at[16];
    };
    static Two of_one{{0, 1}, {}}, of_two{{1, 1}, {}};
    const Resource* p[] = {&lost, &c, &library};
    std::memcpy(of_one.at + 8, &p[0], 8);
    std::memcpy(of_two.at, &p[1], 16);
    static Same one{2, 1, &of_one}, two{2, 2, &of_two};
    static uint8_t places[4 + 4 * 16] = {1, 0, 0, 3};
    const Same* s[] = {&one, &two};
    std::memcpy(places + 4 + 8, &s[0], 8);
    std::memcpy(places + 4 + 3 * 16 + 8, &s[1], 8);
    static struct {
        int32_t begin, size, count, pad;
        const void* where;
    } table{0, 4, 2, 0, places};
    const std::vector<uint64_t> all = all_glacier_resources(read, reinterpret_cast<uint64_t>(&table));
    check(all.size() == 3 && all[0] == at(lost) && all[1] == at(c) && all[2] == at(library), "every resource in the table");
    table.size = 3;
    check(all_glacier_resources(read, reinterpret_cast<uint64_t>(&table)).empty(), "a size that is none");
    table.size = 4;

    static char path[200] = "assembly:/scenes/some/place.entity";
    static uint64_t asked[12] = {0x22, 0, 0x77};
    const char* const text = path;
    std::memcpy(&asked[1], &text, 8);
    static const void* params[3] = {nullptr, nullptr, asked};
    static uint64_t of_library[30] = {};
    of_library[0xe8 / 8] = at(library);
    static struct {
        const void* where;
        uint32_t count;
        int32_t room;
    } libraries{of_library, 1, -1};
    constexpr uint64_t kSlide = 0x5000;
    static uint64_t command[12] = {0x1052e5138 + kSlide, reinterpret_cast<uint64_t>(params)};
    command[11] = at(lost);
    const auto placed = [&](void* into, uint64_t from, size_t n) {  // two objects at the addresses they have in the game
        if (from >= 0x10701f718 + kSlide && from < 0x10701f718 + kSlide + sizeof(table)) {
            std::memcpy(into, reinterpret_cast<const uint8_t*>(&table) + (from - 0x10701f718 - kSlide), n);
        } else if (from >= 0x10701fe48 + kSlide && from < 0x10701fe48 + kSlide + sizeof(libraries)) {
            std::memcpy(into, reinterpret_cast<const uint8_t*>(&libraries) + (from - 0x10701fe48 - kSlide), n);
        } else {
            std::memcpy(into, reinterpret_cast<const void*>(from), n);
        }
        return true;
    };
    const std::vector<std::string> d = scene_that_failed(placed, reinterpret_cast<uint64_t>(command));
    check(d.size() == 6 && d[0] == "ZPreloadResourceSceneCommand, its resource (in no library) 0000000000000077 in state 3, 0 references", "the scene's own resource");
    check(d.size() == 6 && d[1].starts_with("asked for: 22 'assembly:/scenes/some/place.entity' 77 0"), "what it was asked for");
    check(d.size() == 6 && d[2] == "1 libraries: HLIB 0000000000000099", "the libraries there are");
    check(d.size() == 6 && d[3] == "of 3 looked at failed: (in no library) 1, TEXT 1; the first to fail: (in no library) 1, TEXT 1", "all that failed");
    command[0] = 0x123456;
    const std::vector<std::string> other = scene_that_failed(placed, reinterpret_cast<uint64_t>(command));
    check(other.size() == 4 && other[0].starts_with("an object of another kind") && other[3] == "(in no library) 0000000000000077, 0 references",
          "a scene of a kind not known: what is below it");
}

int main() {
    resources_that_failed();
    std::string t = empty_settings("Some Maker", "Some Game");
    check(t.starts_with("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<registry>\n") && t.ends_with("</registry>\n"), "a file for a game without one");
    check(count(t, "<key ") == 5 && count(t, "</key>") == 5, "its keys closed");
    check(has(t, "                    <key name=\"Setup\">\n                    </key>\n"), "the last of them empty");
    check(t.find("\"Some Maker\"") < t.find("\"Some Game\""), "the game inside its maker's key");

    check(set_number(t, "First", 1) && set_number(t, "Second", 0), "two values put in");
    check(has(t, "<key name=\"Setup\">\n                        <value name=\"Second\" type=\"integer\">0</value>\n"
                 "                        <value name=\"First\" type=\"integer\">1</value>\n                    </key>"),
          "each on a line of its own, set in as the game does");
    const std::string before = t;
    check(set_number(t, "First", 1) && t == before, "the same value again changes nothing");
    check(set_number(t, "First", 25) && has(t, "\"First\" type=\"integer\">25</value>") && count(t, "\"First\"") == 1, "another value takes its place");

    std::string other = "<registry>\n    <key name=\"Setup\">\n    </key>\n    <key name=\"More\">\n"
                        "        <value name=\"First\" type=\"integer\">7</value>\n    </key>\n</registry>\n";
    check(set_number(other, "First", 1) && has(other, ">7</value>") && has(other, "\"First\" type=\"integer\">1</value>"),
          "a value of the same name in another key is left alone");
    std::string none = "<registry>\n</registry>\n";
    check(!set_number(none, "First", 1) && none == "<registry>\n</registry>\n", "a file without the key stays as it is");
    std::string broken = "<key name=\"Setup\"><value name=\"First\" type=\"integer\">1";
    const std::string was = broken;
    check(!set_number(broken, "First", 2) && broken == was, "and so does a broken one");

    std::string size = empty_settings("Some Maker", "Some Game");
    check(set_number(size, "ScreenW", 1600) && set_number(size, "ScreenH", 900) && set_number(size, "Volume", 7) &&
              without_options_window(size, 1920, 1080),
          "the options window's part");
    check(has(size, "\"GameOptionsDialogShown\" type=\"integer\">1<") && has(size, "\"GameOptionsDialogShouldShow\" type=\"integer\">0<"),
          "the window stays away");
    check(has(size, "\"ScreenW\" type=\"integer\">1920<") && has(size, "\"ScreenH\" type=\"integer\">1080<") && count(size, "\"ScreenW\"") == 1,
          "the picture has the screen's size");
    check(has(size, "\"Volume\" type=\"integer\">7<"), "the player's other settings stay");
    const std::string again = size;
    check(without_options_window(size, 1920, 1080) && size == again, "nothing to write the next time");
    check(without_options_window(size, 0, 0) && size == again, "no size known: the old one stays");
    check(!without_options_window(none, 1920, 1080), "no such key: nothing is done");
    std::printf("%s\n", g_failed ? "failed" : "all passed");
    return g_failed != 0;
}
