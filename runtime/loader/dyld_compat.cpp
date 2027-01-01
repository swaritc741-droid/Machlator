#include "dyld_compat.hpp"

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <strings.h>

#include "../core/logger.hpp"
#include "../core/boot_phase.hpp"

namespace machlator::loader {
namespace {

constexpr const char* kTag = "MLR_DYLD";

bool is_apple_system_path(const std::string& name) {
    return name.rfind("/System/Library/", 0) == 0 ||
           name.rfind("/usr/lib/", 0) == 0;
}

// Crash reporters a game bundles: they install signal and Mach exception handlers and send reports home, nothing the
// game needs to run, and the Swift ones need a Swift runtime the runtime does not have. Treated as absent, as a missing
// bundled dylib is: their classes become placeholders and their setup calls return nil. Hades II's Backtrace.framework
// (Swift, around PLCrashReporter) crashed it at launch in Foundation.URL. Also the library form some ship as:
// libSentry.dylib, libsentry.macos.release.dylib (Sentry's Cocoa SDK and Godot addon, Slay the Spire 2), libCrashlytics.dylib.
bool is_crash_reporter(const std::string& name) {
    static constexpr const char* kNames[] = {"Backtrace", "Sentry", "Crashlytics", "FirebaseCrashlytics",
                                             "Bugsnag", "CrashReporter", "Raygun4Apple", "Instabug"};
    // The framework's binary: <Name>.framework/<Name> or <Name>.framework/Versions/<v>/<Name>.
    const std::string base = dylib_basename(name);
    const bool is_framework = std::any_of(std::begin(kNames), std::end(kNames), [&](const char* n) {
        return base == n && name.find("/" + base + ".framework/") != std::string::npos;
    });
    if (is_framework) return true;
    // A library: lib<Name>.dylib or lib<Name>.<variant>.dylib, in any letter case (libSentry, libsentry.macos.release).
    // Not Backtrace: libbacktrace is a common helper that only reads the stack.
    if (base.size() <= 6 || base.compare(base.size() - 6, 6, ".dylib") != 0) return false;
    return std::any_of(std::begin(kNames), std::end(kNames), [&](const char* n) {
        if (std::strcmp(n, "Backtrace") == 0) return false;
        const std::string prefix = std::string("lib") + n;
        if (strncasecmp(base.c_str(), prefix.c_str(), prefix.size()) != 0) return false;
        const char next = base.size() > prefix.size() ? base[prefix.size()] : '\0';
        return next == '\0' || next == '.' || next == '-' || next == '_';
    });
}

// RssAnon / RssFile of this process from /proc/self/status, in KiB; false when it cannot be read.
bool read_rss_kib(long& anon_kib, long& file_kib) {
    anon_kib = file_kib = -1;
    FILE* f = std::fopen("/proc/self/status", "re");
    if (!f) return false;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        long v = 0;
        if (std::sscanf(line, "RssAnon: %ld", &v) == 1) {
            anon_kib = v;
        } else if (std::sscanf(line, "RssFile: %ld", &v) == 1) {
            file_kib = v;
        }
    }
    std::fclose(f);
    return anon_kib >= 0 && file_kib >= 0;
}

constexpr double kMiB = 1024.0 * 1024.0;

// Two paths of one file (Versions/Current and Versions/A of a framework are one file).
bool same_file(const std::string& a, const std::string& b) {
    std::error_code ec;
    return a == b || std::filesystem::equivalent(a, b, ec);
}

}  // namespace

