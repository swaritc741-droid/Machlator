// Games in C# compiled ahead of time by .NET itself (NativeAOT: one program without IL, its code in the section __managedcode; the
// first one seen is Hytale, 2026-12-26).
//
// An access through a null reference is not a crash there: .NET's handler looks where the fault was, and in managed code or in the
// few helpers beside it turns it into a NullReferenceException. The runtime gives a program's handler only the faults in code of
// which that is known (guest_fault_dispatch); everything else is a crash and gets a report.

#include <algorithm>
#include <cstdint>
#include <string>

#include "../../core/logger.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../game/engine_module.hpp"
#include "../../game/game_runner.hpp"
#include "../../loader/dyld_compat.hpp"

namespace machlator::engines::dotnet {
namespace {

constexpr const char* kTag = "MLR_DOTNET";

void on_image_mapped(loader::LoadedImage& img, const game::RunnerConfig&) {
    for (const loader::ParsedSegment& seg : img.parsed.segments) {
        if (seg.segname != "__TEXT") continue;
        bool managed = false;
        uintptr_t start = 0, end = 0;
        for (const loader::ParsedSection& s : seg.sections) {
            // __text: the runtime's own helpers (write barriers, checked casts); __unbox: stubs in front of methods of structs.
            const bool own = s.sectname == "__managedcode";
            if (!own && s.sectname != "__text" && s.sectname != "__unbox") continue;
            const auto at = reinterpret_cast<uintptr_t>(img.vm_to_host(s.addr));
            if (at == 0 || s.size == 0) continue;
            managed = managed || own;
            start = start == 0 ? at : std::min(start, at);
            end = std::max(end, at + static_cast<uintptr_t>(s.size));
        }
        if (!managed) return;
        darwin::add_guest_fault_range(start, end);
        MLR_LOGI(kTag, "%s is a .NET program compiled ahead of time: faults in its code (%zu KiB) go to its own handler",
                 img.parsed.path.c_str(), static_cast<size_t>(end - start) / 1024);
        return;
    }
}

game::ImageHookRegistration g_registration(&on_image_mapped);

}  // namespace
}  // namespace machlator::engines::dotnet
