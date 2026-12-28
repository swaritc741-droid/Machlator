// Path of Exile and Path of Exile 2 (Grinding Gear Games, the Mac builds from Steam): the games run on the core alone. This
// profile, one for each of them, holds the game's own controller support, which the player turns on in the panel (off by
// default), and one thing known of the first one's program (goes_on_without_pipelines). Path of Exile 2 also has graphics
// settings here (GameGraphics.kt): what is drawn into its shadow map, how much of each plant, and the weather
// (poe_weather_find.hpp). Its own menu ends at shadows "Low", and "no_shadows" in its settings file is turned into "Low"
// when it starts.
//
// The game has full controller support - an interface of its own for it, the skills on the buttons - and its Mac program
// contains all of that. What the Mac build lacks is the way in: the driver under its device manager is an empty one ("no
// devices", "not connected"), and the settings refuse the choice "Gamepad". Here the four questions the manager asks its
// driver are answered from the runtime's virtual controller (the connected one or the one on the screen, as for
// GameController.framework), and the choice is allowed. The game then does the rest itself: every frame it asks for the
// devices, goes over to its controller interface at the first press and back at the first use of the mouse (its option
// "automatic switching"). So the switch works while the game runs as well.
//
// Where the places are is found in the program when the support is turned on (poe_gamepad_find.hpp); when one of them looks
// different, nothing is changed and the launcher's "controller as a mouse and keys" is there instead. Only the program in
// memory is changed, no file. Turned off while the game runs, the driver answers again as the empty one did; the program
// is as it was from the next start on.

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>

#include "../../core/logger.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"
#include "../../game/verified_patch.hpp"
#include "../../graphics/metal/metal_runtime_scene_detail.hpp"
#include "../../loader/dyld_compat.hpp"
#include "poe_gamepad_find.hpp"
#include "poe_gamepad_state.hpp"
#include "poe_menu_handover.hpp"
#include "poe_weather_find.hpp"

namespace machlator::profiles::pathofexile {
namespace {

constexpr const char* kTag = "MLR_PAD";

std::atomic<bool> g_on{false};  // the answers are the controller's; otherwise those of the empty driver

// ---------------------------------------------------------------- the driver's answers

using AllocateFn = void* (*)(uint32_t tag, uint64_t bytes, uint64_t alignment, uint32_t, uint32_t);
AllocateFn g_allocate = nullptr;
uint32_t g_allocate_tag = 0;

// std::vector<uint32_t> of the game's C++ library. It has a destructor, so it is returned through x8; the game frees the
// memory with the pair of `g_allocate`.
struct DeviceList {
    uint32_t* first;
    uint32_t* last;
    uint32_t* end;
    explicit DeviceList(uint32_t* one) : first(one), last(one ? one + 1 : nullptr), end(last) {}
    DeviceList(const DeviceList&) = delete;
    DeviceList& operator=(const DeviceList&) = delete;
    ~DeviceList() {}  // NOLINT: not trivial on purpose
};

DeviceList devices(void* /*driver*/) {
    uint32_t* one = nullptr;
    if (g_on.load(std::memory_order_acquire)) {
        one = static_cast<uint32_t*>(g_allocate(g_allocate_tag, 16, 16, 0, 1));
        if (one) *one = kDeviceId;
    }
    return DeviceList(one);
}

bool present(const uint32_t* id) { return g_on.load(std::memory_order_acquire) && id && *id == kDeviceId; }

MenuPlaces g_menu;
std::mutex g_handover_mutex;
MenuHandover g_handover;

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// Looked at when the game asks for its controller.
bool escape_menu_open() {
    const uint8_t* screens = *reinterpret_cast<const uint8_t* const*>(g_menu.screens);
    if (!screens) return false;
    const auto field = [screens](size_t at) { return *reinterpret_cast<const uint64_t*>(screens + at); };
    const uint64_t menu = field(g_menu.escape_menu), first = field(g_menu.active), last = field(g_menu.active + 8);
    if (!menu || !first || last - first > 256 * 16) return false;  // not the list it is taken for
    for (uint64_t at = first; at < last; at += 16) {
        if (*reinterpret_cast<const uint64_t*>(at) == menu) return true;
    }
    return false;
}

// "Gone" while the player uses the mouse or a finger: the game goes back to them then (poe_menu_handover.hpp).
bool connected(void* /*driver*/, const uint32_t* id) {
    if (!present(id)) return false;
    if (!g_menu.found()) return true;
    const bool pointer = frameworks::pointer_is_newest_input();
    const std::lock_guard lock(g_handover_mutex);
    return g_handover.ask(pointer, pointer && escape_menu_open(), now_ms()) == MenuHandover::Step::kStay;
}

bool click_waits(int64_t waited_ms) {
    const std::lock_guard lock(g_handover_mutex);
    return g_handover.click_waits(waited_ms, now_ms());
}

// std::optional<uint32_t>: the kind of controller for the pictures of its buttons. Not told: the game then shows those of
// an Xbox controller, which is what the buttons here are called.
uint64_t device_type(void* /*driver*/, const uint32_t* /*id*/) { return 0; }

PadState state(void* /*driver*/, const uint32_t* id) {
    if (!present(id)) return {};
    const frameworks::VirtualGamepadState s = frameworks::current_virtual_gamepad_state();
    PadState out = pad_state(s.buttons, s.lx, s.ly, s.rx, s.ry, s.lt, s.rt);
    if (const std::lock_guard lock(g_handover_mutex); g_handover.presses_start(now_ms())) {
        out = pad_state(1u << frameworks::kVgpMenu, 0, 0, 0, 0, 0, 0);
    }
    if (out.any_button()) {
        static std::atomic<bool> s_said{false};
        if (!s_said.exchange(true, std::memory_order_relaxed)) MLR_LOGI(kTag, "The game reads the controller: first press given to it");
    }
    return out;
}

// ---------------------------------------------------------------- the places in the program

struct ImageReader {
    const loader::LoadedImage* img;