void DyldRuntime::log_image_memory(const std::string& path, size_t first_new_image,
                                   const SymbolResolver::ExportNameStats& names_before) const {
    size_t images = 0, file_mapped = 0, file_heap = 0, file_kept = 0, linkedit_file = 0, linkedit_anon = 0;
    for (size_t i = first_new_image; i < images_.size(); ++i) {
        const ImageMemoryStats& m = images_[i]->memory;
        ++images;
        (m.file_mapped ? file_mapped : file_heap) += m.file_size;
        if (!m.file_released) file_kept += m.file_size;
        linkedit_file += m.linkedit_file_backed;
        linkedit_anon += m.linkedit_size - m.linkedit_file_backed;
    }
    const SymbolResolver::ExportNameStats names = resolver_.export_name_stats();
    long anon_kib = -1, file_kib = -1;
    const bool rss = read_rss_kib(anon_kib, file_kib);
    if (!rss) MLR_LOGW(kTag, "/proc/self/status gives no RssAnon / RssFile: the image memory line has no RSS");
    MLR_LOGI(kTag, "Image memory after loading %s (%zu images): files read through file mappings %.1f MiB, not copied "
             "to the heap (heap reads %.1f MiB; files kept after mapping %.1f MiB); __LINKEDIT file-backed %.1f MiB "
             "instead of anonymous (copied %.1f MiB); %zu export names left in __LINKEDIT, %.1f MiB of strings not "
             "copied (%zu copied, %.1f MiB); RssAnon %.1f MiB, RssFile %.1f MiB",
             dylib_basename(path).c_str(), images, file_mapped / kMiB, file_heap / kMiB, file_kept / kMiB,
             linkedit_file / kMiB, linkedit_anon / kMiB, names.in_image - names_before.in_image,
             (names.in_image_bytes - names_before.in_image_bytes) / kMiB, names.copied - names_before.copied,
             (names.copied_bytes - names_before.copied_bytes) / kMiB, rss ? anon_kib / 1024.0 : -1.0,
             rss ? file_kib / 1024.0 : -1.0);
}

DyldRuntime::DyldRuntime(SymbolResolver& resolver) : resolver_(resolver) {}

void DyldRuntime::set_executable_dir(const std::string& dir) {
    std::lock_guard lock(mtx_);
    executable_dir_ = dir;
}

void DyldRuntime::set_library_path(std::vector<std::string> dirs) {
    std::lock_guard lock(mtx_);
    library_path_ = std::move(dirs);
}

std::string DyldRuntime::find_in_library_path(const std::string& path_or_name) const {
    std::lock_guard lock(mtx_);
    const std::string base = dylib_basename(path_or_name);
    if (base.empty()) return {};
    for (const std::string& dir : library_path_) {
        std::error_code ec;
        const std::filesystem::path file = std::filesystem::absolute(std::filesystem::path(dir) / base, ec);
        if (!ec && std::filesystem::is_regular_file(file, ec)) return file.lexically_normal().string();
    }
    // A library has a second, plain name on a Mac, a link to the file with its version: libSDL2.dylib to
    // libSDL2-2.0.0.dylib. The phone's shared storage keeps no links, so the file itself is looked for (tModLoader, whose
    // start script makes that link).
    if (base.starts_with("lib") && base.ends_with(".dylib")) {
        const std::string stem = base.substr(0, base.size() - 6);
        for (const std::string& dir : library_path_) {
            std::error_code ec;
            for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                const std::string name = it->path().filename().string();
                const size_t at = stem.size();
                if (name.size() <= at + 7 || !name.starts_with(stem) || !name.ends_with(".dylib")) continue;
                if ((name[at] != '-' && name[at] != '.') || name[at + 1] < '0' || name[at + 1] > '9') continue;
                std::error_code ec2;
                const auto file = std::filesystem::absolute(it->path(), ec2);
                if (!ec2) return file.lexically_normal().string();
            }
        }
    }
    // A launcher can leave the working directory outside the running .app (Tiny Glade).
    // Only fall back for a leaf name or ../Frameworks/leaf, after the explicit search path.
    if (base.ends_with(".dylib") && !executable_dir_.empty() &&
        (path_or_name == base || path_or_name == "../Frameworks/" + base)) {
        const auto exe = std::filesystem::path(executable_dir_).lexically_normal();
        if (exe.filename() == "MacOS" && exe.parent_path().filename() == "Contents") {
            const auto candidate = exe.parent_path() / "Frameworks" / base;
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec)) return candidate.string();
        }
    }
    return {};
}

void DyldRuntime::add_host_provided_dylib(const std::string& basename) {
    std::lock_guard lock(mtx_);
    host_provided_.push_back(basename);
}

bool DyldRuntime::is_host_provided_dylib(const std::string& path_or_name) const {
    std::lock_guard lock(mtx_);
    const std::string base = dylib_basename(path_or_name);
    // In any letter case, as dlopen finds files: libSteam_api.dylib must give the shim, not the game's own copy.
    return std::any_of(host_provided_.begin(), host_provided_.end(),
                       [&](const std::string& h) { return strcasecmp(h.c_str(), base.c_str()) == 0; });
}

