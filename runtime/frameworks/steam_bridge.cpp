#include "steam_bridge.hpp"

#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "../core/logger.hpp"
#include "../darwin/darwin_abi.hpp"
#include "../x86/guest.hpp"
#include "steam_sem_compat.hpp"

namespace machlator::frameworks {
namespace {

constexpr const char* kTag = "MLR_STEAM";
constexpr const char* kIpcName = "com.valvesoftware.steam.ipctool";
constexpr uint32_t kIpcPort = 0x57ea3;      // the name bootstrap_look_up gives for the ipctool service
constexpr uint32_t kIpcVersion = 0x68;      // what libsteam_api expects (it restarts Steam for an older answer)
constexpr uint32_t kCmdGetSteamPath = 14;
constexpr uint32_t kCmdVersion = 100001;
constexpr int kBootstrapUnknownService = 1102;

std::string g_lib_dir;
std::mutex g_mu;
std::map<uint32_t, std::vector<uint8_t>> g_replies;  // receive port -> the reply waiting there
uint32_t g_bootstrap_port = 0x0707;

// --- Valve's Android client, loaded when the game first opens steamclient.dylib ---------------------------------
std::once_flag g_load_once;
void* g_client = nullptr;
using CreateInterfaceFn = void* (*)(const char*, int*);
using BGetCallbackFn = bool (*)(int32_t, void*);
using FreeLastCallbackFn = bool (*)(int32_t);
using GetAPICallResultFn = bool (*)(int32_t, uint64_t, void*, int32_t, int32_t, bool*);
using ReleaseTlmFn = void (*)(bool);
using IsKnownInterfaceFn = bool (*)(const char*);
using NotifyMissingFn = void (*)(int32_t, const char*);
CreateInterfaceFn p_create_interface = nullptr;
BGetCallbackFn p_get_callback = nullptr;
FreeLastCallbackFn p_free_callback = nullptr;
GetAPICallResultFn p_get_call_result = nullptr;
ReleaseTlmFn p_release_tlm = nullptr;
IsKnownInterfaceFn p_is_known = nullptr;
NotifyMissingFn p_notify_missing = nullptr;

// The runtime's handlers for the signals a crash reporter takes: kept, put back if Valve's library replaced them.
constexpr int kGuarded[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS};
struct sigaction g_saved[sizeof(kGuarded) / sizeof(kGuarded[0])];
std::atomic<int> g_guard_checks{0};

void save_signals() {
    for (size_t i = 0; i < sizeof(kGuarded) / sizeof(kGuarded[0]); ++i) sigaction(kGuarded[i], nullptr, &g_saved[i]);
}

void restore_signals(const char* where) {
    for (size_t i = 0; i < sizeof(kGuarded) / sizeof(kGuarded[0]); ++i) {
        struct sigaction now {};
        sigaction(kGuarded[i], nullptr, &now);
        if (now.sa_sigaction != g_saved[i].sa_sigaction || now.sa_flags != g_saved[i].sa_flags) {
            sigaction(kGuarded[i], &g_saved[i], nullptr);
            MLR_LOGW(kTag, "Steam client replaced the handler of signal %d (%s): the runtime's handler put back",
                     kGuarded[i], where);
        }
    }
}

void load_client() {
    std::call_once(g_load_once, [] {
        save_signals();
#ifdef __ANDROID__
        // Each library gets working named semaphores as soon as it is loaded (steam_sem_compat.hpp: Android has no
        // sem_open, and the client's semaphores are all made with it).
        int sem_slots = 0;
        for (const char* dep : {"libtier0_s.so", "libvstdlib_s.so", "libsteamnetworkingsockets.so"}) {
            const std::string p = g_lib_dir + "/" + dep;
            void* h = dlopen(p.c_str(), RTLD_NOW | RTLD_GLOBAL);
            if (!h) MLR_LOGE(kTag, "Steam: cannot load %s: %s", p.c_str(), dlerror());
            else sem_slots += std::max(0, mlr_sem_compat::patch_library(dep));
        }
        const std::string path = g_lib_dir + "/libsteamclient.so";
#else
        // The Linux host: the running Steam client's own arm64 library (<Steam>/linuxarm64), the one a native Linux
        // game's libsteam_api.so loads; it reaches that client like any game on the machine.
        const std::string path = g_lib_dir + "/steamclient.so";
#endif
        g_client = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
#ifdef __ANDROID__
        if (g_client) sem_slots += std::max(0, mlr_sem_compat::patch_library("libsteamclient.so"));
        MLR_LOGI(kTag, "Steam: named semaphores for Valve's client come from the runtime (Android's C library has "
                 "none): %d import slots of sem_open / sem_close set%s", sem_slots,
                 sem_slots == 0 ? " - NONE found, a wait on a client semaphore will not return" : "");
#endif
        restore_signals("dlopen");
        if (!g_client) {
            MLR_LOGE(kTag, "Steam: cannot load %s: %s - the game finds no Steam client", path.c_str(), dlerror());
            return;
        }
        p_create_interface = reinterpret_cast<CreateInterfaceFn>(dlsym(g_client, "CreateInterface"));
        p_get_callback = reinterpret_cast<BGetCallbackFn>(dlsym(g_client, "Steam_BGetCallback"));
        p_free_callback = reinterpret_cast<FreeLastCallbackFn>(dlsym(g_client, "Steam_FreeLastCallback"));
        p_get_call_result = reinterpret_cast<GetAPICallResultFn>(dlsym(g_client, "Steam_GetAPICallResult"));
        p_release_tlm = reinterpret_cast<ReleaseTlmFn>(dlsym(g_client, "Steam_ReleaseThreadLocalMemory"));
        p_is_known = reinterpret_cast<IsKnownInterfaceFn>(dlsym(g_client, "Steam_IsKnownInterface"));
        p_notify_missing = reinterpret_cast<NotifyMissingFn>(dlsym(g_client, "Steam_NotifyMissingInterface"));
        MLR_LOGI(kTag, "Steam: Valve's Android client loaded from %s (CreateInterface %p, BGetCallback %p, "
                 "GetAPICallResult %p) for the game's libsteam_api.dylib", path.c_str(),
                 reinterpret_cast<void*>(p_create_interface), reinterpret_cast<void*>(p_get_callback),
                 reinterpret_cast<void*>(p_get_call_result));
    });
}

// What the game's own Steam client sees, asked the public way (ISteamClient -> ISteamUser), some seconds after the game
// got its client: signed in or not, and as whom. "Steam offline" in a game (Civilization VI 1.4.6, 0.2.89) is then
// either the client's answer or the game's own check. Slots of the public, stable interfaces: ISteamClient
// 0 CreateSteamPipe, 1 BReleaseSteamPipe, 2 ConnectToGlobalUser, 4 ReleaseUser, 5 GetISteamUser; ISteamUser
// 1 BLoggedOn, 2 GetSteamID.
#ifdef __ANDROID__
// --- Steam Cloud probe (read only) ------------------------------------------------------------------------------------
// Whether Valve's Android client can do what a save sync needs (the Linux build's host_autocloud.cpp): the game's cloud
// switches and quota, its files as ISteamRemoteStorage lists them, and its Auto-Cloud files as the Cloud service lists
// them (Cloud.EnumerateUserFiles through ISteamUnifiedMessages). Nothing is written, downloaded or uploaded: only the
// log says what came back. Runs once, on the check thread's own pipe, when the user is signed in.
// Slots: ISteamClient 12 GetISteamGenericInterface (the same in every ISteamClient version); ISteamRemoteStorage016
// 18 GetFileCount, 19 GetFileNameAndSize, 20 GetQuota, 21 IsCloudEnabledForAccount, 22 IsCloudEnabledForApp;
// ISteamUnifiedMessages001 0 SendMethod, 1 GetMethodResponseInfo, 2 GetMethodResponseData, 3 ReleaseMethod.
template <typename R, typename... A>
R (*vslot(void* obj, int slot))(void*, A...) {
    return reinterpret_cast<R (*)(void*, A...)>((*static_cast<void***>(obj))[slot]);
}

// The few protocol-buffer pieces the Cloud service's messages need: varint fields out, varint and bytes fields in.
void pb_varint(std::string& b, uint64_t v) {
    do {
        b += static_cast<char>((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
        v >>= 7;
    } while (v);
}
void pb_num(std::string& b, int field, uint64_t v) {
    pb_varint(b, static_cast<uint64_t>(field) << 3);
    pb_varint(b, v);
}
struct PbFields {
    std::map<int, std::vector<uint64_t>> nums;
    std::map<int, std::vector<std::string>> strs;
    uint64_t num(int f) const {
        const auto it = nums.find(f);
        return it == nums.end() || it->second.empty() ? 0 : it->second.front();
    }
    std::string str(int f) const {
        const auto it = strs.find(f);
        return it == strs.end() || it->second.empty() ? std::string() : it->second.front();
    }
};
bool pb_decode(const std::string& in, PbFields& out) {
    size_t i = 0;
    auto varint = [&](uint64_t& v) {
        v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (i >= in.size()) return false;
            const auto c = static_cast<uint8_t>(in[i++]);
            v |= static_cast<uint64_t>(c & 0x7f) << shift;
            if (!(c & 0x80)) return true;
        }
        return false;
    };
    while (i < in.size()) {
        uint64_t key = 0, v = 0;
        if (!varint(key)) return false;
        const int field = static_cast<int>(key >> 3);
        switch (key & 7) {
        case 0:
            if (!varint(v)) return false;
            out.nums[field].push_back(v);
            break;
        case 1:
        case 5: {
            const size_t n = (key & 7) == 1 ? 8 : 4;
            if (in.size() - i < n) return false;
            std::memcpy(&v, in.data() + i, n);
            i += n;
            out.nums[field].push_back(v);
            break;
        }
        case 2:
            if (!varint(v) || in.size() - i < v) return false;
            out.strs[field].push_back(in.substr(i, static_cast<size_t>(v)));
            i += static_cast<size_t>(v);
            break;
        default:
            return false;
        }
    }
    return true;
}

void probe_cloud(void* game_client, int32_t pipe, int32_t user) {
    const char* app_env = std::getenv("SteamAppId");
    const uint64_t appid = app_env ? std::strtoull(app_env, nullptr, 10) : 0;
    // ISteamClient017 of its own (slot 12 is GetISteamGenericInterface there; a very old game's version may differ);
    // the pipe and the user are the library's, good for any version.
    int rc = 0;
    void* steam_client = p_create_interface ? p_create_interface("SteamClient017", &rc) : nullptr;
    restore_signals("cloud probe");
    if (!steam_client) {
        MLR_LOGW(kTag, "Steam Cloud probe: no SteamClient017 from Valve's Android client: probe not run");
        return;
    }
    (void)game_client;
    auto generic = [&](const char* version) {
        return vslot<void*, int32_t, int32_t, const char*>(steam_client, 12)(steam_client, user, pipe, version);
    };
    // 1. ISteamRemoteStorage: the switches, the quota and the files the Steam Cloud API knows.
    void* rs = generic("STEAMREMOTESTORAGE_INTERFACE_VERSION016");
    if (!rs) {
        MLR_LOGW(kTag, "Steam Cloud probe: no ISteamRemoteStorage016 from Valve's Android client");
    } else {
        const bool account = vslot<bool>(rs, 21)(rs);
        const bool app = vslot<bool>(rs, 22)(rs);
        uint64_t total = 0, avail = 0;
        const bool quota = vslot<bool, uint64_t*, uint64_t*>(rs, 20)(rs, &total, &avail);
        const int32_t count = vslot<int32_t>(rs, 18)(rs);
        MLR_LOGI(kTag, "Steam Cloud probe (app %llu): Steam Cloud %s for the account, %s for the game; quota %s "
                 "(%llu of %llu bytes free); ISteamRemoteStorage lists %d file(s)",
                 static_cast<unsigned long long>(appid), account ? "on" : "OFF", app ? "on" : "OFF",
                 quota ? "known" : "unknown", static_cast<unsigned long long>(avail),
                 static_cast<unsigned long long>(total), count);
        for (int32_t k = 0; k < count && k < 20; ++k) {
            int32_t size = 0;
            const char* name = vslot<const char*, int32_t, int32_t*>(rs, 19)(rs, k, &size);
            MLR_LOGI(kTag, "Steam Cloud probe:   remote storage file %d: %s (%d bytes)", k, name ? name : "<null>", size);
        }
    }
    // 2. The Cloud service: the game's Auto-Cloud files, as the Linux build's two-way sync lists them.
    void* um = generic("STEAMUNIFIEDMESSAGES_INTERFACE_VERSION001");
    if (!um) {
        MLR_LOGW(kTag, "Steam Cloud probe: no ISteamUnifiedMessages001 from Valve's Android client: no Auto-Cloud listing");
        return;
    }
    std::string body;
    pb_num(body, 1, appid);  // appid
    pb_num(body, 2, 1);      // extended_details
    pb_num(body, 3, 500);    // count
    pb_num(body, 4, 0);      // start_index
    const char* method = "Cloud.EnumerateUserFiles#1";
    const uint64_t h = vslot<uint64_t, const char*, const void*, uint32_t, uint64_t>(um, 0)(
        um, method, body.data(), static_cast<uint32_t>(body.size()), 1);
    if (!h) {
        MLR_LOGW(kTag, "Steam Cloud probe: %s was not sent (no handle)", method);
        return;
    }
    uint32_t size = 0;
    int32_t result = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool answered = false;
    while (!(answered = vslot<bool, uint64_t, uint32_t*, int32_t*>(um, 1)(um, h, &size, &result))) {
        alignas(8) uint8_t msg[32];  // CallbackMsg_t: this pipe's callbacks are taken (none is for the probe)
        while (p_get_callback && p_get_callback(pipe, msg)) {
            if (p_free_callback) p_free_callback(pipe);
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!answered) {
        vslot<bool, uint64_t>(um, 3)(um, h);
        MLR_LOGW(kTag, "Steam Cloud probe: %s: no answer from Steam in 30 s", method);
        return;
    }
    std::string data(size, '\0');
    vslot<bool, uint64_t, void*, uint32_t, bool>(um, 2)(um, h, data.data(), size, true);
    PbFields out;
    if (result != 1 || !pb_decode(data, out)) {
        MLR_LOGW(kTag, "Steam Cloud probe: %s answered EResult %d (%u bytes)%s", method, result, size,
                 result == 1 ? ", not readable" : "");
        return;
    }
    const auto files = out.strs.count(1) ? out.strs.at(1) : std::vector<std::string>();
    MLR_LOGI(kTag, "Steam Cloud probe: %s answered: %llu file(s) in the game's cloud, %zu in this page", method,
             static_cast<unsigned long long>(out.num(2)), files.size());
    for (size_t k = 0; k < files.size() && k < 30; ++k) {
        PbFields f;
        if (!pb_decode(files[k], f)) continue;
        // CCloud_UserFile: 3 filename, 4 timestamp, 5 file_size, 9 platforms_to_sync (repeated).
        std::string platforms;
        if (f.strs.count(9)) {
            for (const std::string& p : f.strs.at(9)) platforms += (platforms.empty() ? "" : ",") + p;
        }
        MLR_LOGI(kTag, "Steam Cloud probe:   cloud file %zu: %s (%llu bytes, time %llu, platforms %s)", k,
                 f.str(3).c_str(), static_cast<unsigned long long>(f.num(5)),
                 static_cast<unsigned long long>(f.num(4)), platforms.empty() ? "all" : platforms.c_str());
    }
}
#endif  // __ANDROID__

std::once_flag g_probe_once;
void probe_client_state(void* steam_client) {
    std::thread([steam_client] {
        for (int round = 0; round < 3; ++round) {
            std::this_thread::sleep_for(std::chrono::seconds(round == 0 ? 15 : 60));
            void** vt = *static_cast<void***>(steam_client);
            using CreatePipeFn = int32_t (*)(void*);
            using ReleasePipeFn = bool (*)(void*, int32_t);
            using ConnectFn = int32_t (*)(void*, int32_t);
            using ReleaseUserFn = void (*)(void*, int32_t, int32_t);
            using GetUserFn = void* (*)(void*, int32_t, int32_t, const char*);
            const int32_t pipe = reinterpret_cast<CreatePipeFn>(vt[0])(steam_client);
            if (!pipe) {
                MLR_LOGW(kTag, "Steam check: the game's client opens no pipe to the Steam host (host not reached)");
                continue;
            }
            const int32_t user = reinterpret_cast<ConnectFn>(vt[2])(steam_client, pipe);
            void* su = user ? reinterpret_cast<GetUserFn>(vt[5])(steam_client, user, pipe, "SteamUser021") : nullptr;
            if (!su) {
                MLR_LOGW(kTag, "Steam check: pipe %d, user %d: no ISteamUser (no signed-in user on the host)", pipe, user);
            } else {
                void** uvt = *static_cast<void***>(su);
                const bool on = reinterpret_cast<bool (*)(void*)>(uvt[1])(su);
                // CSteamID: 8 bytes, trivially copyable, so returned in x0 on Android's arm64.
                const uint64_t id = reinterpret_cast<uint64_t (*)(void*)>(uvt[2])(su);
                MLR_LOGI(kTag, "Steam check (%d s after start): the game's client is %s, Steam ID %llu", round == 0 ? 15 : 15 + 60 * round,
                         on ? "signed in (BLoggedOn yes)" : "NOT signed in (BLoggedOn no)", static_cast<unsigned long long>(id));
#ifdef __ANDROID__
                static bool cloud_probed = false;  // this thread only
                if (on && !cloud_probed) {
                    cloud_probed = true;
                    probe_cloud(steam_client, pipe, user);
                }
#endif
            }
            if (user) reinterpret_cast<ReleaseUserFn>(vt[4])(steam_client, pipe, user);
            reinterpret_cast<ReleasePipeFn>(vt[1])(steam_client, pipe);
        }
    }).detach();
}

// --- Steam Input handheld controller type & origin translation (Steam Deck / Neptune -> XboxOne) --------------------
// On ARM64 Linux handhelds running Steam Game Mode (e.g. Odin 3 / SteamOS), built-in ABXY controls reach Steam Input
// as Steam Deck / Neptune (type 14, origins 333..405). Games whose macOS build lacks Steam Deck glyph atlases (or
// cannot decode Steam's runtime PNG glyph files, e.g. No Man's Sky) show "unknown controller" icons for every prompt.
// Wrap each ISteamClient* of a known layout (distinct versions have distinct pointers and vtables; see
// kClientLayouts) to intercept ISteamInput006 (GetISteamGenericInterface and GetISteamInput) and translate Steam Deck
// type (slot 37) and digital/analog origins (slots 18/22 via TranslateActionOrigin slot 43) to XboxOne (3).
// MACHLATOR_CONTROLLER_TYPE=none|auto|xbox360|xboxone|ps4|ps5 overrides. Android: off unless that variable is set
// (Valve's Android client reports no Steam Deck controller, so the wrap would only add risk there).
enum SteamInputType { kInUnknown = 0, kInXbox360 = 2, kInXboxOne = 3, kInPs4 = 5, kInPs5 = 13, kInDeck = 14 };

// -1 = auto (Deck -> XboxOne), 0 = pass through (no wrapping), >0 = forced ESteamInputType
#if defined(__ANDROID__)
std::atomic<int> g_pad_type_mode{0};
#else
std::atomic<int> g_pad_type_mode{-1};
#endif
std::once_flag g_pad_env_once;
int pad_type_override() {
    std::call_once(g_pad_env_once, [] {
        const char* v = std::getenv("MACHLATOR_CONTROLLER_TYPE");
        if (!v || !*v) return;
        if (!std::strcmp(v, "none") || !std::strcmp(v, "off")) g_pad_type_mode.store(0);
        else if (!std::strcmp(v, "auto")) g_pad_type_mode.store(-1);
        else if (!std::strcmp(v, "xbox360")) g_pad_type_mode.store(kInXbox360);
        else if (!std::strcmp(v, "xboxone")) g_pad_type_mode.store(kInXboxOne);
        else if (!std::strcmp(v, "ps4")) g_pad_type_mode.store(kInPs4);
        else if (!std::strcmp(v, "ps5")) g_pad_type_mode.store(kInPs5);
        MLR_LOGI(kTag, "Steam: MACHLATOR_CONTROLLER_TYPE=%s", v);
    });
    return g_pad_type_mode.load(std::memory_order_relaxed);
}

using GetInterfaceFn = void* (*)(void*, int32_t, int32_t, const char*);
using GetActionOriginsFn = int (*)(void*, uint64_t, uint64_t, uint64_t, int*);
using InputTypeFn = int (*)(void*, uint64_t);
using TranslateOriginFn = int (*)(void*, int, int);

struct WrappedInput {
    void* obj = nullptr;
    void* vtable[64] = {};
    void* orig[64] = {};
};
std::mutex g_input_wrap_mtx;
std::vector<std::unique_ptr<WrappedInput>> g_wrapped_inputs;

WrappedInput* find_wrapped_input(void* self) {
    void** cur = self ? *static_cast<void***>(self) : nullptr;
    std::lock_guard<std::mutex> lock(g_input_wrap_mtx);
    for (auto& w : g_wrapped_inputs) {
        if (w->obj == self || cur == w->vtable) return w.get();
    }
    return nullptr;
}

int target_input_type(int real) {
    const int mode = pad_type_override();
    if (mode > 0) return mode;
    if (mode < 0 && real == kInDeck) return kInXboxOne;
    return real;
}

int wrapped_get_input_type(void* self, uint64_t handle) {
    WrappedInput* w = find_wrapped_input(self);
    auto orig = w ? reinterpret_cast<InputTypeFn>(w->orig[37]) : nullptr;
    const int real = orig ? orig(self, handle) : kInUnknown;
    const int answer = target_input_type(real);
    static std::once_flag once;
    std::call_once(once, [real, answer] {
        MLR_LOGI(kTag, "Steam: ISteamInput::GetInputTypeForHandle: Steam says %d%s -> game sees %d", real,
                 real == kInDeck ? " (Steam Deck / Neptune)" : "", answer);
    });
    return answer;
}

int translate_origins(void* self, uint64_t handle, int count, int* origins) {
    if (count <= 0 || !origins) return count;
    WrappedInput* w = find_wrapped_input(self);
    if (!w) return count;
    auto orig_type = reinterpret_cast<InputTypeFn>(w->orig[37]);
    auto orig_translate = reinterpret_cast<TranslateOriginFn>(w->orig[43]);
    if (!orig_type || !orig_translate) return count;
    const int real = orig_type(self, handle);
    int target = target_input_type(real);
    // Even if Steam reports the virtual controller's type as XboxOne/Generic (e.g. handle 0 or InputPlumber),
    // Steam Input can still return Steam Deck origins (333..405) for a Steam Deck layout! Translate any
    // Steam Deck origin (333..405) to XboxOne (or the user-selected override) so games without a Deck DDS
    // glyph atlas (or without a runtime PNG loader) use their built-in XboxOne/PS/Switch glyphs instead of
    // falling back to Steam's PNG path.
    constexpr int kDeckOriginFirst = 333;
    constexpr int kDeckOriginLast = 405;
    int translated_count = 0, first_before = 0, first_after = 0;
    for (int i = 0; i < count; ++i) {
        const int before = origins[i];
        if (before <= 0) continue;
        int dst = target;
        if (dst == real && pad_type_override() < 0 && before >= kDeckOriginFirst && before <= kDeckOriginLast) {
            dst = kInXboxOne;
        }
        if (dst == real && !(before >= kDeckOriginFirst && before <= kDeckOriginLast)) continue;
        const int after = orig_translate(self, dst, before);
        if (after > 0 && after != before) {
            if (!translated_count) { first_before = before; first_after = after; }
            origins[i] = after;
            ++translated_count;
        }
    }
    if (translated_count > 0) {
        static std::once_flag once;
        std::call_once(once, [real, target, first_before, first_after] {
            MLR_LOGI(kTag, "Steam: ISteamInput origins translated (handle type %d, target %d: e.g. origin %d -> %d)",
                     real, target, first_before, first_after);
        });
    }
    return count;
}

int wrapped_get_digital_origins(void* self, uint64_t handle, uint64_t set, uint64_t action, int* origins) {
    WrappedInput* w = find_wrapped_input(self);
    auto orig = w ? reinterpret_cast<GetActionOriginsFn>(w->orig[18]) : nullptr;
    return translate_origins(self, handle, orig ? orig(self, handle, set, action, origins) : 0, origins);
}

int wrapped_get_analog_origins(void* self, uint64_t handle, uint64_t set, uint64_t action, int* origins) {
    WrappedInput* w = find_wrapped_input(self);
    auto orig = w ? reinterpret_cast<GetActionOriginsFn>(w->orig[22]) : nullptr;
    return translate_origins(self, handle, orig ? orig(self, handle, set, action, origins) : 0, origins);
}

void wrap_input_interface(void* in, const char* version) {
    if (!in || pad_type_override() == 0) return;
    // ISteamInput006 has 48 virtuals (slot 18 GetDigitalActionOrigins, 22 GetAnalogActionOrigins,
    // 37 GetInputTypeForHandle, 43 TranslateActionOrigin). Older versions have different slot indices.
    if (!version || std::strcmp(version, "SteamInput006") != 0) return;
    std::lock_guard<std::mutex> lock(g_input_wrap_mtx);
    for (auto& w : g_wrapped_inputs) {
        if (w->obj == in) return;
    }
    void** vt = *static_cast<void***>(in);
    if (!vt) return;
    auto w = std::make_unique<WrappedInput>();
    w->obj = in;
    for (int i = 0; i < 48; ++i) {
        w->vtable[i] = vt[i];
        w->orig[i] = vt[i];
    }
    w->vtable[18] = reinterpret_cast<void*>(&wrapped_get_digital_origins);
    w->vtable[22] = reinterpret_cast<void*>(&wrapped_get_analog_origins);
    w->vtable[37] = reinterpret_cast<void*>(&wrapped_get_input_type);
    *reinterpret_cast<void***>(in) = w->vtable;
    g_wrapped_inputs.push_back(std::move(w));
    MLR_LOGI(kTag, "Steam: wrapped %s (%p) for handheld controller type/origin translation", version, in);
}

// ISteamClient vtable layouts, from the Steamworks SDK's isteamclient.h of each version: the whole vtable is copied
// (a short copy leaves later slots null: DestroyAllInterfaces at SteamAPI_Shutdown, GetISteamRemotePlay) and only
// these slots are replaced. Another version is left alone: its slots are not known (in SteamClient020 slot 34 is
// Set_SteamAPI_CCheckCallbackRegisteredInProcess, which libsteam_api calls at SteamAPI_Init with a function pointer).
struct ClientLayout {
    int version;      // N of "SteamClient0NN"
    int slots;        // virtual methods in all
    int input_slot;   // GetISteamInput (GetISteamGenericInterface is slot 12 in all of them)
};
constexpr ClientLayout kClientLayouts[] = {
    {20, 42, 38},  // SDK 1.46 - 1.58: + DEPRECATED_GetISteamUnifiedMessages, GetISteamAppList
    {21, 40, 36},  // SDK 1.59 - 1.62
    {23, 38, 34},  // SDK 1.63+: GetISteamGameSearch, GetISteamMusicRemote removed
};

struct WrappedClient {
    void* obj = nullptr;
    void* vtable[64] = {};
    void* orig[64] = {};
};
std::mutex g_client_wrap_mtx;
std::vector<std::unique_ptr<WrappedClient>> g_wrapped_clients;

WrappedClient* find_wrapped_client(void* self) {
    void** cur = self ? *static_cast<void***>(self) : nullptr;
    std::lock_guard<std::mutex> lock(g_client_wrap_mtx);
    for (auto& w : g_wrapped_clients) {
        if (w->obj == self || cur == w->vtable) return w.get();
    }
    return nullptr;
}

template <int Slot>
void* client_get_interface_thunk(void* self, int32_t user, int32_t pipe, const char* version) {
    WrappedClient* w = find_wrapped_client(self);
    auto orig = w ? reinterpret_cast<GetInterfaceFn>(w->orig[Slot]) : nullptr;
    void* out = orig ? orig(self, user, pipe, version) : nullptr;
    if (out && version && std::strncmp(version, "SteamInput", 10) == 0) {
        wrap_input_interface(out, version);
    }
    return out;
}

void wrap_client_vtable(void* client, const char* version) {
    if (!client || pad_type_override() == 0) return;
    std::lock_guard<std::mutex> lock(g_client_wrap_mtx);
    for (auto& w : g_wrapped_clients) {
        if (w->obj == client) return;
    }
    void** vt = *static_cast<void***>(client);
    if (!vt) return;
    const int ver_num = (version && std::strncmp(version, "SteamClient", 11) == 0) ? std::atoi(version + 11) : 0;
    const ClientLayout* layout = nullptr;
    for (const ClientLayout& l : kClientLayouts) {
        if (l.version == ver_num) layout = &l;
    }
    if (!layout) {
        MLR_LOGI(kTag, "Steam: %s not wrapped for controller type translation (vtable layout not known)",
                 version ? version : "<null>");
        return;
    }
    void* input_thunk = nullptr;
    switch (layout->input_slot) {
        case 34: input_thunk = reinterpret_cast<void*>(&client_get_interface_thunk<34>); break;
        case 36: input_thunk = reinterpret_cast<void*>(&client_get_interface_thunk<36>); break;
        case 38: input_thunk = reinterpret_cast<void*>(&client_get_interface_thunk<38>); break;
        default: return;
    }
    auto w = std::make_unique<WrappedClient>();
    w->obj = client;
    for (int i = 0; i < layout->slots; ++i) {
        w->vtable[i] = vt[i];
        w->orig[i] = vt[i];
    }
    w->vtable[12] = reinterpret_cast<void*>(&client_get_interface_thunk<12>);
    w->vtable[layout->input_slot] = input_thunk;
    *reinterpret_cast<void***>(client) = w->vtable;
    g_wrapped_clients.push_back(std::move(w));
    MLR_LOGI(kTag, "Steam: wrapped %s (%p, %d slots, GetISteamInput at %d) to intercept ISteamInput", version, client,
             layout->slots, layout->input_slot);
}

// --- steamclient.dylib's exports ------------------------------------------------------------------------------------
void* sc_create_interface(const char* version, int* rc) {
    load_client();
    void* out = p_create_interface ? p_create_interface(version, rc) : nullptr;
    restore_signals("CreateInterface");
    MLR_LOGI(kTag, "Steam: CreateInterface(%s) -> %p", version ? version : "<null>", out);
    if (out && version && std::strncmp(version, "SteamClient", 11) == 0) {
        std::call_once(g_probe_once, [out] { probe_client_state(out); });
        wrap_client_vtable(out, version);
    }
    if (!out && rc) *rc = 1;
    return out;
}
bool sc_get_callback(int32_t pipe, void* msg) {
    if (!p_get_callback) return false;
    const bool r = p_get_callback(pipe, msg);
    // The client starts threads and may set up its crash reporter lazily: looked at during the first callbacks.
    if (g_guard_checks.fetch_add(1, std::memory_order_relaxed) < 600) restore_signals("callbacks");
    return r;
}
bool sc_free_last_callback(int32_t pipe) { return p_free_callback ? p_free_callback(pipe) : false; }
bool sc_get_api_call_result(int32_t pipe, uint64_t call, void* data, int32_t size, int32_t expected, bool* failed) {
    if (!p_get_call_result) { if (failed) *failed = true; return false; }
    return p_get_call_result(pipe, call, data, size, expected, failed);
}
void sc_release_tlm(bool all) { if (p_release_tlm) p_release_tlm(all); }
bool sc_is_known_interface(const char* v) { return p_is_known ? p_is_known(v) : false; }
void sc_notify_missing(int32_t pipe, const char* v) {
    MLR_LOGW(kTag, "Steam: the game asked for an interface the client does not know: %s", v ? v : "<null>");
    if (p_notify_missing) p_notify_missing(pipe, v);
}
// Crash reports are not sent from here (Breakpad would take the runtime's signal handlers).
void sc_breakpad_init(uint32_t, const char*, const char*) {}
void sc_breakpad_u32(uint32_t) {}
void sc_breakpad_u64(uint64_t) {}
void sc_breakpad_comment(const char*) {}
void sc_breakpad_write(uint32_t, void*, uint32_t) {}

// --- the ipctool Mach service -------------------------------------------------------------------------------------
int bootstrap_look_up(uint32_t, const char* name, uint32_t* port) {
    if (name && std::strcmp(name, kIpcName) == 0) {
        if (port) *port = kIpcPort;
        MLR_LOGI(kTag, "Steam: bootstrap_look_up(%s) -> the Steam host stands in", name);
        return 0;
    }
    MLR_LOGI(kTag, "bootstrap_look_up(%s): no such service here", name ? name : "<null>");
    if (port) *port = 0;
    return kBootstrapUnknownService;
}

void put32(std::vector<uint8_t>& b, size_t at, uint32_t v) { std::memcpy(b.data() + at, &v, 4); }

// --- Add-ons the launcher installed -------------------------------------------------------------------------------
// Valve's client answers ISteamApps::BIsDlcInstalled from its own installation records, and it installed nothing
// here: the launcher downloaded the game and its add-ons. An owned add-on that is on the disk was "not installed",
// and The Long Dark 2.61 offered to download WINTERMUTE instead of starting it (owner, 2026-12-13; the game asks
// GetDLCCount, BGetDLCDataByIndex and BIsDlcInstalled through libsteam_api's flat functions). The launcher names the
// add-ons it installed (MACHLATOR_STEAM_DLC: their app ids). For those the answer is whether the account owns the
// add-on, which stays Steam's own word (BIsSubscribedApp of the same client). Only the flat function is covered,
// the one Steamworks.NET (Unity) calls; a game that calls the interface's virtual function itself still gets the
// client's answer.
std::vector<uint32_t> g_installed_dlc;
loader::DyldRuntime* g_dyld_rt = nullptr;
using AppsBoolFn = bool (*)(void* self, uint32_t app);
AppsBoolFn g_client_dlc_installed = nullptr;

bool dlc_installed(void* self, uint32_t app) {
    if (g_client_dlc_installed && g_client_dlc_installed(self, app)) return true;
    if (std::find(g_installed_dlc.begin(), g_installed_dlc.end(), app) == g_installed_dlc.end()) return false;
    static std::once_flag s_once;
    static AppsBoolFn s_subscribed = nullptr;
    std::call_once(s_once, [] {
        auto* img = g_dyld_rt ? g_dyld_rt->find_loaded("libsteam_api.dylib") : nullptr;
        if (img) s_subscribed = reinterpret_cast<AppsBoolFn>(g_dyld_rt->lookup_symbol(img, "SteamAPI_ISteamApps_BIsSubscribedApp"));
    });
    const bool owned = s_subscribed && s_subscribed(self, app);
    static std::mutex s_mu;
    static std::vector<uint32_t> s_said;
    std::lock_guard<std::mutex> lock(s_mu);
    if (std::find(s_said.begin(), s_said.end(), app) == s_said.end()) {
        s_said.push_back(app);
        MLR_LOGI(kTag, "Steam: BIsDlcInstalled(%u): the client says no (it installed nothing here); the launcher "
                 "installed this add-on, and Steam says the account %s it -> %s", app,
                 !s_subscribed ? "cannot be asked whether it owns" : owned ? "owns" : "does not own", owned ? "yes" : "no");
    }
    return owned;
}

// The same for whole games: which are on the phone and where, as the launcher installed them (MACHLATOR_STEAM_APPS: a line
// "app id=folder" for the started game and the one it belongs to). tModLoader asks for Terraria's folder and has its own
// answer only for "not known" (no text at all), not for a folder of Valve's client that is not there. Whether the account
// has the game stays Steam's own word.
std::vector<std::pair<uint32_t, std::string>> g_installed_apps;
using AppsDirFn = uint32_t (*)(void* self, uint32_t app, char* folder, uint32_t size);
AppsDirFn g_client_app_dir = nullptr;
AppsBoolFn g_client_app_installed = nullptr;

const std::string* installed_app(uint32_t app) {
    for (const auto& a : g_installed_apps) {
        if (a.first == app) return &a.second;
    }
    return nullptr;
}

uint32_t app_install_dir(void* self, uint32_t app, char* folder, uint32_t size) {
    const std::string* at = installed_app(app);
    uint32_t n = 0;
    if (at && folder && size > at->size()) {
        std::memcpy(folder, at->c_str(), at->size() + 1);
        n = static_cast<uint32_t>(at->size() + 1);  // with the closing zero, as Steam counts
    } else {
        n = g_client_app_dir ? g_client_app_dir(self, app, folder, size) : 0;
    }
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGI(kTag, "Steam: GetAppInstallDir(%u) -> %u bytes, %s", app, n,
                 at ? "the folder the launcher installed it into" : "the client's own answer");
    }
    return n;
}

bool app_installed(void* self, uint32_t app) {
    if (g_client_app_installed && g_client_app_installed(self, app)) return true;
    if (!installed_app(app)) return false;
    static std::once_flag s_once;
    static AppsBoolFn s_subscribed = nullptr;
    std::call_once(s_once, [] {
        auto* img = g_dyld_rt ? g_dyld_rt->find_loaded("libsteam_api.dylib") : nullptr;
        if (img) s_subscribed = reinterpret_cast<AppsBoolFn>(g_dyld_rt->lookup_symbol(img, "SteamAPI_ISteamApps_BIsSubscribedApp"));
    });
    return s_subscribed && s_subscribed(self, app);
}

// --- Lobby list: what the game asks Steam for and what comes back -------------------------------------------------
// Saleblazers (0.3.63, log 163115) asked for the lobby list with one string filter, showed no server, and the log had
// neither the filter nor the answer: the calls go from the game's libsteam_api.dylib straight into Valve's client.
// Steamworks.NET (Unity) calls the flat functions and reads the results of calls with
// SteamAPI_ManualDispatch_GetAPICallResult; those pass through here and are written down. Nothing is changed.
using LobbyStrFn = void (*)(void*, const char*, const char*, int);
using LobbyNumFn = void (*)(void*, const char*, int, int);
using LobbyNearFn = void (*)(void*, const char*, int);
using LobbyIntFn = void (*)(void*, int);
using LobbyRequestFn = uint64_t (*)(void*);
using CallResultFn = bool (*)(int32_t, uint64_t, void*, int, int, bool*);
LobbyStrFn g_lobby_str = nullptr;
LobbyNumFn g_lobby_num = nullptr;
LobbyNearFn g_lobby_near = nullptr;
LobbyIntFn g_lobby_slots = nullptr, g_lobby_distance = nullptr, g_lobby_max = nullptr;
LobbyRequestFn g_lobby_request = nullptr;
CallResultFn g_call_result = nullptr;
std::mutex g_lobby_mu;
std::string g_lobby_filters;  // added since the last request
constexpr uint32_t kLobbyLogMax = 40;

void lobby_note(const std::string& what) {
    std::lock_guard<std::mutex> lock(g_lobby_mu);
    if (g_lobby_filters.size() < 900) g_lobby_filters += (g_lobby_filters.empty() ? "" : "; ") + what;
}
const char* lobby_cmp(int c) {
    switch (c) {
        case -2: return "<=";
        case -1: return "<";
        case 0: return "==";
        case 1: return ">";
        case 2: return ">=";
        case 3: return "!=";
        default: return "?";
    }
}
void lobby_str_filter(void* self, const char* key, const char* value, int cmp) {
    lobby_note(std::string("'") + (key ? key : "") + "' " + lobby_cmp(cmp) + " '" + (value ? value : "") + "'");
    g_lobby_str(self, key, value, cmp);
}
void lobby_num_filter(void* self, const char* key, int value, int cmp) {
    lobby_note(std::string("'") + (key ? key : "") + "' " + lobby_cmp(cmp) + " " + std::to_string(value));
    g_lobby_num(self, key, value, cmp);
}
void lobby_near_filter(void* self, const char* key, int value) {
    lobby_note(std::string("'") + (key ? key : "") + "' near " + std::to_string(value));
    g_lobby_near(self, key, value);
}
void lobby_slots_filter(void* self, int n) {
    lobby_note("free slots >= " + std::to_string(n));
    g_lobby_slots(self, n);
}
void lobby_distance_filter(void* self, int d) {
    static const char* const kNames[] = {"close", "default", "far", "worldwide"};
    lobby_note(std::string("distance ") + (d >= 0 && d < 4 ? kNames[d] : "?"));
    g_lobby_distance(self, d);
}
void lobby_max_filter(void* self, int n) {
    lobby_note("at most " + std::to_string(n) + " results");
    g_lobby_max(self, n);
}
uint64_t lobby_request(void* self) {
    const uint64_t call = g_lobby_request(self);
    static std::atomic<uint32_t> s_logged{0};
    std::string filters;
    {
        std::lock_guard<std::mutex> lock(g_lobby_mu);
        filters.swap(g_lobby_filters);
    }
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < kLobbyLogMax) {
        MLR_LOGI(kTag, "Steam: the game asks for the lobby list (call 0x%llx), filters: %s",
                 static_cast<unsigned long long>(call),
                 filters.empty() ? "none of its own (Steam's default distance applies)" : filters.c_str());
    }
    return call;
}
// Results of asynchronous calls, as Steamworks.NET reads them. 510 LobbyMatchList_t { uint32 lobbies },
// 513 LobbyCreated_t { int32 result; uint64 lobby } (4-byte packing), 504 LobbyEnter_t { uint64 lobby; uint32 ... }.
bool call_result(int32_t pipe, uint64_t call, void* out, int size, int expected, bool* failed) {
    const bool ok = g_call_result(pipe, call, out, size, expected, failed);
    if (expected != 510 && expected != 513 && expected != 504) return ok;
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) >= kLobbyLogMax) return ok;
    const bool bad = !ok || (failed && *failed);
    uint32_t first = 0;
    if (out && size >= 4) std::memcpy(&first, out, 4);
    if (expected == 510) {
        MLR_LOGI(kTag, "Steam: lobby list answer (call 0x%llx): %s", static_cast<unsigned long long>(call),
                 bad ? "the call failed" : (std::to_string(first) + " lobbies match").c_str());
    } else if (expected == 513) {
        MLR_LOGI(kTag, "Steam: lobby created (call 0x%llx): %s, result code %u (1 = OK)",
                 static_cast<unsigned long long>(call), bad ? "the call failed" : "answered", first);
    } else {
        MLR_LOGI(kTag, "Steam: lobby entered (call 0x%llx): %s", static_cast<unsigned long long>(call),
                 bad ? "the call failed" : "answered");
    }
    return ok;
}

