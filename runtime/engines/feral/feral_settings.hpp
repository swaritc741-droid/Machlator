#pragma once

// The settings file of a game Feral Interactive brought to the Mac: Windows' registry as text, keys inside keys (see
// feral_port.cpp). Text in, text out: tested on the PC (tests/test_feral/run_feral_settings_test.py).

#include <string>
#include <string_view>

namespace machlator::engines::feral {

// The settings of a game that has none yet: only the way to its "Setup".
inline std::string empty_settings(const std::string& maker, const std::string& game) {
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<registry>\n";
    const std::string keys[] = {"HKEY_CURRENT_USER", "Software", maker, game, "Setup"};
    std::string pad = "    ";
    for (const std::string& k : keys) {
        out += pad + "<key name=\"" + k + "\">\n";
        pad += "    ";
    }
    for (size_t i = 0; i < std::size(keys); ++i) {
        pad.resize(pad.size() - 4);
        out += pad + "</key>\n";
    }
    return out + "</registry>\n";
}

// Gives the whole number `name` of the game's "Setup" this value: put in when it is not there. False when the text has no
// such key, or is none of these files.
inline bool set_number(std::string& text, std::string_view name, int value) {
    constexpr std::string_view kSetup = "<key name=\"Setup\">";
    const size_t setup = text.find(kSetup);
    if (setup == std::string::npos) return false;
    const std::string number = std::to_string(value);
    const std::string mark = "<value name=\"" + std::string(name) + "\"";
    const size_t end = text.find("</key>", setup);
    if (const size_t at = text.find(mark, setup); at < end) {
        const size_t from = text.find('>', at), to = text.find("</value>", at);
        if (from >= to || to == std::string::npos) return false;
        text.replace(from + 1, to - from - 1, number);
        return true;
    }
    const size_t line = text.rfind('\n', setup) + 1;  // 0 when it is the first line
    const std::string pad(text, line, text.find_first_not_of(" \t", line) - line);
    text.insert(setup + kSetup.size(), "\n" + pad + "    " + mark + " type=\"integer\">" + number + "</value>");
    return true;
}

// What the options window would have left behind (feral_port.cpp): not to be shown again, and the size of the picture. It is
// the screen's, the one display mode there is here. The games' own first choice is 1600x900, "or nearest good match", which
// the window finds and keeps. With a size no mode has, Sleeping Dogs takes the nearest and starts its graphics anew at the
// first frame, in the middle of loading, before the menus it tells of that are made: a crash.
inline bool without_options_window(std::string& text, int width, int height) {
    if (!set_number(text, "GameOptionsDialogShown", 1) || !set_number(text, "GameOptionsDialogShouldShow", 0)) return false;
    return width <= 0 || height <= 0 || (set_number(text, "ScreenW", width) && set_number(text, "ScreenH", height));
}

}  // namespace machlator::engines::feral