void DyldRuntime::set_system_library_dir(const std::string& prefix, const std::string& dir) {
    std::lock_guard lock(mtx_);
    system_library_prefix_ = prefix;
    system_library_dir_ = dir;
}

void DyldRuntime::add_system_library(const std::string& install_name, const std::string& file) {
    std::lock_guard lock(mtx_);
    system_libraries_[install_name] = file;
}

std::string DyldRuntime::system_library_file(const std::string& install_name) const {
    std::lock_guard lock(mtx_);
    if (auto it = system_libraries_.find(install_name); it != system_libraries_.end()) return it->second;
    if (system_library_dir_.empty() || system_library_prefix_.empty()) return {};
    if (install_name.compare(0, system_library_prefix_.size(), system_library_prefix_) != 0) return {};
    const std::string rest = install_name.substr(system_library_prefix_.size());
    if (rest.empty() || rest.find("..") != std::string::npos) return {};
    std::error_code ec;
    const std::filesystem::path file = std::filesystem::path(system_library_dir_) / rest;
    return std::filesystem::is_regular_file(file, ec) ? file.lexically_normal().string() : std::string();
}

std::string DyldRuntime::opened_library_file(const std::string& path) const {
    std::lock_guard lock(mtx_);
    return executable_ ? resolve_dylib_path(path, executable_->parsed) : path;
}

void DyldRuntime::set_before_initializers_hook(std::function<void()> hook) {
    std::lock_guard lock(mtx_);
    before_initializers_ = std::move(hook);
}

void DyldRuntime::set_image_mapped_hook(std::function<void(LoadedImage&)> hook) {
    std::lock_guard lock(mtx_);
    image_mapped_ = std::move(hook);
}

std::string DyldRuntime::last_error() const {
    std::lock_guard lock(mtx_);
    return last_error_;
}

std::string DyldRuntime::resolve_dylib_path(const std::string& dylib_ref, const ParsedImage& parent) const {
    namespace fs = std::filesystem;
    if (dylib_ref.rfind("@executable_path/", 0) == 0 && !executable_dir_.empty()) {
        std::string rel = dylib_ref.substr(std::strlen("@executable_path/"));
        return (fs::path(executable_dir_) / rel).lexically_normal().string();
    }
    if (dylib_ref.rfind("@loader_path/", 0) == 0) {
        std::string rel = dylib_ref.substr(std::strlen("@loader_path/"));
        fs::path parent_dir = fs::path(parent.path).parent_path();
        return (parent_dir / rel).lexically_normal().string();
    }
    if (dylib_ref.rfind("@rpath/", 0) == 0) {
        std::string rel = dylib_ref.substr(std::strlen("@rpath/"));
        // dyld's order: the loading image's own LC_RPATH entries (@executable_path / @loader_path expanded), then the
        // entries of the images that led to it (the main executable's chain), then the image's own directory. First
        // user of the last two: Stray 1.5 (UE4 4.27), whose PhysX / APEX / vorbis dylibs sit in
        // Engine/Binaries/ThirdParty/... and are found through "@loader_path/../../../Engine/..." entries; unresolved,
        // they were skipped as "weak dylib missing" and the game called their functions through null pointers.
        // From the Stray port.
        const std::string loader_dir = fs::path(parent.path).parent_path().string();
        for (const auto& rp : parent.rpaths) {
            std::string expanded = rp;
            if (expanded.rfind("@executable_path", 0) == 0 && !executable_dir_.empty()) {
                expanded = executable_dir_ + expanded.substr(std::strlen("@executable_path"));
            } else if (expanded.rfind("@loader_path", 0) == 0 && !loader_dir.empty()) {
                expanded = loader_dir + expanded.substr(std::strlen("@loader_path"));
            }
            fs::path candidate = (fs::path(expanded) / rel).lexically_normal();
            if (fs::exists(candidate)) {
                return candidate.string();
            }
            // "@rpath/libswift_Concurrency.dylib" with the run path /usr/lib/swift.
            if (std::string file = system_library_file(candidate.generic_string()); !file.empty()) return file;
        }
        for (const auto& rp : extra_rpaths_) {
            fs::path candidate = (fs::path(rp) / rel).lexically_normal();
            if (fs::exists(candidate)) {
                return candidate.string();
            }
            if (std::string file = system_library_file(candidate.generic_string()); !file.empty()) return file;
        }
        if (!loader_dir.empty()) {
            fs::path sibling = (fs::path(loader_dir) / rel).lexically_normal();
            if (fs::exists(sibling)) {
                return sibling.string();
            }
        }
        if (!executable_dir_.empty()) {
            fs::path fallback = (fs::path(executable_dir_) / ".." / "Frameworks" / rel).lexically_normal();
            if (fs::exists(fallback)) {
                return fallback.string();
            }
        }
    }
    return dylib_ref;
}