void* steam_api_hook(const char* symbol, void* real) {
    if (!real || std::strncmp(symbol, "SteamAPI_", 9) != 0) return real;
    const char* s = symbol + 9;
    auto take = [&](auto& slot, auto* ours) -> void* {
        slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(real);
        return reinterpret_cast<void*>(ours);
    };
    if (!std::strcmp(s, "ISteamApps_BIsDlcInstalled")) {
        if (g_installed_dlc.empty()) return real;
        return take(g_client_dlc_installed, &dlc_installed);
    }
    if (!g_installed_apps.empty()) {
        if (!std::strcmp(s, "ISteamApps_GetAppInstallDir")) return take(g_client_app_dir, &app_install_dir);
        if (!std::strcmp(s, "ISteamApps_BIsAppInstalled")) return take(g_client_app_installed, &app_installed);
    }
    if (!std::strcmp(s, "ISteamMatchmaking_AddRequestLobbyListStringFilter")) return take(g_lobby_str, &lobby_str_filter);
    if (!std::strcmp(s, "ISteamMatchmaking_AddRequestLobbyListNumericalFilter")) return take(g_lobby_num, &lobby_num_filter);
    if (!std::strcmp(s, "ISteamMatchmaking_AddRequestLobbyListNearValueFilter")) return take(g_lobby_near, &lobby_near_filter);
    if (!std::strcmp(s, "ISteamMatchmaking_AddRequestLobbyListFilterSlotsAvailable")) return take(g_lobby_slots, &lobby_slots_filter);
    if (!std::strcmp(s, "ISteamMatchmaking_AddRequestLobbyListDistanceFilter")) return take(g_lobby_distance, &lobby_distance_filter);
    if (!std::strcmp(s, "ISteamMatchmaking_AddRequestLobbyListResultCountFilter")) return take(g_lobby_max, &lobby_max_filter);
    if (!std::strcmp(s, "ISteamMatchmaking_RequestLobbyList")) return take(g_lobby_request, &lobby_request);
    if (!std::strcmp(s, "ManualDispatch_GetAPICallResult")) return take(g_call_result, &call_result);
    return real;
}

}  // namespace

