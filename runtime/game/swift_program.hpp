#pragma once

#include <string>

namespace machlator::loader {
class DyldRuntime;
}

namespace machlator::game {

// Mac programs written in Swift. Their code calls Apple's libswiftCore.dylib and the libraries around it, which on a Mac
// are a part of the system (/usr/lib/swift). Swift's own project publishes them for macOS; with them at hand such a program
// is loaded like any other, its libraries as guest images. Without them nothing changes: a game with a Swift plug-in
// starts as it always did.

// The folder with those libraries ("<...>/libswiftCore.dylib"), as the launcher keeps it. "" = none. Before the game starts.
void set_swift_library_dir(const std::string& dir);

// The folder to load the Swift libraries of `exe` from: the launcher's, else the program's own Contents/Frameworks (Xcode
// puts them there for a program that is to run on an older macOS). "" when the program does not need libswiftCore.dylib by
// itself, or the library is nowhere (told in the log).
std::string swift_libraries_for(const std::string& exe);

// What a program with those libraries needs of the runtime, before anything of ObjC is made: classes that keep the
// addresses Swift knows them by, and references counted as the compiler counts them.
void prepare_for_swift();
// The libraries by their names on a Mac.
void use_swift_libraries(loader::DyldRuntime& dyld, const std::string& dir);

}  // namespace machlator::game