LoadedImage* DyldRuntime::load_image(const std::string& path, std::string& out_error, bool run_inits) {
    std::lock_guard lock(mtx_);
    const size_t images_before = images_.size();
    const SymbolResolver::ExportNameStats names_before = resolver_.export_name_stats();
    LoadedImage* img = load_image_locked(path, out_error, run_inits);
    if (images_.size() > images_before) log_image_memory(path, images_before, names_before);
    // The executable and its bundled dylibs: the dylibs were bound first; their weak binds now see the executable's
    // definitions (rebind_weak_imports). Before any initializer when the runner loads with run_inits = false.
    if (img && img->parsed.header.filetype == macho::kMhExecute) {
        for (size_t i = images_before; i < images_.size(); ++i) {
            if (images_[i].get() != img) rebind_weak_imports(*images_[i], resolver_);
        }
    }
    // Flat-namespace imports of every image of this load, as dyld binds them once all are mapped (Balatro's
    // love.framework calls Lua.framework, mapped after it). A dlopen has run its images' initializers by now.
    for (size_t i = images_before; img && i < images_.size(); ++i) rebind_flat_imports(*images_[i], resolver_);
    return img;
}

LoadedImage* DyldRuntime::load_image_locked(const std::string& path, std::string& out_error, bool run_inits) {
    std::string base = dylib_basename(path);
    if (LoadedImage* known = known_locked(path)) return known;

    // dlopen of a bundled crash reporter (the Godot Sentry addon, Slay the Spire 2): absent like its framework form.
    if (is_crash_reporter(path)) {
        out_error = base + ": crash reporter, not loaded";
        MLR_LOGI(kTag, "Crash reporter %s: not mapped, as if absent", base.c_str());
        return nullptr;
    }

    boot::phase(boot::Phase::kLoadingImage, base.c_str());
    ParsedImage parsed;
    if (!parse_macho_file(path, parsed, out_error)) {
        last_error_ = out_error;
        return nullptr;
    }

    if (executable_dir_.empty() && parsed.header.filetype == macho::kMhExecute) {
        executable_dir_ = std::filesystem::path(path).parent_path().string();
    }

    // The image's expanded LC_RPATH entries stay known to the images it loads (libvorbis -> @rpath/libogg.dylib finds
    // its sibling through the main executable's chain).
    const std::string cur_loader_dir = std::filesystem::path(parsed.path).parent_path().string();
    for (const auto& rp : parsed.rpaths) {
        std::string expanded = rp;
        if (expanded.rfind("@executable_path", 0) == 0 && !executable_dir_.empty()) {
            expanded = executable_dir_ + expanded.substr(std::strlen("@executable_path"));
        } else if (expanded.rfind("@loader_path", 0) == 0 && !cur_loader_dir.empty()) {
            expanded = cur_loader_dir + expanded.substr(std::strlen("@loader_path"));
        }
        expanded = std::filesystem::path(expanded).lexically_normal().string();
        if (std::find(extra_rpaths_.begin(), extra_rpaths_.end(), expanded) == extra_rpaths_.end()) {
            extra_rpaths_.push_back(std::move(expanded));
        }
    }

    // Recursively load bundled non-system dylib dependencies first. A dependency that is itself still loading its
    // dependencies (A -> B -> A, e.g. through LC_LOAD_UPWARD_DYLIB) is skipped: it is mapped once its own loop ends.
    // B's binds into A then go through the resolver's usual missing-symbol path (logged), as dyld's upward links are
    // not ordered either. Until 2026-12-09 such a cycle recursed until the stack overflowed.
    // Not the executable: no library links against it, and one may have its file name.
    const std::string loading_key = parsed.header.filetype == macho::kMhExecute ? std::string() : base;
    if (!loading_key.empty()) loading_.insert(loading_key);
    struct LoadingGuard {
        std::unordered_set<std::string>& set;
        const std::string& key;
        ~LoadingGuard() { set.erase(key); }
    } loading_guard{loading_, loading_key};
    for (const auto& dep : parsed.dylibs) {
        const std::string system_file = system_library_file(dep.name);
        if (system_file.empty() && is_apple_system_path(dep.name)) {
            continue;
        }
        if (is_host_provided_dylib(dep.name)) {
            MLR_LOGI(kTag, "Bundled dylib %s is provided by the runtime (host shim), not mapped", dep.name.c_str());
            continue;
        }
        if (is_crash_reporter(dep.name)) {
            MLR_LOGI(kTag, "Bundled dylib %s is a crash reporter: not mapped, as if absent", dep.name.c_str());
            continue;
        }
        std::string dep_path = system_file.empty() ? resolve_dylib_path(dep.name, parsed) : system_file;
        if (!std::filesystem::exists(dep_path)) {
            if (std::string found = find_in_library_path(dep.name); !found.empty()) dep_path = std::move(found);
        }
        if (!std::filesystem::exists(dep_path)) {
            if (dep.weak) {
                MLR_LOGW(kTag, "Optional weak dylib missing: %s", dep.name.c_str());
                continue;
            }
            MLR_LOGW(kTag, "Bundled dylib not found on disk: %s -> %s", dep.name.c_str(), dep_path.c_str());
            continue;
        }
        if (loading_.count(dylib_basename(dep_path))) {
            MLR_LOGI(kTag, "Dependency cycle: %s needs %s, which is still loading its own dependencies (mapped after)",
                     base.c_str(), dep.name.c_str());
            continue;
        }
        std::string dep_err;
        if (!load_image_locked(dep_path, dep_err, run_inits) && !dep.weak) {
            MLR_LOGE(kTag, "Failed loading dependency %s: %s", dep_path.c_str(), dep_err.c_str());
        }
    }

    auto img = map_macho_image(next_image_id_++, std::move(parsed), resolver_, out_error);
    if (!img) {
        last_error_ = out_error;
        return nullptr;
    }

    LoadedImage* raw = img.get();
    // The executable is mapped after its libraries: one of them with its file name keeps the name.
    if (raw->parsed.header.filetype == macho::kMhExecute) {
        executable_ = raw;
        by_basename_.emplace(base, raw);
    } else {
        by_basename_[base] = raw;
    }
    images_.push_back(std::move(img));
    if (const uint32_t n = range_count_.load(std::memory_order_relaxed); n < kMaxImageRanges) {
        ranges_[n] = ImageRange{static_cast<uintptr_t>(raw->base), raw->span_size, raw->parsed.path.c_str()};
        range_count_.store(n + 1, std::memory_order_release);
    } else {
        MLR_LOGW(kTag, "%s: more than %u images, crash reports and stall samples do not name its addresses",
                 base.c_str(), kMaxImageRanges);
    }
    if (image_mapped_ && raw->parsed.header.filetype != macho::kMhExecute) image_mapped_(*raw);
    if (run_inits) {
        if (before_initializers_) before_initializers_();
        raw->run_initializers();
    }
    return raw;
}