bool steam_bridge_enabled() {
    const char* d = std::getenv("MACHLATOR_STEAM_LIBDIR");
    return d && *d;
}

bool steam_bridge_client(SteamClientCalls& out) {
    if (g_lib_dir.empty()) return false;
    load_client();
    if (!p_create_interface || !p_get_callback || !p_free_callback || !p_get_call_result) return false;
    out = {p_create_interface, p_get_callback, p_free_callback, p_get_call_result};
    return true;
}

void steam_bridge_restore_signals(const char* where) { restore_signals(where); }

bool steam_bridge_mach_msg(void* msg, int option, uint32_t send_size, uint32_t rcv_size, uint32_t rcv_name, int* rc) {
    if (g_lib_dir.empty() || !msg) return false;
    auto* h = static_cast<uint8_t*>(msg);
    bool handled = false;
    if (option & 0x1) {  // MACH_SEND_MSG
        uint32_t remote = 0, local = 0, id = 0, size = 0;
        std::memcpy(&size, h + 4, 4);
        std::memcpy(&remote, h + 8, 4);
        std::memcpy(&local, h + 12, 4);
        std::memcpy(&id, h + 20, 4);
        if (remote != kIpcPort) return false;
        uint32_t cmd = 0;
        if (send_size >= 28 || size >= 28) std::memcpy(&cmd, h + 24, 4);
        std::vector<uint8_t> reply(0x228, 0);
        put32(reply, 0, 0x12);  // MACH_MSG_TYPE_MOVE_SEND_ONCE
        put32(reply, 12, local);
        put32(reply, 20, id);
        if (cmd == kCmdVersion) {
            reply.resize(0x28);
            put32(reply, 4, 0x28);
            put32(reply, 0x1c, kIpcVersion);
            MLR_LOGI(kTag, "Steam: ipctool version query -> 0x%x", kIpcVersion);
        } else if (cmd == kCmdGetSteamPath) {
            put32(reply, 4, 0x228);
            put32(reply, 0x1c, static_cast<uint32_t>(getpid()));  // a live process: libsteam_api checks it with kill(pid, 0)
            const std::string path = g_lib_dir + "/steamclient.dylib";
            std::strncpy(reinterpret_cast<char*>(reply.data() + 0x20), path.c_str(), 0x200 - 1);
            MLR_LOGI(kTag, "Steam: ipctool asks for the client's path -> %s", path.c_str());
        } else {
            put32(reply, 4, 0x28);
            reply.resize(0x28);
            MLR_LOGW(kTag, "Steam: ipctool command %u not known here: an empty answer", cmd);
        }
        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_replies[local] = std::move(reply);
        }
        handled = true;
        *rc = 0;
    }
    if (option & 0x2) {  // MACH_RCV_MSG
        std::vector<uint8_t> reply;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            auto it = g_replies.find(rcv_name);
            if (it == g_replies.end()) return handled;
            reply = std::move(it->second);
            g_replies.erase(it);
        }
        std::memcpy(h, reply.data(), std::min<size_t>(reply.size(), rcv_size));
        *rc = rcv_size ? 0 : 0x10004004;  // MACH_RCV_TOO_LARGE: no room at all
        return true;
    }
    return handled;
}

