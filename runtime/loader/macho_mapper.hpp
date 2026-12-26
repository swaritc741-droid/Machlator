#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "macho_image.hpp"
#include "symbol_resolver.hpp"
#include "tls_manager.hpp"

namespace machlator::loader {

struct MappedSegment {
    std::string segname;
    uintptr_t start = 0;
    size_t size = 0;
    uint32_t initprot = 0;
};

// What mapping an image kept out of anonymous memory (DyldRuntime::load_image logs the sum).
struct ImageMemoryStats {
    size_t file_size = 0;              // the whole file (every slice of a fat file)
    bool file_mapped = false;          // read through a read-only file mapping; false: read into the heap
    bool file_released = false;        // let go once the segments were mapped; false: kept with the image
    size_t linkedit_size = 0;          // __LINKEDIT bytes in the file
    size_t linkedit_file_backed = 0;   // of them mapped from the file; the rest was copied into anonymous memory
};

// A pointer bound again once the executable and its libraries are all mapped: one bound through the weak lookup by
// chained fixups (coalesced), or a flat-namespace import that found nothing yet.
struct BindSite {
    uintptr_t at;
    std::string name;
    int64_t addend;
};

struct LoadedImage {
    uint64_t id = 0;
    ParsedImage parsed;
    uintptr_t base = 0;         // Actual mapped address of __TEXT
    uintptr_t span_start = 0;   // Base of mmap reservation
    size_t span_size = 0;
    uint64_t min_vm = 0;
    intptr_t slide = 0;
    bool initialized = false;
    // The resolver holds views of export names inside this image's __LINKEDIT while it is being bound: if the
    // load fails then, the span stays mapped (leaked) instead of leaving the resolver's keys dangling.
    bool keep_span_mapped = false;
    std::vector<MappedSegment> mapped_segments;
    std::vector<BindSite> weak_bind_sites;  // until rebind_weak_imports
    std::vector<BindSite> flat_bind_sites;  // until rebind_flat_imports
    TlsTemplate tls_template{};
    ImageMemoryStats memory{};
    // The part of __text that is read from the file when it is first used (lazy_code.hpp); empty = all of it was copied.
    // Its protection is its own: nothing here changes it with the segment's.
    uintptr_t lazy_lo = 0, lazy_hi = 0;

    ~LoadedImage();
    LoadedImage() = default;
    LoadedImage(const LoadedImage&) = delete;
    LoadedImage& operator=(const LoadedImage&) = delete;

    void* entry_point() const;
    void* vm_to_host(uint64_t vmaddr) const;
    void run_initializers();
};

// Maps a parsed Mach-O image into memory with W^X, applies fixups/bindings,
// registers its exports and TLS, and switches segments to final protections.
std::unique_ptr<LoadedImage> map_macho_image(
    uint64_t image_id,
    ParsedImage parsed,
    SymbolResolver& resolver,
    std::string& out_error);

// dyld's weak-definition coalescing for an image mapped before the main executable: its weak binds (operator new /
// delete, ...) are resolved again now that the executable's exports are known, so every image uses the same
// definition. Classic dyld-info images only. Returns 1 when rebound, 0 when the image has no weak binds, -1 on an error
// (logged).
int rebind_weak_imports(LoadedImage& img, SymbolResolver& resolver);
// dyld binds flat-namespace imports once every image of the program is loaded: a library mapped before the one that
// exports them (Balatro's love.framework calls Lua.framework, mapped after it) has them looked up again here.
int rebind_flat_imports(LoadedImage& img, SymbolResolver& resolver);

}  // namespace machlator::loader
