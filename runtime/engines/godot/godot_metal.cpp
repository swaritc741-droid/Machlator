// Games of the Godot engine with its Metal driver (4.4 on; Slay the Spire 2, issue 237).
//
// The driver keeps each compiled shader library (MDLibrary) in a cache by the hash of its source, with a weak reference, and the
// -dealloc of the library takes the entry out. The runtime frees objects of a game's classes without sending -dealloc
// (objc::set_object_lifecycle), so the entry stayed with a reference that is nil: the next shader with that hash got no
// library, its compute pipeline was none, and the game ended when it was bound (a treasure chest being opened).

#include <cstring>
#include <string_view>

#include "../../core/logger.hpp"
#include "../../game/engine_module.hpp"
#include "../../loader/dyld_compat.hpp"
#include "../../objc/objc_runtime.hpp"

namespace machlator::engines::godot {
namespace {

// The names of the classes a program has, one after another: Godot's window, view and application are all "Godot...".
bool has_class_of_godot(const loader::LoadedImage& img) {
    const loader::ParsedSection* const names = img.parsed.find_section("__TEXT", "__objc_classname");
    if (!names || names->size == 0) return false;
    const auto* const at = reinterpret_cast<const char*>(img.vm_to_host(names->addr));
    if (!at) return false;
    const std::string_view text(at, static_cast<size_t>(names->size));
    constexpr std::string_view kBegin{"\0Godot", 6};
    return text.starts_with("Godot") || text.find(kBegin) != std::string_view::npos;
}

void on_image_mapped(loader::LoadedImage& img, const game::RunnerConfig&) {
    if (has_class_of_godot(img)) objc::add_dealloc_root("MDLibrary");
}

game::ImageHookRegistration g_registration(&on_image_mapped, game::HookFor::kAnyProcessor);

}  // namespace
}  // namespace machlator::engines::godot
