#pragma once

#include <string>
#include <vector>

namespace machlator::game {

// What the runner has to know about a macOS program before it can start it, read from its path and its first bytes.
// Plain file reading, no Android or game state: tested on the PC (tests/test_loader/run_program_image_test.py).

// `path` without "." / ".." / doubled slashes, resolved by name only (links are not followed, so the path keeps the
// game folder's own spelling, which the path mappings compare with). A relative path is taken from `cwd`.
std::string normalize_program_path(const std::string& path, const std::string& cwd);

// The bundle an executable is the program of: "<...>/X.app" for "<...>/X.app/Contents/MacOS/<file>" (the innermost
// one, as +[NSBundle mainBundle] answers on a Mac), "" for a program outside of Contents/MacOS.
std::string bundle_of_executable(const std::string& exe_path);

// True when `path` lies inside the folder `dir`.
bool path_inside(const std::string& path, const std::string& dir);

enum class ProgramKind {
    kMissing,      // no such file
    kNotAFile,     // a folder, a device
    kArm64,        // a Mach-O executable with arm64 code: can be started
    kX86_64,       // a Mach-O executable whose only code is x86_64: runs through libocerz.so
    kOtherCpu,     // a Mach-O executable without arm64 or x86_64 code
    kScript,       // "#!..."
    kUnknown,      // anything else, a Mach-O library included
};
ProgramKind probe_program(const std::string& path);
const char* program_kind_text(ProgramKind kind);

// True when the arm64 code of the Mach-O file `path` needs the library with the file name `library` ("libswiftCore.dylib")
// to start: a dependency of its own that is not a weak one. False for a file that cannot be read.
bool program_needs_library(const std::string& path, const std::string& library);

// <key>name</key><string>value</string> of an XML property list; "" when absent or the list is binary.
std::string xml_plist_string(const std::string& text, const std::string& key);

// The arguments (argv[0] included) of a program started by another one through exec: what the caller passed, then the
// player's own ones (`extra`) it did not hand on. argv[0] is `exe_path` when the caller passed none.
std::vector<std::string> exec_arguments(const std::vector<std::string>& passed, const std::string& exe_path,
                                        const std::vector<std::string>& extra);

}  // namespace machlator::game
