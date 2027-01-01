#pragma once

#include "macho_mapper.hpp"

struct dl_phdr_info;

namespace machlator::loader {

// Makes C++ exceptions thrown in a mapped Mach-O image unwind through its frames. The host unwinder (LLVM libunwind
// inside this library) only knows ELF modules, so a throw in guest code found no frame information and ended in
// std::terminate. The image's __TEXT,__unwind_info (Darwin compact unwind) is rewritten as DWARF call frame
// information and registered together with the image's own __TEXT,__eh_frame entries.
// Call after the image's fixups are bound (the personality routines are read from its GOT) and its segments have
// their final protections.
void register_image_unwind(const LoadedImage& img);

// Code that is in no image: [start, start + size) with one frame description for all of it (the translator's, x86/exceptions.cpp).
void add_code_unwind(uintptr_t start, size_t size, uintptr_t fde);

// The system's dl_iterate_phdr: the process's ELF modules alone. Inside this library plain dl_iterate_phdr also shows the
// Mach-O images, for libunwind (macho_unwind.cpp).
int iterate_host_modules(int (*cb)(dl_phdr_info*, size_t, void*), void* data);

}  // namespace machlator::loader