void DyldRuntime::run_all_initializers() {
    // The launch-time initializers (17 632 in the game) run without the lock, as dyld runs them before main: one
    // that starts a thread and waits for it while that thread calls dlsym would otherwise deadlock. Images that an
    // initializer dlopens run their own initializers inside load_image.
    std::vector<LoadedImage*> pending;
    {
        std::lock_guard lock(mtx_);
        if (before_initializers_) before_initializers_();
        pending.reserve(images_.size());
        for (const auto& img : images_) pending.push_back(img.get());
    }
    for (LoadedImage* img : pending) {
        img->run_initializers();
    }
}

void DyldRuntime::begin_new_program() {
    std::lock_guard lock(mtx_);
    std::vector<std::pair<uintptr_t, uintptr_t>> ranges;
    ranges.reserve(images_.size());
    for (auto& img : images_) {
        const auto start = static_cast<uintptr_t>(img->base);
        ranges.emplace_back(start, start + img->span_size);
        retired_images_.push_back(std::move(img));
    }
    images_.clear();
    by_basename_.clear();
    executable_ = nullptr;
    extra_rpaths_.clear();
    executable_dir_.clear();
    resolver_.forget_macho_exports(ranges);
}

// A library is known by its file name, as dyld knows one by its install name. The executable has none: a library of
// the same file name is another file (Balatro's love and love.framework/Versions/A/love), and either is found by its
// own path.
LoadedImage* DyldRuntime::known_locked(const std::string& path_or_name) const {
    auto it = by_basename_.find(dylib_basename(path_or_name));
    if (it == by_basename_.end()) return nullptr;
    LoadedImage* named = it->second;
    if (path_or_name.find('/') == std::string::npos || same_file(named->parsed.path, path_or_name)) return named;
    if (executable_ && executable_ != named && same_file(executable_->parsed.path, path_or_name)) return executable_;
    return named == executable_ ? nullptr : named;
}

