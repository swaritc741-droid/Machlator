#pragma once

// Installer packages a Mac game brings beside its program for what it wants to find on the Mac. Nothing of Apple's
// Installer runs here, and where the game only looks whether the thing is installed, that is all it needs: ENDLESS Legend
// lists /Library/Frameworks/Mono.framework/Versions for a version from 3.4 on, starts the package's installer when there is
// none and waits for it with a black screen (log of 2026-12-29). Free of Android: tests/test_unity/packages_beside_test.cpp.

#include <cctype>
#include <string>
#include <string_view>

namespace machlator::game {

// The folder a Mac has once `file` was installed, below its root; "" for any other file.
// "MonoFramework-MDK-4.8.0.macos10.xamarin.universal.pkg" -> "/Library/Frameworks/Mono.framework/Versions/4.8.0"
inline std::string installed_by_package(std::string_view file) {
    constexpr std::string_view kEnd = ".pkg";
    if (file.size() <= kEnd.size() || file.substr(file.size() - kEnd.size()) != kEnd) return {};
    std::string_view rest = file;
    for (std::string_view start : {std::string_view("MonoFramework-MDK-"), std::string_view("MonoFramework-MRE-")}) {
        if (file.substr(0, start.size()) == start) rest = file.substr(start.size());
    }
    if (rest.size() == file.size()) return {};
    std::string version;
    int parts = 0;
    for (size_t i = 0; i < rest.size();) {  // numbers with dots between them
        size_t end = i;
        while (end < rest.size() && std::isdigit(static_cast<unsigned char>(rest[end]))) ++end;
        if (end == i) break;
        version += (parts ? "." : "") + std::string(rest.substr(i, end - i));
        ++parts;
        if (end >= rest.size() || rest[end] != '.') break;
        i = end + 1;
    }
    return parts < 2 ? std::string() : "/Library/Frameworks/Mono.framework/Versions/" + version;
}

}  // namespace machlator::game