bool register_steam_bridge(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld) {
    if (!steam_bridge_enabled()) return false;
    g_lib_dir = std::getenv("MACHLATOR_STEAM_LIBDIR");
    const char* app = std::getenv("SteamAppId");
    MLR_LOGI(kTag, "Steam mode: the game's own libsteam_api.dylib is used, with Valve's Android client from %s "
             "(SteamAppId %s, Steam host at %s)", g_lib_dir.c_str(), app ? app : "<not set>",
             std::getenv("Steam3Master") ? std::getenv("Steam3Master") : "<not set>");
    auto reg = [&](const char* lib, const char* name, auto fn) {
        resolver.register_host_library_symbol(lib, name, ::machlator::x86::host_fn(fn));
    };
    const char* sys = "libSystem.B.dylib";
    reg(sys, "_bootstrap_look_up", &bootstrap_look_up);
    reg(sys, "_bootstrap_port", &g_bootstrap_port);

    dyld.add_host_provided_dylib("steamclient.dylib");
    const char* sc = "steamclient.dylib";
    reg(sc, "_CreateInterface", &sc_create_interface);
    reg(sc, "_Steam_BGetCallback", &sc_get_callback);
    reg(sc, "_Steam_FreeLastCallback", &sc_free_last_callback);
    reg(sc, "_Steam_GetAPICallResult", &sc_get_api_call_result);
    reg(sc, "_Steam_ReleaseThreadLocalMemory", &sc_release_tlm);
    reg(sc, "_Steam_IsKnownInterface", &sc_is_known_interface);
    reg(sc, "_Steam_NotifyMissingInterface", &sc_notify_missing);
    reg(sc, "_Breakpad_SteamMiniDumpInit", &sc_breakpad_init);
    reg(sc, "_Breakpad_SteamSetAppID", &sc_breakpad_u32);
    reg(sc, "_Breakpad_SteamSetSteamID", &sc_breakpad_u64);
    reg(sc, "_Breakpad_SteamWriteMiniDumpSetComment", &sc_breakpad_comment);
    reg(sc, "_Breakpad_SteamWriteMiniDumpUsingExceptionInfoWithBuildId", &sc_breakpad_write);
    reg(sc, "_SteamMiniDumpInit", &sc_breakpad_init);
    reg(sc, "_SteamWriteMiniDumpSetComment", &sc_breakpad_comment);
    reg(sc, "_SteamWriteMiniDumpUsingExceptionInfoWithBuildId", &sc_breakpad_write);

    g_dyld_rt = &dyld;
    if (const char* dlc = std::getenv("MACHLATOR_STEAM_DLC")) {
        for (const char* p = dlc; *p;) {
            char* end = nullptr;
            const unsigned long id = std::strtoul(p, &end, 10);
            if (end == p) break;
            if (id > 0 && id <= UINT32_MAX) g_installed_dlc.push_back(static_cast<uint32_t>(id));
            p = *end == ',' ? end + 1 : end;
        }
    }
    if (const char* apps = std::getenv("MACHLATOR_STEAM_APPS")) {
        const std::string all = apps;
        for (size_t at = 0; at < all.size();) {
            const size_t end = std::min(all.find('\n', at), all.size());
            const std::string line = all.substr(at, end - at);
            at = end + 1;
            const size_t eq = line.find('=');
            if (eq == std::string::npos || eq + 1 >= line.size()) continue;
            const unsigned long id = std::strtoul(line.c_str(), nullptr, 10);
            if (id > 0 && id <= UINT32_MAX) g_installed_apps.emplace_back(static_cast<uint32_t>(id), line.substr(eq + 1));
        }
    }
    // Always in Steam mode: the lobby list functions are only passed through and written down (steam_api_hook).
    darwin::set_dlsym_hook("libsteam_api.dylib", &steam_api_hook);
    if (!g_installed_dlc.empty()) {
        std::string ids;
        for (uint32_t id : g_installed_dlc) ids += (ids.empty() ? "" : ", ") + std::to_string(id);
        MLR_LOGI(kTag, "Steam: add-ons the launcher installed for this game: %s (BIsDlcInstalled says so for the ones "
                 "the account owns)", ids.c_str());
    } else {
        MLR_LOGI(kTag, "Steam: the launcher names no installed add-on for this game");
    }
    return true;
}

}  // namespace machlator::frameworks
