#include "swift_program.hpp"

#include <sys/stat.h>

#include "../core/logger.hpp"
#include "../loader/dyld_compat.hpp"
#include "../objc/objc_runtime.hpp"
#include "program_image.hpp"

namespace machlator::game {
namespace {
constexpr const char* kTag = "MLR_SWIFT";
constexpr const char* kCore = "libswiftCore.dylib";

std::string g_library_dir;

bool is_file(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
}  // namespace

void set_swift_library_dir(const std::string& dir) { g_library_dir = dir; }

std::string swift_libraries_for(const std::string& exe) {
    if (!program_needs_library(exe, kCore)) return {};
    std::vector<std::string> places;
    if (!g_library_dir.empty()) places.push_back(g_library_dir);
    if (const std::string bundle = bundle_of_executable(exe); !bundle.empty()) places.push_back(bundle + "/Contents/Frameworks");
    for (const std::string& dir : places) {
        if (!is_file(dir + "/" + kCore)) continue;
        MLR_LOGI(kTag, "A program written in Swift: its libraries are taken from %s", dir.c_str());
        return dir;
    }
    MLR_LOGW(kTag, "A program written in Swift, and Swift's libraries for macOS (%s) are not on this phone: what of its code "
             "calls them cannot run", kCore);
    return {};
}

void prepare_for_swift() {
    objc::set_arc_program(true);
    objc::set_raw_class_identity(true);
    if (const auto* root = objc::lookup_class("NSObject"); reinterpret_cast<uintptr_t>(root) >> 56) {
        MLR_LOGW(kTag, "NSObject was made before the heap's pointer tags went off (%p): Swift may take one class for two",
                 static_cast<const void*>(root));
    }
}

void use_swift_libraries(loader::DyldRuntime& dyld, const std::string& dir) { dyld.set_system_library_dir("/usr/lib/swift/", dir); }

}  // namespace machlator::game
