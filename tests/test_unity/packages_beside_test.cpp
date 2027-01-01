// runtime/game/packages_beside.hpp: what an installer package beside a game leaves on a Mac.
//   g++ -std=c++20 -O1 tests/test_unity/packages_beside_test.cpp && ./a.out

#include <cstdio>

#include "../../runtime/game/packages_beside.hpp"

int main() {
    using machlator::game::installed_by_package;
    const std::string dir = "/Library/Frameworks/Mono.framework/Versions/";
    const struct { const char* file; std::string want; } cases[] = {
        {"MonoFramework-MDK-4.8.0.macos10.xamarin.universal.pkg", dir + "4.8.0"},
        {"MonoFramework-MRE-5.20.1.34.macos10.xamarin.universal.pkg", dir + "5.20.1.34"},
        {"MonoFramework-MDK-3.4.pkg", dir + "3.4"},
        {"MonoFramework-MDK-4.pkg", ""},   // no version of a framework
        {"MonoFramework-MDK-.pkg", ""},
        {"MonoFramework-MDK-4.8.0.dmg", ""},
        {"MonoFramework.pkg", ""},
        {"Other-4.8.0.pkg", ""},
        {".pkg", ""},
        {"", ""},
    };
    int failed = 0;
    for (const auto& c : cases) {
        const std::string got = installed_by_package(c.file);
        if (got == c.want) continue;
        ++failed;
        std::printf("FAILED '%s': '%s', not '%s'\n", c.file, got.c_str(), c.want.c_str());
    }
    std::printf("packages beside a game: %zu checks, %d failed\n", std::size(cases), failed);
    return failed ? 1 : 0;
}
