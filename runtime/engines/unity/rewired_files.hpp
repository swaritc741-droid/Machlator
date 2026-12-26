// Whether a Unity game on Mono was made for Windows and converted to a Mac build, by the files of Rewired, its input library,
// among the managed ones (Contents/Resources/Data/Managed).
//
// Rewired's own part for a system is a library of its own: Rewired_OSX.dll (Rewired_OSX_Lib.dll in older versions) in Mac
// builds, Rewired_Windows.dll in Windows ones; Rewired_Core.dll is in both. A converter puts a Mac player under the managed
// libraries of the Windows game, which then has the Windows part and no Mac one, and numbers a pad's buttons as on Windows.
// Mac builds with the parts of other systems beside their own exist too, so the Mac part decides.
//
// The launcher has the same rule for its check box (RuntimeVars.kt, windowsRewired): change both.
// Plain C++ without the runtime: tests/test_metal_logic/hid_pad_test.cpp drives it.
#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace machlator::engines::unity {

struct RewiredFiles {
    std::vector<std::string> names;  // Rewired's libraries that are there, sorted
    bool windows = false;            // among them its part for Windows
    bool mac = false;                // and the one for the Mac
    bool converted() const { return windows && !mac; }
};

inline RewiredFiles rewired_files(const std::vector<std::string>& managed) {
    const auto starts = [](std::string_view s, std::string_view with) { return s.substr(0, with.size()) == with; };
    RewiredFiles r;
    for (const std::string& f : managed) {
        constexpr std::string_view kDll = ".dll";
        if (!starts(f, "Rewired_") || f.size() < kDll.size() || f.compare(f.size() - kDll.size(), kDll.size(), kDll) != 0) continue;
        r.names.push_back(f);
        r.windows = r.windows || starts(f, "Rewired_Windows");
        r.mac = r.mac || starts(f, "Rewired_OSX");
    }
    std::sort(r.names.begin(), r.names.end());
    return r;
}

// Whether the pad is shown as the converted Windows games need it. `asked` is the player's word on it
// (MACHLATOR_PAD_XINPUT_ORDER, nullptr when not set): "1" = yes, "0" = no, anything else leaves it to the files.
inline bool pad_as_on_windows(const RewiredFiles& files, const char* asked) {
    const std::string_view a = asked ? asked : "";
    if (a == "1") return true;
    if (a == "0") return false;
    return files.converted();
}

}  // namespace machlator::engines::unity
