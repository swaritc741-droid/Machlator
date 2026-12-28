#pragma once
// Textures a game makes more than once at one place of a placement heap (metal_runtime_setup_register.inl,
// heap_new_tex_off). Device-free: tests/test_metal_logic/heap_twins_test.cpp.
//
// On a Mac two textures made with the same descriptor at the same offset of a heap are the same memory: what is drawn into
// one is read through the other. Here a placement heap's texture has an image of its own. Up to 0.6.47 so had the second
// one, and it stayed empty. Sniper Elite 4 (Asura engine) makes every render target that way, one texture to draw into, one
// to read and one for each level: its lighting, shadows and tone mapping read nothing, the picture behind the menu was
// black at full GPU load, and every target was there two to eleven times.
// So a texture that is asked for where one like it is alive is that one's image (heap_twin_of). Textures with other
// descriptors at the same place are left alone: Metal does not say what they see of each other.
//
// Nothing here locks: the caller holds one mutex around every call, and drops a texture from the list (gone) before its
// memory goes.

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace machlator::gfx::metal {

struct PlacedTexture {
    uint64_t type = 2, format = 0, usage = 0, options = 0;
    uint64_t w = 1, h = 1, d = 1, mips = 1, layers = 1, samples = 1;
    uint32_t swizzle = 0;
};

// `made` can be the image of `live`: all that lays the texels out is the same, and `live` was made for every use `made` is
// asked for (MTLTextureUsage; 0 = every use, so it goes with itself only). `one_layout(a, b)`: the two pixel formats differ in how a
// texel is read at the most (the sRGB format and its plain twin).
template <class OneLayout>
bool same_placed_texture(const PlacedTexture& live, const PlacedTexture& made, OneLayout&& one_layout) {
    constexpr uint64_t kStorageMode = 0xF0;  // MTLResourceOptions
    if (live.type != made.type || live.w != made.w || live.h != made.h || live.d != made.d || live.mips != made.mips ||
        live.layers != made.layers || live.samples != made.samples || live.swizzle != made.swizzle ||
        (live.options & kStorageMode) != (made.options & kStorageMode)) {
        return false;
    }
    if (live.usage != made.usage && (live.usage == 0 || made.usage == 0 || (made.usage & ~live.usage) != 0)) return false;
    return live.format == made.format || one_layout(live.format, made.format);
}

// The live textures of the placement heaps that have an image of their own, by heap and offset.
template <class Tex>
class HeapTwins {
public:
    void add(const void* heap, uint64_t off, Tex* tex, const PlacedTexture& what) {
        heaps_[heap][off].push_back({tex, what});
    }

    // The newest texture at that place that `fits(tex, what)` takes, or nullptr.
    template <class Fits>
    Tex* find(const void* heap, uint64_t off, Fits&& fits) const {
        const auto h = heaps_.find(heap);
        if (h == heaps_.end()) return nullptr;
        const auto at = h->second.find(off);
        if (at == h->second.end()) return nullptr;
        for (auto e = at->second.rbegin(); e != at->second.rend(); ++e) {
            if (fits(e->tex, e->what)) return e->tex;
        }
        return nullptr;
    }

    // One that is not listed (its heap went first) changes nothing.
    void gone(const void* heap, uint64_t off, const Tex* tex) {
        const auto h = heaps_.find(heap);
        if (h == heaps_.end()) return;
        const auto at = h->second.find(off);
        if (at == h->second.end()) return;
        std::erase_if(at->second, [tex](const Entry& e) { return e.tex == tex; });
        if (at->second.empty()) h->second.erase(at);
        if (h->second.empty()) heaps_.erase(h);
    }

    // The next heap at this address is another one.
    void heap_gone(const void* heap) { heaps_.erase(heap); }

    size_t size() const {
        size_t n = 0;
        for (const auto& [heap, places] : heaps_) {
            for (const auto& [off, list] : places) n += list.size();
        }
        return n;
    }

private:
    struct Entry {
        Tex* tex;
        PlacedTexture what;
    };
    std::unordered_map<const void*, std::unordered_map<uint64_t, std::vector<Entry>>> heaps_;
};

}  // namespace machlator::gfx::metal
