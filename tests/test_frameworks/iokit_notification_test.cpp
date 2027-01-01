// once IONotificationPortDestroy runs in a notification callback, no further callback of that port may run.
// The real runtime/frameworks/iokit_hid.cpp is included below; the stubs after it are the five runtime services the
// file needs on a PC (logging, autorelease pools, object release, and creation of its host run-loop source).

#include "../../runtime/frameworks/iokit_hid.cpp"

#include <cstdio>

namespace machlator {
void log_msg(LogLevel, const char*, const char*, ...) {}
}

namespace machlator::objc {
void release_object(ObjcObject*) {}
void* autorelease_pool_push() { return nullptr; }
void autorelease_pool_pop(void*) {}
}

namespace machlator::frameworks {
void* rl_source_create_host(void* info, void (*)(void*)) { return info; }
}

namespace {

int g_failed = 0;
#define CHECK(x) ((x) ? void() : (void)(++g_failed, std::printf("FAILED line %d: %s\n", __LINE__, #x)))

struct State {
    void* port = nullptr;
    int first = 0;
    int second = 0;
};

void first_callback(void* refcon, uint32_t) {
    auto* s = static_cast<State*>(refcon);
    ++s->first;
    machlator::frameworks::port_destroy(s->port);
}

void second_callback(void* refcon, uint32_t) {
    ++static_cast<State*>(refcon)->second;
}

}  // namespace

int main() {
    using namespace machlator::frameworks;
    State s;
    s.port = port_create(0);
    auto* port = static_cast<NotificationPort*>(s.port);
    // Two hot-plug notifications are already due. The matching dictionaries are only owned pointers here; the test's
    // release_object stub does nothing with them.
    port->watches.push_back({reinterpret_cast<void*>(1), first_callback, &s, 101, true});
    port->watches.push_back({reinterpret_cast<void*>(1), second_callback, &s, 102, true});

    port_perform(port);

    CHECK(s.first == 1);
    CHECK(s.second == 0);  // no callback may run after IONotificationPortDestroy
    std::printf(g_failed ? "iokit notification port: FAILED (%d)\n" : "iokit notification port: OK\n", g_failed);
    return g_failed ? 1 : 0;
}
