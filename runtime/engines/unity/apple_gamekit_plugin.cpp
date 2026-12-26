// Unity games with Apple's own GameKit plug-in (GameKitWrapper.bundle, beside it AppleCoreNativeMac.bundle), as the App Store
// edition of Valheim has it. The plug-in is written in Swift, and Swift's library is not here: its first real call,
// GKLocalPlayer_SetAuthenticateHandler at the game's start, went through missing functions (_swift_once,
// _swift_isUniquelyReferenced_nonNull_native) and read address 0x10 (issues 150 and 153).
//
// The plug-in is used through dlsym alone (Mono's P/Invoke), so the names it exports are answered here instead: the player
// is not signed in to Game Center, told as on a Mac by the error callback on the main queue. The rest of the wrapper needs
// a signed-in player or shows Apple's windows: it does nothing and returns 0. The error then goes back through
// AppleCoreNativeMac, whose NSError_* functions are Swift too; they are answered from the runtime's NSError. Its other
// functions (NSObject, NSString: Objective-C) stay its own.

#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../core/logger.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/engine_module.hpp"
#include "../../objc/objc_runtime.hpp"

extern "C" uint8_t darwin_dispatch_main_q[256];
extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*));

namespace machlator::engines::unity {
namespace {

constexpr const char* kTag = "MLR_UNITY";

template <typename R = void*, typename... A>
R msg(const void* obj, const char* sel, A... args) {
    using Fn = R (*)(const void*, objc::SEL, A...);
    return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(obj, objc::register_selector(sel), args...);
}

// The managed side's callbacks: a task id, then an object the callee releases (NSObject_Free).
using TaskCallback = void (*)(int64_t task, void* object);

struct PendingSignIn {
    int64_t task;
    TaskCallback failed;
};

void set_authenticate_handler(int64_t task, TaskCallback /*signed_in*/, TaskCallback failed) {
    MLR_LOGI(kTag, "Apple's GameKit plug-in: no Game Center here, the game is told that the player is not signed in");
    if (!failed) return;
    darwin_dispatch_async_f(darwin_dispatch_main_q, new PendingSignIn{task, failed}, +[](void* p) {
        const PendingSignIn call = *static_cast<PendingSignIn*>(p);
        delete static_cast<PendingSignIn*>(p);
        static void* const s_domain = frameworks::cf_make_string("GKErrorDomain");
        constexpr int64_t kNotAuthenticated = 6;  // GKErrorNotAuthenticated
        void* const error = msg(objc::lookup_class("NSError"), "errorWithDomain:code:userInfo:", s_domain, kNotAuthenticated,
                                static_cast<void*>(nullptr));
        call.failed(call.task, msg(error, "retain"));
    });
}

void* local_player() { return msg(msg(objc::lookup_class("GKLocalPlayer"), "localPlayer"), "retain"); }

// Any other call: accepted and not answered. The registers of up to eight arguments are left alone; 0 is false, no object.
uint64_t nothing() { return 0; }

void* gamekit_symbol(const char* name, void* real) {
    if (!real || std::strncmp(name, "Unity", 5) == 0) return real;
    if (std::strcmp(name, "GKLocalPlayer_SetAuthenticateHandler") == 0 || std::strcmp(name, "GKLocalPlayer_Authenticate") == 0) {
        return reinterpret_cast<void*>(&set_authenticate_handler);
    }
    if (std::strcmp(name, "GKLocalPlayer_GetLocal") == 0) return reinterpret_cast<void*>(&local_player);
    return reinterpret_cast<void*>(&nothing);
}

// Text for the managed side, which frees it.
char* text_of(void* string) { return ::strdup(string ? frameworks::cf_string_utf8(string).c_str() : ""); }

void* core_symbol(const char* name, void* real) {
    if (!real) return real;
    const auto is = [name](const char* s) { return std::strcmp(name, s) == 0; };
    if (is("NSError_GetCode")) return reinterpret_cast<void*>(+[](void* e) -> int64_t { return e ? msg<int64_t>(e, "code") : 0; });
    if (is("NSError_GetDomain")) return reinterpret_cast<void*>(+[](void* e) { return text_of(e ? msg(e, "domain") : nullptr); });
    if (is("NSError_GetLocalizedDescription")) {
        return reinterpret_cast<void*>(+[](void* e) { return text_of(e ? msg(e, "localizedDescription") : nullptr); });
    }
    // No dictionary, no advice, no reason: the managed side takes null for each.
    if (is("NSError_GetUserInfo") || is("NSError_GetLocalizedRecoverySuggestion") || is("NSError_GetLocalizedFailureReason")) {
        return reinterpret_cast<void*>(&nothing);
    }
    if (is("NSObject_Free")) {
        return reinterpret_cast<void*>(+[](void* o) {
            if (o) msg<void>(o, "release");
        });
    }
    return real;
}

void look_for_plugin(game::LaunchArgs& la) {
    if (la.contents_dir.empty() || ::access((la.contents_dir + "/PlugIns/GameKitWrapper.bundle").c_str(), F_OK) != 0) return;
    darwin::set_dlsym_hook("GameKitWrapper", &gamekit_symbol);
    darwin::set_dlsym_hook("AppleCoreNativeMac", &core_symbol);
    MLR_LOGI(kTag, "Apple's GameKit plug-in is in this game (Swift, which is not here): the runtime answers its calls");
}

game::LaunchArgsHookRegistration g_registration(&look_for_plugin);

}  // namespace
}  // namespace machlator::engines::unity