LoadedImage* DyldRuntime::find_loaded(const std::string& path_or_name) const {
    std::lock_guard lock(mtx_);
    return known_locked(path_or_name);
}

void* DyldRuntime::lookup_symbol(LoadedImage* image, const std::string& name) const {
    if (image) {
        uint64_t vm_off = 0;
        bool is_weak = false;
        // `name` is a C name, and Mach-O puts a '_' in front of each, of one that begins with '_' too: dlsym("_CKBConnect")
        // is the export "__CKBConnect" (Angry Birds Reloaded's CloudKit plug-in, issue 123: such names were not found up to
        // 0.6.18). The name as it is comes second, for a caller that has the symbol's own name.
        if (image->parsed.find_export("_" + name, vm_off, is_weak)) {
            return reinterpret_cast<void*>(image->base + vm_off);
        }
        if (image->parsed.find_export(name, vm_off, is_weak)) {
            return reinterpret_cast<void*>(image->base + vm_off);
        }
    }
    return nullptr;
}

// ENDLESS Legend's plug-in freetype6.bundle has no FreeType of its own: it is linked with the freetype6.dylib beside it, and
// Mono asks the bundle for FT_Init_FreeType (log of 2026-12-29: not found, the game's texts without their font).
void* DyldRuntime::lookup_symbol_with_needed(LoadedImage* image, const std::string& name, LoadedImage** where) const {
    std::lock_guard lock(mtx_);
    std::vector<LoadedImage*> images;
    if (image) images.push_back(image);
    for (size_t i = 0; i < images.size(); ++i) {
        if (void* const found = lookup_symbol(images[i], name)) {
            if (where) *where = images[i];
            return found;
        }
        for (const auto& dep : images[i]->parsed.dylibs) {
            LoadedImage* const needed = known_locked(dep.name);
            if (needed && needed != executable_ && std::find(images.begin(), images.end(), needed) == images.end()) {
                images.push_back(needed);
            }
        }
    }
    return nullptr;
}

uint32_t DyldRuntime::image_count() const {
    std::lock_guard lock(mtx_);
    return static_cast<uint32_t>(images_.size());
}

const void* DyldRuntime::image_header(uint32_t idx) const {
    std::lock_guard lock(mtx_);
    if (idx >= images_.size()) return nullptr;
    return reinterpret_cast<const void*>(images_[idx]->base);
}

intptr_t DyldRuntime::image_vmaddr_slide(uint32_t idx) const {
    std::lock_guard lock(mtx_);
    if (idx >= images_.size()) return 0;
    return images_[idx]->slide;
}

const char* DyldRuntime::image_name(uint32_t idx) const {
    std::lock_guard lock(mtx_);
    if (idx >= images_.size()) return nullptr;
    return images_[idx]->parsed.path.c_str();
}

size_t DyldRuntime::image_span(uint32_t idx) const {
    std::lock_guard lock(mtx_);
    if (idx >= images_.size()) return 0;
    return images_[idx]->span_size;
}

bool DyldRuntime::find_image_for_address(uintptr_t addr, uintptr_t& image_base, const char*& image_name) const {
    const uint32_t n = range_count_.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i) {
        const ImageRange& r = ranges_[i];
        if (r.span > 0 && addr >= r.start && addr < r.start + r.span) {
            image_base = r.start;
            image_name = r.name;
            return true;
        }
    }
    return false;
}

}  // namespace machlator::loader