    static const uint8_t* bytes(void* ctx, uint64_t at, size_t n) {
        const loader::LoadedImage& img = *static_cast<ImageReader*>(ctx)->img;
        for (const loader::ParsedSegment& seg : img.parsed.segments) {
            const auto* host = static_cast<const uint8_t*>(img.vm_to_host(seg.vmaddr));
            const auto start = reinterpret_cast<uint64_t>(host);
            if (host && at >= start && n <= seg.vmsize && at - start <= seg.vmsize - n) return reinterpret_cast<const uint8_t*>(at);
        }
        return nullptr;
    }
    static uint64_t pointer(void* ctx, uint64_t at) {
        uint64_t v = 0;
        if (const uint8_t* p = bytes(ctx, at, 8)) std::memcpy(&v, p, 8);
        return v;
    }
    static std::u32string wide(void* ctx, uint64_t at, size_t n) {
        std::u32string out;
        for (size_t i = 0; i < n; ++i) {
            char32_t c = 0;
            if (const uint8_t* p = bytes(ctx, at + 4 * i, 4)) std::memcpy(&c, p, 4);
            if (c == 0) break;
            out.push_back(c);
        }
        return out;
    }
};

// Four pointers of the driver's table. The table lies among the program's constants, which are read-only once mapped; it
// stays readable all the time and a pointer changes in one step, so the game may be reading it.
bool replace_methods(const loader::LoadedImage& img, uint64_t table) {
    int prot = PROT_READ | PROT_WRITE;
    for (const loader::ParsedSegment& seg : img.parsed.segments) {
        const auto start = reinterpret_cast<uint64_t>(img.vm_to_host(seg.vmaddr));
        constexpr uint32_t kReadOnlyAfterFixups = 0x10;  // SG_READ_ONLY
        if (start && table >= start && table - start < seg.vmsize && (seg.flags & kReadOnlyAfterFixups)) prot = PROT_READ;
    }
    const auto page = static_cast<uintptr_t>(getpagesize());
    const uintptr_t first = table & ~(page - 1), last = (table + 8 * (kState + 1) + page - 1) & ~(page - 1);
    if (mprotect(reinterpret_cast<void*>(first), last - first, PROT_READ | PROT_WRITE) != 0) {
        MLR_LOGE(kTag, "mprotect(0x%llx, RW) failed (errno %d): the game keeps its empty controller driver",
                 static_cast<unsigned long long>(first), errno);
        return false;
    }
    auto* slot = reinterpret_cast<void**>(table);
    const auto put = [&](uint32_t which, void* method) { __atomic_store_n(&slot[which], method, __ATOMIC_RELEASE); };
    put(kState, reinterpret_cast<void*>(&state));
    put(kType, reinterpret_cast<void*>(&device_type));
    put(kConnected, reinterpret_cast<void*>(&connected));
    put(kDevices, reinterpret_cast<void*>(&devices));
    if (prot == PROT_READ && mprotect(reinterpret_cast<void*>(first), last - first, prot) != 0) {
        MLR_LOGW(kTag, "mprotect(0x%llx, R) failed (errno %d): the page stays writable", static_cast<unsigned long long>(first), errno);
    }
    return true;
}

bool connect_driver(const loader::LoadedImage& img, const Build& build, bool running) {
    const loader::ParsedSection* text = img.parsed.find_section("__TEXT", "__text");
    const auto* code = text ? static_cast<const uint32_t*>(img.vm_to_host(text->addr)) : nullptr;
    if (!code) return false;
    ImageReader reader{&img};
    Program p;
    p.text_at = reinterpret_cast<uint64_t>(code);
    p.text = code;
    p.text_words = text->size / 4;
    p.pointer = &ImageReader::pointer;
    p.wide = &ImageReader::wide;
    p.ctx = &reader;
    const Places places = find_places(p, build);
    if (!places.missing.empty()) {
        MLR_LOGW(kTag, "This build of the game keeps its controller support elsewhere (not found: %s): the program stays as it is, "
                 "the controller works as a mouse and keys", places.missing.c_str());
        return false;
    }
    g_menu = find_menu(p);
    if (!g_menu.found()) MLR_LOGW(kTag, "The game's menu was not found: the controller stays the chosen input while it is connected");
    g_allocate = reinterpret_cast<AllocateFn>(places.allocate);
    g_allocate_tag = places.allocate_tag;
    std::array<game::VerifiedInsnPatch, std::tuple_size_v<decltype(places.code)>> words;
    for (size_t i = 0; i < places.code_count; ++i) {
        const CodeWrite& w = places.code[i];
        words[i] = {i < build.choice_changes ? "a controller can be chosen" : "the chosen input mode is kept", w.at - img.base, w.expected, w.replacement};
    }
    // The words first: they are compared before anything is written, so a refusal leaves the whole program as it was.
    // Without a device behind it, the choice they allow is not taken by the game itself.
    if (!(running ? game::apply_patch_group_live : game::apply_patch_group)(img.base, words.data(), places.code_count, "controller support")) {
        return false;
    }
    if (!replace_methods(img, places.driver_table)) return false;
    if (g_menu.found()) frameworks::set_click_waits(&click_waits);
    MLR_LOGI(kTag, "The game's device manager asks the runtime for controllers now (driver's table +0x%llx, allocator +0x%llx)",
             static_cast<unsigned long long>(places.driver_table - img.base),
             static_cast<unsigned long long>(places.allocate - img.base));
    return true;
}

// ---------------------------------------------------------------- the weather

void leave_out_weather(const loader::LoadedImage& img) {
    constexpr const char* kPoeTag = "MLR_POE";
    const loader::ParsedSection* texts = img.parsed.find_section("__TEXT", "__const");
    const auto* words = texts ? static_cast<const uint32_t*>(img.vm_to_host(texts->addr)) : nullptr;
    std::array<game::VerifiedInsnPatch, kWeatherKeys.size()> changes;
    for (size_t i = 0; i < changes.size(); ++i) {
        const size_t at = words ? find_whole_text(words, texts->size / 4, kWeatherKeys[i]) : kNoText;
        if (at == kNoText) {
            MLR_LOGW(kPoeTag, "Weather: this build of the game names it differently (key %zu): it stays as it is", i);
            return;
        }
        changes[i] = {"a weather key", reinterpret_cast<uint64_t>(words + at) - img.base, words[at], U'-'};
    }
    if (game::apply_patch_group(img.base, changes.data(), changes.size(), "weather")) {
        MLR_LOGI(kPoeTag, "Weather: rain, snow, dust and mist around the hero are left out of every area");
    }
}

// ---------------------------------------------------------------- the profile

struct Game {
    const char* id;
    const char* bundle_id;
    const char* executable;
    const Build& build;
    bool goes_on_without_pipelines;
    bool scene_detail;  // draws with Metal: its shadow map and plants can be drawn in part
};
// Path of Exile's function that binds a pipeline returns without a call when the VkPipeline is still null, and the draws
// after it are skipped; the two threads that make them store it when their call has returned. Path of Exile 2 draws with
// Metal; what it does without a pipeline is not known.
constexpr Game kGames[2] = {
    {"pathofexile", "com.GGG.PathOfExile", "Path of Exile", kPathOfExile, true, false},
    {"pathofexile2", "com.GGG.PathOfExile2", "Path of Exile 2", kPathOfExile2, false, true},
};

class PathOfExileProfile final : public game::GameProfile {
public:
    explicit PathOfExileProfile(const Game& game) : game_(game) {}
    const char* id() const override { return game_.id; }
    const char* bundle_id() const override { return game_.bundle_id; }
    const char* display_name() const override { return game_.build.name; }
    const char* bundle_name() const override { return "PathOfExileClient.app"; }
    const char* executable_name() const override { return game_.executable; }
    // The games ran without a profile before this one: the core gives them the same as then.
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }
    bool goes_on_without_pipelines() const override { return game_.goes_on_without_pipelines; }

