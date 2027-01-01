// Ubisoft's online client library (onlinecoreclient), as a Mac App Store build of a Ubisoft game brings it along. Its
// class StoreKitHandler is written in Swift on top of StoreKit 2 (Transaction.currentEntitlements, AppTransaction);
// the game's own Objective-C code calls it to learn which add-ons the player owns and to fetch the game's purchase
// record for Ubisoft's servers. Neither the Swift runtime nor StoreKit 2 is here, and its first Swift call ended the
// game (Assassin's Creed Shadows, 2026-12-18: swift_getTypeByMangledNameInContext2 unresolved, SIGSEGV one second after
// the first frame).
//
// Its four methods are answered instead, as a Mac with no purchases of the player's would answer them: no add-on is
// owned, the purchase record cannot be had, there is no receipt. The completion handlers are called on a global queue,
// as the Swift code calls them, with the arguments the game's own blocks read (count / enumeration of an array, a BOOL,
// a data object, each followed by an NSError):
//   GetEntitlementsWithCompletionHandler:                       ^(NSArray* ids, NSError* error)   -> nil, nil
//   CheckOwnershipForProductWithProductId:completionHandler:    ^(BOOL owned, NSError* error)     -> NO, nil
//   GetFullProductPurchaseInfoWithFirstTry:completionHandler:   ^(NSData* transaction, NSError*)  -> nil, nil
//   FetchReceipt                                                -> nil
// The game's blocks take "nil and no error" as an empty answer (its own error code 1 for the purchase record). No game
// is named in the code: the class is found by its Swift name in any image that brings it.

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <string>

#include "../../core/logger.hpp"
#include "../../game/engine_module.hpp"
#include "../../graphics/metal/metal_api.hpp"
#include "../../objc/objc_runtime.hpp"

extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*));
extern "C" void* darwin_dispatch_get_global_queue(long identifier, unsigned long flags);

namespace machlator::engines::ubisoft {
namespace {

constexpr const char* kTag = "MLR_UBI";
constexpr const char* kHandlerClass = "_TtC16onlinecoreclient15StoreKitHandler";  // onlinecoreclient.StoreKitHandler

std::atomic<uint32_t> g_call_logs{0};

void log_call(const char* what, const char* answer) {
    if (g_call_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI(kTag, "onlinecoreclient StoreKitHandler %s: answered %s (StoreKit 2 is not here; first 16 logged)", what,
                 answer);
    }
}

// The block's invoke(block, 0, nil) on a global queue; the block is copied first (the game passes a stack block).
void complete_empty(void* block) {
    if (!block) return;
    void* copy = darwin_Block_copy(block);
    darwin_dispatch_async_f(darwin_dispatch_get_global_queue(0, 0), copy, +[](void* b) {
        using Fn = void (*)(void*, uintptr_t, void*);
        if (auto fn = *reinterpret_cast<Fn*>(static_cast<uint8_t*>(b) + 0x10)) fn(b, 0, nullptr);
        darwin_Block_release(b);
    });
}

void get_entitlements(void*, objc::SEL, void* block) {
    log_call("GetEntitlements", "no add-on owned");
    complete_empty(block);
}

void check_ownership(void*, objc::SEL, void* /*product_id*/, void* block) {
    log_call("CheckOwnershipForProduct", "not owned");
    complete_empty(block);
}

void get_full_product_purchase_info(void*, objc::SEL, bool /*first_try*/, void* block) {
    log_call("GetFullProductPurchaseInfo", "no purchase record");
    complete_empty(block);
}

void* fetch_receipt(void*, objc::SEL) {
    log_call("FetchReceipt", "no receipt");
    return nullptr;
}

// The game's saved settings (2026-12-18): Ubisoft's Anvil games keep them in <HOME>/Documents/<game>.ini (Assassin's
// Creed Shadows: ACShadows.ini). Logged whole once per start, values of keys that look like credentials hidden, so
// the keys that set graphics quality are known when the game ends before its menu can be reached.
void log_saved_settings() {
    const char* home = std::getenv("HOME");
    if (!home) return;
    const std::string docs = std::string(home) + "/Documents";
    DIR* d = opendir(docs.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (n.size() < 5 || n.compare(n.size() - 4, 4, ".ini") != 0) continue;
        const std::string path = docs + "/" + n;
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_size > 128 * 1024) {
            MLR_LOGI(kTag, "Saved settings %s: %lld bytes (too large to log)", n.c_str(), static_cast<long long>(st.st_size));
            continue;
        }
        std::ifstream f(path);
        std::string all, l;
        size_t lines = 0;
        while (std::getline(f, l)) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (l.empty()) continue;
            ++lines;
            std::string low = l;
            for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            const size_t eq = l.find('=');
            if (eq != std::string::npos && (low.find("password") != std::string::npos ||
                                            low.find("token") != std::string::npos ||
                                            low.find("secret") != std::string::npos ||
                                            low.find("ticket") != std::string::npos)) {
                l = l.substr(0, eq + 1) + "***";  // never a credential in the log
            }
            all += (all.empty() ? "" : " | ") + l;
        }
        const size_t parts = std::max<size_t>(1, (all.size() + 1699) / 1700);
        MLR_LOGI(kTag, "Saved settings %s: %lld bytes, %zu lines, in %zu parts:", n.c_str(),
                 static_cast<long long>(st.st_size), lines, parts);
        for (size_t o = 0, part = 1; o < all.size(); o += 1700, ++part) {
            MLR_LOGI(kTag, "Saved settings %s part %zu: %s", n.c_str(), part, all.substr(o, 1700).c_str());
        }
    }
    closedir(d);
}

void on_classes(const loader::LoadedImage& /*img*/) {
    static std::atomic<bool> done{false};
    if (done.load(std::memory_order_acquire)) return;
    objc::ObjcClass* cls = objc::lookup_class(kHandlerClass);
    if (!cls || !cls->from_game) return;
    done.store(true, std::memory_order_release);
    objc::register_method(cls, "GetEntitlementsWithCompletionHandler:", ::machlator::x86::host_fn(&get_entitlements));
    objc::register_method(cls, "CheckOwnershipForProductWithProductId:completionHandler:",
                          ::machlator::x86::host_fn(&check_ownership));
    objc::register_method(cls, "GetFullProductPurchaseInfoWithFirstTry:completionHandler:",
                          ::machlator::x86::host_fn(&get_full_product_purchase_info));
    objc::register_method(cls, "FetchReceipt", ::machlator::x86::host_fn(&fetch_receipt));
    MLR_LOGI(kTag, "onlinecoreclient StoreKitHandler (Swift, StoreKit 2) found: its 4 store methods answered by the "
             "runtime (no add-ons, no purchase record, no receipt)");
    // The Anvil engine's compute shaders write indirect draws of 0 indices x 4294967295 instances (log 20261219_024851:
    // the GPU hung 3 s on one). Before the first draw: the choice is read there.
    gfx::metal::leave_out_empty_indirect_draws();
    log_saved_settings();
}

game::ClassesHookRegistration g_registration(&on_classes);

}  // namespace
}  // namespace machlator::engines::ubisoft
