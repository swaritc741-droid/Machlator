// inet_pton / inet_ntop as a macOS game calls them: with Darwin's AF_INET6 (30), not bionic's (10). Unity's curl and
// Mono's resolver print every resolved address this way (Magic The Gathering Arena).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <cstdio>
#include <cstring>

extern "C" int darwin_inet_pton(int af, const char* src, void* dst);
extern "C" const char* darwin_inet_ntop(int af, const void* src, char* dst, socklen_t size);

namespace {
constexpr int kDarwinInet6 = 30;
constexpr int kDarwinInet = 2;
int g_failed = 0;
void check(bool ok, const char* what) {
    if (!ok) ++g_failed;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}
}  // namespace

int main() {
    in6_addr a6{};
    check(darwin_inet_pton(kDarwinInet6, "2606:4700::6810:84e5", &a6) == 1, "inet_pton(AF_INET6 = 30) parses an IPv6 address");
    char buf[INET6_ADDRSTRLEN] = {};
    const char* r = darwin_inet_ntop(kDarwinInet6, &a6, buf, sizeof buf);
    check(r && std::strcmp(buf, "2606:4700::6810:84e5") == 0, "inet_ntop(AF_INET6 = 30) prints it back");
    check(darwin_inet_ntop(kDarwinInet6, &in6addr_loopback, buf, sizeof buf) && std::strcmp(buf, "::1") == 0,
          "inet_ntop(30) of ::1");
    in_addr a4{};
    check(darwin_inet_pton(kDarwinInet, "93.184.216.34", &a4) == 1, "inet_pton(AF_INET = 2) unchanged");
    check(darwin_inet_ntop(kDarwinInet, &a4, buf, sizeof buf) && std::strcmp(buf, "93.184.216.34") == 0,
          "inet_ntop(AF_INET = 2) unchanged");
    check(darwin_inet_pton(kDarwinInet6, "not an address", &a6) == 0, "inet_pton(30) still rejects a bad string");
    std::printf("%s\n", g_failed ? "FAILED" : "all passed");
    return g_failed ? 1 : 0;
}