    void patch_image(const game::GameImage& img) override {
        const std::lock_guard lock(mutex_);
        program_ = img.image;
        if (game_.scene_detail && img.cfg && img.cfg->start_var("weather", 1) == 0) leave_out_weather(*program_);
        if (!wanted_ && !(img.cfg && img.cfg->game_gamepad)) {
            MLR_LOGI(kTag, "The game's own controller support is off (the panel's Profile page): the program stays as it is");
            return;
        }
        turn_on(/*running=*/false);
    }

    int reads_controllers() const override { return g_on.load(std::memory_order_acquire) ? 1 : 0; }

    bool set_own_gamepad(bool on) override {
        const std::lock_guard lock(mutex_);
        wanted_ = on;
        if (!on) {
            if (g_on.exchange(false, std::memory_order_acq_rel)) {
                MLR_LOGI(kTag, "The game's own controller support turned off: no controller for the game any more");
            }
            return true;
        }
        return !program_ || turn_on(/*running=*/true);  // not mapped yet: patch_image looks at wanted_
    }

    // The graphics settings: group "scene", "shadows" (ShadowDetail) and "plants" (quarters of each one's mesh).
    bool vars_ready() override { return game_.scene_detail; }
    bool var_set(const char* group, const char* name, game::GameVarType, game::GameVarMode mode, float arg) override {
        if (!game_.scene_detail || mode != game::GameVarMode::Absolute || std::strcmp(group, "scene") != 0) return false;
        if (std::strcmp(name, "shadows") == 0) {
            gfx::metal::set_shadow_detail(static_cast<gfx::metal::ShadowDetail>(static_cast<int>(arg)));
        } else if (std::strcmp(name, "plants") == 0) {
            gfx::metal::set_plant_detail(static_cast<uint32_t>(std::max(arg, 1.0f)));
        } else {
            return false;
        }
        return true;
    }
    bool var_reset(const char* group, const char* name) override {
        const bool shadows = std::strcmp(name, "shadows") == 0;
        return var_set(group, name, game::GameVarType{}, game::GameVarMode::Absolute,
                       shadows ? static_cast<float>(static_cast<int>(gfx::metal::ShadowDetail::kAll))
                               : static_cast<float>(gfx::metal::kWholePlants));
    }

private:
    bool turn_on(bool running) {
        if (g_on.load(std::memory_order_relaxed)) return true;
        // A second try after a failure would find its own changes and take them for another build.
        if (!tried_) connected_ = connect_driver(*program_, game_.build, running);
        tried_ = true;
        if (!connected_) return false;
        g_on.store(true, std::memory_order_release);
        MLR_LOGI(kTag, "The game's own controller support is on%s", running ? ", turned on while the game runs" : "");
        return true;
    }

    const Game& game_;
    std::mutex mutex_;
    const loader::LoadedImage* program_ = nullptr;
    bool tried_ = false;
    bool connected_ = false;  // our driver is in the place of the empty one
    bool wanted_ = false;
};

PathOfExileProfile g_first{kGames[0]}, g_second{kGames[1]};
const game::ProfileRegistration g_first_registration{&g_first}, g_second_registration{&g_second};

}  // namespace
}  // namespace machlator::profiles::pathofexile
