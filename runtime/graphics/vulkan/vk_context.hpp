#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#else
// Linux host (linux/host): an X11 window through xcb, which gamescope's Xwayland composes like any Steam game's.
#define VK_USE_PLATFORM_XCB_KHR
#endif
// Entry points come from a run-time loaded libvulkan (vk_dispatch.hpp), not from -lvulkan.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "gpu_profile.hpp"
#include "vk_dispatch.hpp"
#include "alloc_guard.hpp"

struct ANativeWindow;

namespace machlator::gfx::vk {

// Uncompressed color formats a format-reinterpreting view (Metal MTLTextureUsagePixelFormatView) of an image of
// format `f` may use: same texel size and RGBA channel order, so Turnip keeps UBWC and tiling for the format list
// (a missing list or a swapped format such as BGRA forces linear, uncompressed images). Includes `f`; empty when
// `f` is outside the table.
std::vector<VkFormat> reinterpret_view_formats(VkFormat f);

// Which Vulkan driver VkContext::init loads. Empty driver_lib = the system driver.
struct VkDriverConfig {
    std::string driver_dir;  // directory holding the custom driver .so and its dependencies
    std::string driver_lib;  // file name of the custom driver HAL (e.g. vulkan.ad07XX.so)
};

class GpuAllocator;

// What is wrong with the driver, for the launcher to tell the player (gpu_profile.hpp problem_code; 0 = nothing). Set by
// VkContext::init, also when it fails; readable at any time.
uint32_t gpu_problem();
// The game runs on the phone's own driver because the chosen one refused the window (VkContext::window_refused).
void note_window_refused();

struct VkAllocatedBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;  // a dedicated allocation of its own (null: placed or sub-allocated)
    VkDeviceSize size = 0;
    VkDeviceAddress device_address = 0;
    void* mapped = nullptr;
    VkDeviceSize alloc_bytes = 0;  // device memory behind it (VkContext's memory statistics)
    uint64_t suballoc = 0;         // its range in a GpuAllocator block (0: not sub-allocated)
    bool host_mappable = false;    // its memory type is host-visible: map_lazily() can give a host address
    bool lazily_mapped = false;    // `mapped` came from map_lazily()
    // Its memory came straight from the kernel, which hands out zeroed pages only. Turnip alone: its source shows that it
    // keeps no released memory for the next allocation; of other drivers that is not known.
    bool zeroed = false;
    // Where the buffer is bound, whoever owns that memory (its own, a placer's or the allocator's block), and the memory
    // type: create_linear_alias_image binds images over the buffer's bytes there. Null memory: not known.
    VkDeviceMemory bound_memory = VK_NULL_HANDLE;
    VkDeviceSize bound_offset = 0;
    VkDeviceSize memory_bytes = 0;  // size of `memory` (at least alloc_bytes: it may come from a larger released buffer)
    uint32_t mem_type = UINT32_MAX;
    // A sparse placement heap's buffer (MemoryPlacement::sparse): every such buffer has device addresses of its own over
    // the memory it shares with the heap's others. alias_addr names its first byte by heap and offset instead, so
    // overlaps between them can be told (0: device_address does); buffers over the program's own memory have one too, by
    // allocation and offset. sparse_span: it is the heap's own buffer over the
    // whole of it (metal_runtime_heap_rules.hpp) and backs nothing itself, so what the GPU is to write through it needs memory first (heapmem::back_range).
    uint64_t alias_addr = 0;
    bool sparse_span = false;
};

struct VkAllocatedImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;  // a dedicated allocation of its own (null: placed or sub-allocated)
    uint64_t suballoc = 0;                   // its range in a GpuAllocator block (0: not sub-allocated)
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 1;
    uint32_t mip_levels = 1;
    uint32_t array_layers = 1;
    uint32_t samples = 1;  // a pixel (multisampling)
    VkImageLayout current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkDeviceSize alloc_bytes = 0;  // device memory behind it (VkContext's memory statistics)
    // create_image with `reuse_memory`: the memory type and whole size of `memory`, which destroy_image may keep for the
    // next such image (type UINT32_MAX: it is freed). to_zero: `memory` held another image. The caller fills its first
    // alloc_bytes with zeros through this buffer before the image's first use, and destroys it when the GPU is past that.
    uint32_t mem_type = UINT32_MAX;
    VkDeviceSize memory_bytes = 0;
    VkBuffer to_zero = VK_NULL_HANDLE;
};

// Placement of a new buffer / image inside a larger allocation the caller owns (Metal heaps: heapmem in
// metal_runtime.cpp). create_buffer / create_image ask `place` with the object's requirements and the memory type a
// dedicated allocation would get; true = the object is bound at out.memory + out.offset. Its VkAllocated* then has
// memory == VK_NULL_HANDLE (destroy_* leave the memory alone) and alloc_bytes = its size, outside
// memory_stats().buffers / images. false = a dedicated allocation, as without a placer. `cancel` gives the range back
// when the object could not be completed after a successful `place`.
struct MemoryPlacement {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    void* mapped = nullptr;  // host address of `offset` (set for buffers that asked for host-visible memory)
    bool sparse = false;     // a sparse buffer the placer bound itself (memory / offset unused)
    uint64_t alias_addr = 0;   // ... VkAllocatedBuffer::alias_addr
    bool sparse_span = false;  // ... VkAllocatedBuffer::sparse_span
};
// alias_addr of a buffer put together from several memory objects: it may share bytes with any other buffer.
inline constexpr uint64_t kAliasUnknown = ~uint64_t{0};
struct MemoryPlaceRequest {
    uint64_t handle = 0;  // the new VkBuffer / VkImage
    VkMemoryRequirements req{};
    uint32_t mem_type = 0;
    bool is_buffer = false;
    bool need_map = false;            // host-visible memory was asked for: `mapped` must be set
    bool prefers_dedicated = false;   // VkMemoryDedicatedRequirements of an image (a hint)
    bool requires_dedicated = false;  // ... (placing it is not allowed)
    bool sparse = false;              // MemoryPlacer::sparse said so: for a heap that is backed in chunks
};
// Set by the caller around create_image (this thread only): the image is made with VK_IMAGE_COMPRESSION_DISABLED_EXT
// where the device has VK_EXT_image_compression_control (VkContext::can_disable_image_compression). For an image bound
// over memory other resources write too (a Metal placement heap's texture placed at the game's offset): Adreno's
// compression keeps metadata of its own, which such writes would leave stale.
extern thread_local bool t_image_uncompressed;
struct UncompressedImageScope {
    bool prev;
    explicit UncompressedImageScope(bool on) : prev(t_image_uncompressed) { t_image_uncompressed = on; }
    ~UncompressedImageScope() { t_image_uncompressed = prev; }
    UncompressedImageScope(const UncompressedImageScope&) = delete;
    UncompressedImageScope& operator=(const UncompressedImageScope&) = delete;
};
struct MemoryPlacer {
    bool (*place)(void* ctx, const MemoryPlaceRequest& r, MemoryPlacement& out) = nullptr;
    void (*cancel)(void* ctx, uint64_t handle) = nullptr;
    void* ctx = nullptr;
    // Asked by create_buffer before the buffer exists: true = make it a sparse buffer (sparse binding, residency,
    // aliased), which `place` binds itself (VkContext::sparse_heaps). If `place` then refuses it, create_buffer makes
    // the buffer again without the flags. Null: never. With VkContext::heap_ranges it is an ordinary one all the same, bound
    // where `place` says.
    bool (*sparse)(void* ctx) = nullptr;
};

class VkContext {
public:
    VkContext();  // out of line: allocator_ holds an incomplete GpuAllocator here
    ~VkContext();

    VkContext(const VkContext&) = delete;
    VkContext& operator=(const VkContext&) = delete;

    // driver: optional custom driver; when it cannot be loaded or vkCreateInstance fails on it, the
    // reason is logged and init continues on the system driver.
    bool init(ANativeWindow* window, uint32_t width, uint32_t height, const VkDriverConfig* driver = nullptr);
    void shutdown();

    bool create_swapchain(ANativeWindow* window, uint32_t width, uint32_t height);
    // The last swapchain was refused, and by the driver: the window is there and so is the memory.
    bool window_refused() const { return window_refused_; }
    // out_result (optional) receives the raw VkResult (VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_SURFACE_LOST_KHR...).
    // timeout_ns: how long to wait for a free image (default: forever, waited for in 1 s slices with a log line when
    // it takes long); on a finite timeout the result is VK_TIMEOUT / VK_NOT_READY and false is returned.
    bool acquire_next_image(uint32_t& out_image_idx, VkSemaphore signal_sem, VkResult* out_result = nullptr,
                            uint64_t timeout_ns = UINT64_MAX);
    // Images to ask for beyond the surface's minimum (frame generation: several presents per game frame). Set
    // before init(); it applies to every swapchain created afterwards.
    void set_extra_swapchain_images(uint32_t n) { extra_swapchain_images_.store(n, std::memory_order_relaxed); }
    // The same while the game runs (any thread): a swapchain with fewer is made again before the next drawable.
    void need_extra_swapchain_images(uint32_t n) {
        if (extra_swapchain_images_.load(std::memory_order_relaxed) >= n) return;
        extra_swapchain_images_.store(n, std::memory_order_relaxed);
        rotation_stale_.store(true, std::memory_order_release);
    }
    // Ray tracing (docs/raytracing.md): ask init() to create the device with VK_KHR_acceleration_structure and
    // VK_KHR_ray_query. Set before init(). What the driver offers is logged either way; supports_ray_query() says
    // whether the device really got them.
    void set_ray_query_requested(bool on) { ray_query_requested_ = on; }
    // ARM Mali only: ray query is left off there unless this is set (marker file machlator_mali_rt). Set before init().
    void set_mali_ray_query(bool on) { mali_ray_query_ = on; }
    bool supports_ray_query() const { return has_ray_query_; }
    // minAccelerationStructureScratchOffsetAlignment of the device (1 when ray queries are off).
    uint32_t accel_scratch_alignment() const { return accel_scratch_align_; }
    // Caller holds queue_mutex() (and has checked that `image_idx` belongs to the current swapchain).
    bool present(uint32_t image_idx, VkSemaphore wait_sem, VkResult* out_result = nullptr);
    // VK_EXT_filter_cubic is on: samplers may use VK_FILTER_CUBIC_EXT with formats that have the feature bit.
    bool has_filter_cubic() const { return has_filter_cubic_; }
    // Vulkan 1.2 drawIndirectCount is on and vkCmdDraw(Indexed)IndirectCount resolved (Metal indirect command buffers).
    bool has_draw_indirect_count() const { return has_draw_indirect_count_ && vkCmdDrawIndirectCount && vkCmdDrawIndexedIndirectCount; }
    // An indirect draw may hold more than one command.
    bool has_multi_draw_indirect() const { return has_multi_draw_indirect_; }
    // VK_GOOGLE_display_timing is on: presents carry ids and a "Display timing" line reports their times on screen.
    bool has_display_timing() const { return has_display_timing_; }
    // The swapchain's refresh cycle (vkGetRefreshCycleDurationGOOGLE), ns; 0 = unknown.
    int64_t refresh_cycle_ns() const { return refresh_cycle_ns_.load(std::memory_order_relaxed); }
    // Rebuilds the swapchain on the current surface (after OUT_OF_DATE). Caller guarantees no GPU work
    // uses the old swapchain images (device idle). width / height: the size the surface was just resized to (the
    // surface's own report lags behind a resize); 0 = take the size the surface reports.
    bool recreate_swapchain(uint32_t width = 0, uint32_t height = 0);
    // Android surface was destroyed and recreated (app went to background and back): replaces the
    // VkSurfaceKHR and swapchain. Caller guarantees the device is idle.
    bool replace_surface(ANativeWindow* window);
    // Drops the swapchain (surface going away). Caller guarantees the device is idle.
    void release_swapchain() { destroy_swapchain(); }

    // How a buffer too large for the allocator's pools may take the memory a released one left (kept_memory.hpp). Its
    // contents are stale then, so the caller has to ask for it: kReuse for one that may live long (up to a quarter more
    // than it needs), kReuseShortLived for working memory of a frame or so (up to half more).
    enum MemoryReuse : uint8_t { kFreshMemory = 0, kReuse = 1, kReuseShortLived = 2 };
    bool create_buffer(
        VkDeviceSize size,
        VkBufferUsageFlags usage,
        VkMemoryPropertyFlags mem_props,
        VkAllocatedBuffer& out_buf,
        const MemoryPlacer* placer = nullptr,  // see MemoryPlacer
        MemoryReuse reuse = kFreshMemory);
    void destroy_buffer(VkAllocatedBuffer& buf);

    bool create_image(
        uint32_t width,
        uint32_t height,
        uint32_t mip_levels,
        uint32_t array_layers,
        VkFormat format,
        VkImageUsageFlags usage,
        VkImageAspectFlags aspect,
        VkAllocatedImage& out_img,
        uint32_t depth = 1,                 // > 1 creates a VK_IMAGE_TYPE_3D image (array_layers ignored)
        VkImageCreateFlags flags = 0,
        // Non-zero: usage of the default view (VkImageViewUsageCreateInfo), e.g. without STORAGE for an
        // sRGB view of an EXTENDED_USAGE image whose storage access goes through a UNORM view.
        VkImageUsageFlags view_usage = 0,
        // MUTABLE_FORMAT image whose views may use any format of reinterpret_view_formats(format)
        // (Metal MTLTextureUsagePixelFormatView); otherwise only the sRGB <-> UNORM twin is listed.
        bool reinterpret_views = false,
        const MemoryPlacer* placer = nullptr,  // see MemoryPlacer
        // VK_IMAGE_TYPE_3D even at depth 1 (Metal MTLTextureType3D 1x1x1: UE4's black / white volume textures).
        bool force_3d = false,
        // One more format for the views of a MUTABLE_FORMAT image, added to its format list (R64_UINT for the
        // atomic views of RG32Uint textures, the sRGB formats of R8 / R8G8); VK_FORMAT_UNDEFINED for none.
        VkFormat extra_view_format = VK_FORMAT_UNDEFINED,
        uint32_t samples = 1,  // a pixel; a count the device has for the format and usage
        // Memory of its own may be a released image's, and is kept for the next one (MACHLATOR_KEEP_MEMORY=1;
        // VkAllocatedImage::to_zero).
        bool reuse_memory = false);
    void destroy_image(VkAllocatedImage& img);
    // A 2D image of one mip and one layer in LINEAR tiling, for another API on this GPU to draw into (graphics/gl: the
    // host's GL). `fd` is the caller's to close; `pitch` the bytes between rows. Created in VK_IMAGE_LAYOUT_UNDEFINED.
    struct SharedImage {
        int fd = -1;
        uint64_t offset = 0;
        uint64_t pitch = 0;
        // create_linear_shared_image only:
        uint64_t memory_size = 0;  // of the allocation
        bool dedicated = false;    // it is a dedicated one
        void* mapped = nullptr;    // the allocation's first byte for the CPU, host coherent, for as long as the image lives
    };
    // Its memory as a dma-buf (DRM format modifier 0, a dedicated allocation). False when dma_buf_export() is off or the
    // driver refuses.
    bool create_dmabuf_image(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                             VkAllocatedImage& out_img, SharedImage& out);
    bool dma_buf_export() const { return has_dmabuf_export_; }
    // The next wait for `semaphore` (which no queue uses now) is for the sync_file `fd`, for that once; true: the fd is the
    // driver's from here on. False, the fd still the caller's: refused, or a driver without it.
    bool import_ready_fd(VkSemaphore semaphore, int fd);
    // For a driver without dma-bufs (Qualcomm's own): the memory as an opaque fd where the driver exports it (else fd is
    // -1) and mapped where the CPU may see it (else null). False when neither is to be had.
    bool create_linear_shared_image(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                                    VkAllocatedImage& out_img, SharedImage& out);
    // A 2D image of one mip and one layer in LINEAR tiling over the bytes of `buf` from `offset`, rows `row_pitch`
    // bytes apart (Metal -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]): bound to the buffer's own memory,
    // so writes through either are seen by the other. Created in VK_IMAGE_LAYOUT_PREINITIALIZED (its texels are the
    // buffer's bytes); out_img.memory stays null (destroy_image leaves the memory to the buffer). Its default view is
    // made as by create_image. False, with `why` set, when the device cannot: the format with these usage and flags
    // in linear tiling, the buffer's memory type, the offset's alignment, the driver's row pitch or the size.
    bool create_linear_alias_image(const VkAllocatedBuffer& buf, VkDeviceSize offset, VkDeviceSize row_pitch,
                                   uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                                   VkImageAspectFlags aspect, VkImageCreateFlags flags, VkImageUsageFlags view_usage,
                                   bool reinterpret_views, VkAllocatedImage& out_img, const char*& why);

    // Device memory blocks a MemoryPlacer sub-allocates from (counted as memory_stats().heaps). With buffer device
    // addresses on, blocks carry the device-address flag (buffers placed in them need it).
    bool allocate_block(VkDeviceSize size, uint32_t mem_type, VkDeviceMemory& out);
    void* map_block(VkDeviceMemory mem, VkDeviceSize size);  // the whole block; nullptr on failure
    void free_block(VkDeviceMemory mem, VkDeviceSize size, bool mapped);
    // Memory for one buffer or a few that share it (a placement heap's piece): from the pools of small buffers, or an
    // allocation of its own when it is too large for them. Counted as memory_stats().heaps. free_placed: the GPU is done with it.
    struct PlacedMemory {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize offset = 0, bytes = 0;
        void* mapped = nullptr;  // of `offset`, when it was asked for
        uint64_t suballoc = 0;
        uint32_t mem_type = 0;
    };
    bool allocate_placed(const VkMemoryRequirements& req, uint32_t mem_type, bool map, PlacedMemory& out);
    void free_placed(PlacedMemory& m);
    VkDeviceSize buffer_image_granularity() const { return buffer_image_granularity_; }

    // Metal placement heaps backed only where the game places buffers (launcher runtime switch
    // MACHLATOR_SPARSE_HEAPS=1, read in init()): on when the driver offers sparse buffers with aliased residency on the
    // graphics queue and placed memory maps (VK_EXT_map_memory_placed); its features are enabled only then.
    bool sparse_heaps() const { return sparse_heaps_; }
    // ... and how: each such heap lies at one range of GPU addresses, its resources are ordinary ones bound to that, and the
    // kernel puts memory under it piece by piece (kgsl_range.hpp: Turnip through our loader). Without it every resource is a
    // sparse one, bound by the GPU's queue. Off with MACHLATOR_HEAP_RANGES=0.
    bool heap_ranges() const { return heap_ranges_; }
    struct HeapRange {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        int fd = -1;
        uint32_t id = 0;  // the kernel's
        explicit operator bool() const { return memory != VK_NULL_HANDLE; }
    };
    bool allocate_range(VkDeviceSize size, uint32_t mem_type, HeapRange& out);
    void free_range(HeapRange& r);  // what is still bound there is let go
    // A piece of memory (allocate_block) with the kernel's number of it, for bind_piece.
    bool allocate_piece(VkDeviceSize size, uint32_t mem_type, VkDeviceMemory& out, uint32_t& id);
    bool bind_piece(const HeapRange& r, VkDeviceSize at, uint32_t id, VkDeviceSize size);
    // A piece of a heap to be freed once the GPU is past what used it; `range`: taken out of it first (0: not in one).
    struct HeapPiece {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        int fd = -1;
        uint32_t range = 0, id = 0;
        VkDeviceSize at = 0;
    };
    void free_piece(const HeapPiece& p);
    // Pieces bound / taken out over the run, and the kernel's time for both. late: the kernel had nothing to take out (the
    // heap went first and let go of them).
    struct RangeStats {
        uint64_t ranges, binds, unbinds, late, failed, ns;
    };
    RangeStats range_stats() const {
        return {range_made_.load(std::memory_order_relaxed), range_binds_.load(std::memory_order_relaxed),
                range_unbinds_.load(std::memory_order_relaxed), range_late_.load(std::memory_order_relaxed),
                range_failed_.load(std::memory_order_relaxed),
                range_ns_.load(std::memory_order_relaxed)};
    }
    // With placed maps for a program that shares its memory (set_placed_maps_requested): a buffer may be put together from
    // pieces of several allocations (bind_sparse_buffers). Off with MACHLATOR_MEMORY_TWICE=0.
    bool sparse_pieces() const { return sparse_pieces_; }
    // Alignment of an address map_block_at() may map at (minPlacedMemoryMapAlignment).
    VkDeviceSize placed_map_alignment() const { return placed_map_align_; }
    // Maps the whole of `mem` at `addr` (MAP_FIXED over what is there, e.g. an anonymous reservation of the caller). By the
    // driver, or where it offers that and does not do it, by moving its mapping (placed_move.hpp; tried out in init()).
    bool map_block_at(VkDeviceMemory mem, VkDeviceSize size, void* addr);
    // Undoes map_block_at: the range becomes inaccessible anonymous memory, still reserved (the caller unmaps it).
    void unmap_block_at(VkDeviceMemory mem, VkDeviceSize size);
    // unmap_block_at() leaves the address range reserved (VK_MEMORY_UNMAP_RESERVE_BIT_EXT): without it another mapping
    // could land inside the caller's reservation, so nothing may be unmapped while the reservation is in use.
    bool unmap_keeps_reservation() const { return unmap_reserve_; }
    // One range of a sparse buffer, or of a sparse-binding image's opaque memory (`image` set, `buffer` null), bound to
    // `memory` (VK_NULL_HANDLE: unbound) at memory_offset.
    struct SparseBufferBind {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize resource_offset = 0, size = 0;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize memory_offset = 0;
        VkImage image = VK_NULL_HANDLE;
    };
    // vkQueueBindSparse on the graphics queue (takes queue_mutex()). Ordered before the command buffers submitted after
    // it on that queue (Turnip on KGSL: an aux command in the GPU's queue). Sorts `binds` by resource.
    bool bind_sparse_buffers(std::vector<SparseBufferBind>& binds);
    // The number of the command buffer being submitted (the Metal layer's), so a bind's place among them is known.
    void note_submit(uint64_t seq) { submit_mark_.store(seq, std::memory_order_relaxed); }
    // After a lost device: the binds queued since command buffer `finished`, the last one the GPU is known to have ended.
    void log_recent_binds(uint64_t finished);

    // Device memory sub-allocation (GpuAllocator, docs/runtime-audit.md M1 + M3): buffers and images that no placer
    // took get a range of a shared block instead of a vkAllocateMemory of their own, and dedicated memory is freed on
    // the allocator's thread. Set before init(); off = one allocation per resource (the launcher's A/B switch).
    void set_suballocation(bool on) { suballoc_requested_ = on; }
    // VK_EXT_shader_module_identifier wanted (its A/B bit was retired 2026-12-08); read in init().
    void set_module_identifiers_requested(bool on) { module_ids_requested_ = on; }
    // Constant buffers through push-descriptor UBOs (Qualcomm's driver only; on by default since 0.1.279, +2-3 fps measured
    // by the user; the launcher A/B switch of 0.1.272-0.1.278 is gone); read in init().
    void set_ubo_cbuffers_requested(bool on) { ubo_cbuffers_requested_ = on; }
    // Debug switch MACHLATOR_TURNIP_LOOP_UBO (PR #118): push-descriptor UBOs on Turnip too, for the constant buffers a loop
    // indexes as 16-byte vectors only (ubo_cbuffers_dyn_only); read in init().
    void set_turnip_loop_ubo_requested(bool on) { turnip_loop_ubo_requested_ = on; }
    // Launcher A/B experiment (EXP 0x100000): robustImageAccess left off. It makes out-of-bounds image access defined (the
    // 1x1 fallback descriptors), and may cost texture instructions on Qualcomm's driver; read in init().
    void set_robust_image_off(bool on) { robust_image_off_ = on; }
    // Launcher Debug switch (EXP 0x20000000, Adreno 830 DEVICE_LOST hunt): robustBufferAccess on. Out-of-range vertex
    // attribute fetches and descriptor buffer accesses read zeros instead of faulting; read in init().
    void set_robust_buffer_on(bool on) { robust_buffer_on_ = on; }
    // Launcher Debug switch "GPU breadcrumbs", or MACHLATOR_ADDRESS_REPORT=1: notes where every memory allocation and image
    // lies for the GPU, so a fault report names images and freed memory too (gpu_addresses.hpp); read in init().
    void set_address_report_requested(bool on) { address_report_requested_ = on; }
    bool address_report_requested() const { return address_report_requested_; }
    // Launcher Debug switches MACHLATOR_VRS / MACHLATOR_VRS_4X4 (test, 2026-12-21): one fragment shader invocation per
    // `size` x `size` pixels in the game's 3D passes (VK_KHR_fragment_shading_rate, pipeline rate as dynamic state).
    // 0 = off. Set before init(); vrs_size() is what the device allows (0 when it does not offer it).
    void set_vrs_requested(uint32_t size) { vrs_requested_ = size; }
    // Before init(): GPU memory mapped at addresses the caller names (map_block_at), without sparse heaps. placed_maps():
    // whether this device can.
    void set_placed_maps_requested(bool on) { placed_maps_requested_ = on; }
    bool placed_maps() const { return placed_maps_; }
    uint32_t vrs_size() const { return vrs_size_; }
    // The game itself calls Vulkan (it carries MoltenVK) and shares this device: mvk_direct.hpp. The device is then
    // created with everything MoltenVK offers on a Mac and this driver has. Set before init(); off changes nothing.
    void set_game_vulkan(bool on) { game_vulkan_ = on; }
    bool game_vulkan() const { return game_vulkan_; }
    // What the device was created with, as the game is told it. Filled only with set_game_vulkan(true).
    struct GameVulkanInfo {
        VkPhysicalDeviceFeatures core{};
        VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        std::vector<std::string> extensions;
    };
    const GameVulkanInfo& game_vulkan_info() const { return game_vulkan_info_; }
    // Device memory the game allocated (+) or freed (-) by itself: part of memory_stats() from then on.
    void count_game_memory(int64_t delta) { mem_heaps_.fetch_add(static_cast<uint64_t>(delta), std::memory_order_relaxed); }
    bool suballocation_enabled() const { return allocator_ != nullptr; }
    GpuAllocator* allocator() { return allocator_.get(); }
    // The block buffer over a sub-allocated resource's range (GPU fills of a new texture's memory).
    bool suballoc_range(uint64_t handle, VkBuffer& whole, VkDeviceSize& offset, VkDeviceSize& size) const;
    // Host address of a buffer created without a mapping (a Private MTLBuffer) when its memory type is host-visible:
    // maps it (a sub-allocated one: its whole block) on first use. Thread-safe; nullptr when it cannot be mapped.
    void* map_lazily(VkAllocatedBuffer& buf);
    // Memory pressure (onTrimMemory): the allocator frees its empty blocks now.
    void trim_memory();
    VkMemoryPropertyFlags memory_type_flags(uint32_t type) const {
        return type < mem_props_.memoryTypeCount ? mem_props_.memoryTypes[type].propertyFlags : 0;
    }
    // Images the driver wants in an allocation of their own (prefers / requiresDedicatedAllocation), since the last call.
    uint64_t take_dedicated_preferred() { return img_dedicated_pref_.exchange(0, std::memory_order_relaxed); }
    // For GpuAllocator: its blocks (counted as memory_stats().pool_blocks) and dedicated memory it frees.
    bool allocate_pool_block(VkDeviceSize size, uint32_t mem_type, VkDeviceMemory& out);
    void free_pool_block(VkDeviceMemory mem, VkDeviceSize size, bool mapped);
    // A block made of memory that was kept (`made`), or one whose memory is kept: the statistics alone.
    void note_pool_block(VkDeviceSize size, bool made);
    void free_device_memory(VkDeviceMemory mem, VkDeviceSize bytes, uint8_t kind);
    // The calling thread allocates in the background: its vkAllocateMemory / vkFreeMemory time is not game-thread time
    // (AllocWindow::bg_*, alloc_busy_ns()).
    static void mark_background_alloc_thread();

    VkCommandBuffer begin_one_time_commands();
    void end_one_time_commands(VkCommandBuffer cmd);

    uint32_t find_memory_type(uint32_t type_filter, VkMemoryPropertyFlags props) const;

    // Device memory currently allocated through create_buffer / create_image, in bytes. On this SoC it is system
    // RAM, and the vendor's memory manager counts it against the app (ColorOS killed the game at about 5.2 GB in
    // log 223943), but only the mapped part of the buffers shows up in the process's RSS.
    struct MemoryStats {
        uint64_t buffers = 0;         // all buffers (sub-allocated ones included)
        uint64_t buffers_mapped = 0;  // of them host-visible (mapped: part of RSS once touched)
        uint64_t images = 0;          // all images (sub-allocated ones included)
        uint64_t heaps = 0;         // blocks of placed resources (allocate_block)
        uint64_t heaps_mapped = 0;  // of them mapped
        uint64_t pool_blocks = 0;   // GpuAllocator blocks
        uint64_t pool_used = 0;     // of them handed out (inside `buffers` / `images`)
        // What the device holds for the process (-[MTLDevice currentAllocatedSize]).
        uint64_t device_total() const { return buffers + images + heaps + (pool_blocks > pool_used ? pool_blocks - pool_used : 0); }
    };
    MemoryStats memory_stats() const {
        return {mem_buffers_.load(std::memory_order_relaxed), mem_buffers_mapped_.load(std::memory_order_relaxed),
                mem_images_.load(std::memory_order_relaxed), mem_heaps_.load(std::memory_order_relaxed),
                mem_heaps_mapped_.load(std::memory_order_relaxed), mem_pool_blocks_.load(std::memory_order_relaxed),
                mem_pool_used_.load(std::memory_order_relaxed)};
    }

    // What vkAllocateMemory / vkFreeMemory cost, by what the memory is for (docs/optimization-audit-5.md, M9: the
    // "Memory allocations" line). Log 220507 had single allocations of 45-97 ms while the world streamed in; this
    // says which allocations they are (kind, size, memory type) before any sub-allocator is written for them.
    enum AllocKind : uint8_t { kAllocBuffer = 0, kAllocImage = 1, kAllocBlock = 2, kAllocPool = 3, kAllocKinds = 4 };
    static constexpr int kAllocTimeBuckets = 6;  // < 0.1, < 0.5, < 2, < 8, < 32, >= 32 ms
    static constexpr int kAllocSizeBuckets = 6;  // < 64 KiB, < 1, < 4, < 16, < 64, >= 64 MiB
    struct AllocSlow {                           // one call of >= 2 ms
        int64_t end_ns = 0;                      // steady_ns() when the call returned
        uint32_t us = 0;
        uint64_t bytes = 0;
        uint8_t kind = 0, mem_type = 0;
        bool is_free = false;
        int tid = 0;
    };
    struct AllocWindow {
        uint64_t n[kAllocKinds] = {}, ns[kAllocKinds] = {}, bytes[kAllocKinds] = {};
        uint64_t free_n[kAllocKinds] = {}, free_ns[kAllocKinds] = {};
        uint64_t time_hist[kAllocTimeBuckets] = {};  // allocations only
        uint64_t size_hist[kAllocSizeBuckets] = {};  // allocations only
        uint64_t size_ns[kAllocSizeBuckets] = {};    // their time by size bucket
        uint64_t max_ns = 0, free_max_ns = 0;
        uint64_t bg_n = 0, bg_ns = 0;  // of all calls: on a background thread (GpuAllocator's), not a game thread
        std::vector<AllocSlow> slow;  // the longest calls of the window (at most kAllocSlowKept), any order
    };
    static constexpr size_t kAllocSlowKept = 12;
    // The counts since the last call (the caller logs them), then starts a new window.
    AllocWindow take_alloc_window();
    // Time spent in vkAllocateMemory + vkFreeMemory over the run, all threads (per-frame deltas: long frames).
    uint64_t alloc_busy_ns() const { return alloc_busy_ns_.load(std::memory_order_relaxed); }
    static int64_t now_ns() { return steady_ns(); }

    // Replaces the (empty) pipeline cache with one seeded from `path` when the file exists, is smaller than
    // kMaxPipelineCacheFile and its header matches this device/driver. Call before any pipeline is created.
    static constexpr long kMaxPipelineCacheFile = 512L << 20;
    bool load_pipeline_cache(const std::string& path);
    // Writes the current pipeline cache to `path` (via a temp file + rename). Thread-safe.
    bool save_pipeline_cache(const std::string& path);
    // The driver keeps what it compiles in files of its own (Mesa's disk cache, driver_keeps_pipelines_itself in
    // metal_runtime_setup_support.inl): pipeline_cache() then starts empty and is never written, the driver finds in its
    // files whatever that one lacks. Set before any pipeline is made.
    void set_driver_keeps_pipelines(bool on) { driver_keeps_pipelines_ = on; }
    bool driver_keeps_pipelines() const { return driver_keeps_pipelines_; }
    VkInstance instance() const { return instance_; }
    VkPhysicalDevice physical_device() const { return physical_device_; }
    VkDevice device() const { return device_; }
    VkQueue graphics_queue() const { return graphics_queue_; }
    // External synchronisation of graphics_queue() (vkQueueSubmit, vkQueuePresentKHR, vkQueueWaitIdle,
    // vkDeviceWaitIdle). end_one_time_commands() and shutdown() take it themselves; every other queue user, present()
    // included, holds it around the call. Lock order: the Metal runtime's recording lock (g_vk_cmd_mtx) first, then this one.
    std::mutex& queue_mutex() { return queue_mtx_; }
    uint32_t graphics_queue_family() const { return graphics_qf_; }
    VkCommandPool command_pool() const { return command_pool_; }
    VkPipelineCache pipeline_cache() const { return pipeline_cache_; }

    VkSwapchainKHR swapchain() const { return swapchain_; }
    VkFormat swapchain_format() const { return swapchain_format_; }
    // VK_EXT_swapchain_colorspace is enabled: the surface may list HDR10 / extended sRGB color spaces.
    bool has_swapchain_colorspace() const { return has_swapchain_colorspace_; }
    // HDR10 output. hdr10_surface(): the surface offers A2B10G10R10_UNORM_PACK32 with HDR10_ST2084 (known once the
    // first swapchain was made). set_hdr_output(): wanted or not, applied by the next create / recreate_swapchain
    // (the caller rebuilds it). hdr_output_active(): the current swapchain is HDR10 (PQ, BT.2020): what is drawn
    // into it must be PQ-encoded. set_hdr_luminance(): the panel's luminances (nits) for vkSetHdrMetadataEXT.
    bool hdr10_surface() const { return hdr10_surface_.load(std::memory_order_acquire); }
    void set_hdr_output(bool on) { want_hdr_.store(on && !hdr_refused(), std::memory_order_release); }
    // The platform did not give the HDR10 swapchain's window a PQ dataspace (create_swapchain): no HDR10 for the rest
    // of the run, every later request stays SDR.
    bool hdr_refused() const { return hdr_refused_.load(std::memory_order_acquire); }
    bool hdr_output_wanted() const { return want_hdr_.load(std::memory_order_acquire); }
    bool hdr_output_active() const { return hdr_active_.load(std::memory_order_acquire); }
    // sRGB SDR swapchain (BGRA8_SRGB / RGBA8_SRGB): set when the game's CAMetalLayer uses an sRGB pixelFormat
    // (MTLPixelFormatBGRA8Unorm_sRGB / RGBA8Unorm_sRGB) so direct draws into swapchain images perform hardware
    // linear->sRGB encoding instead of writing raw linear values into a UNORM swapchain.
    bool srgb_surface() const { return srgb_surface_.load(std::memory_order_acquire); }
    void set_srgb_swapchain(bool on) { want_srgb_.store(on, std::memory_order_release); }
    bool srgb_swapchain_wanted() const { return want_srgb_.load(std::memory_order_acquire); }
    bool srgb_swapchain_active() const { return srgb_active_.load(std::memory_order_acquire); }
    void set_hdr_luminance(float max_nits, float max_avg_nits, float min_nits) {
        hdr_max_nits_ = max_nits;
        hdr_max_avg_nits_ = max_avg_nits;
        hdr_min_nits_ = min_nits;
    }
    // Swapchain images were created with TRANSFER_SRC (the surface supports it): pixels can be read back.
    bool swapchain_readable() const { return swapchain_readable_; }
    // The swapchain's size in the orientation the user sees (landscape on the phone). The images themselves are
    // swapchain_image_extent(): with pre-rotation on they are in the panel's natural (portrait) orientation.
    VkExtent2D swapchain_extent() const { return swapchain_extent_; }
    VkExtent2D swapchain_image_extent() const { return swapchain_image_extent_; }
    // Pre-rotation: 0 = none (the compositor rotates), 1 / 2 / 3 = the images hold the picture turned 90 / 180 / 270
    // degrees clockwise (preTransform = currentTransform), and whoever writes them must draw it turned.
    uint32_t swapchain_rotation() const { return swapchain_rotation_; }
    // Off: preTransform IDENTITY as before 0.1.172 (marker machlator_no_prerotate). Call before init().
    void set_prerotate(bool on) { prerotate_ = on; }
    // Present without waiting for the display's refresh (in-game setting "Unlock the refresh-rate cap", 0.1.271):
    // MAILBOX (no tearing: the newest image replaces a queued one) if the surface offers it, else IMMEDIATE, else
    // FIFO. Takes effect at the next create_swapchain / recreate_swapchain. present_mode() = the mode in use.
    void set_present_unlocked(bool on) { present_unlocked_ = on; }
    bool present_unlocked() const { return present_unlocked_; }
    VkPresentModeKHR present_mode() const { return present_mode_; }
    // True once after the display orientation stopped matching the swapchain's pre-rotation (the phone was turned
    // over): the caller rebuilds the swapchain.
    bool take_rotation_stale() { return rotation_stale_.exchange(false, std::memory_order_acq_rel); }
    const std::vector<VkImage>& swapchain_images() const { return swapchain_images_; }
    const std::vector<VkImageView>& swapchain_views() const { return swapchain_views_; }

    // "system" or "custom:<driver_lib>" — the driver the instance was actually created on.
    const std::string& driver_label() const { return driver_label_; }

    bool supports_dynamic_rendering() const { return has_dynamic_rendering_; }
    bool supports_bda() const { return has_bda_; }
    bool supports_depth_clip_control() const { return has_depth_clip_control_; }
    bool depth_bias_clamp_enabled() const { return has_depth_bias_clamp_; }
    // dualSrcBlend: Metal [[color(0), index(1)]] outputs and MTLBlendFactorSource1* blend factors.
    bool dual_src_blend_enabled() const { return has_dual_src_blend_; }
    // Images may be made in VK_FORMAT_A8_UNORM_KHR (VK_KHR_maintenance5); what the format can do is asked for apart.
    bool a8_format_enabled() const { return has_a8_format_; }
    bool depth_clamp_dynamic_enabled() const { return has_dyn_depth_clamp_; }
    // depthClamp feature (enabled whenever offered): depthClampEnable in a pipeline's rasterization state.
    bool depth_clamp_enabled() const { return has_depth_clamp_; }
    // depthBounds: a draw may pass only where the depth already stored lies between two values.
    bool depth_bounds_enabled() const { return has_depth_bounds_; }
    // tessellationShader feature (enabled whenever offered): Metal drawPatches pipelines (metal_tess.hpp).
    bool tessellation_enabled() const { return has_tessellation_; }
    // VK_EXT_mesh_shader with taskShader and meshShader (metal_runtime_mesh_desc.inl), its limits, its two draw calls, and
    // why it is not there (null when it is).
    bool mesh_shaders_enabled() const { return has_mesh_shaders_; }
    const VkPhysicalDeviceMeshShaderPropertiesEXT& mesh_shader_props() const { return mesh_props_; }
    PFN_vkCmdDrawMeshTasksEXT draw_mesh_tasks() const { return draw_mesh_tasks_; }
    PFN_vkCmdDrawMeshTasksIndirectEXT draw_mesh_tasks_indirect() const { return draw_mesh_tasks_indirect_; }
    const char* mesh_shaders_off_reason() const { return mesh_off_reason_; }
    // shaderOutputLayer and shaderOutputViewportIndex: a vertex shader may say which layer and viewport a triangle goes to.
    bool vertex_layer_enabled() const { return has_vertex_layer_; }
    // VK_EXT_rasterization_order_attachment_access (or the ARM one) with rasterizationOrderColorAttachmentAccess:
    // framebuffer fetch reads attachments in primitive order (metal runtime kFetchSet).
    bool raster_order_color_enabled() const { return has_raster_order_color_; }
    // The swapchain images may be input attachments (framebuffer fetch in a pass into the drawable).
    bool swapchain_input_attachment() const { return swapchain_input_attachment_; }
    // occlusionQueryPrecise: MTLVisibilityResultModeCounting queries get exact sample counts.
    bool occlusion_precise_enabled() const { return has_occlusion_precise_; }
    // MTLSamplerDescriptor.maxAnisotropy > 1 / MTLSamplerAddressModeMirrorClampToEdge.
    bool sampler_anisotropy_enabled() const { return has_sampler_aniso_; }
    float max_sampler_anisotropy() const { return max_sampler_aniso_; }
    bool sampler_mirror_clamp_enabled() const { return has_mirror_clamp_; }
    // One allocation of this size cannot be had, whatever is freed first (alloc_guard.hpp).
    bool never_fits(uint64_t bytes) const { return alloc_never_fits(alloc_limits_, bytes); }
    // descriptorBindingUpdateUnusedWhilePending: free table slots may be written while the GPU uses the set.
    bool update_unused_while_pending() const { return update_unused_while_pending_; }

    // VK_EXT_device_fault: after VK_ERROR_DEVICE_LOST, logs the driver's fault report (faulting GPU
    // virtual addresses with their access type, vendor fault codes) and returns the non-zero reported
    // addresses. No-op (empty result) without the extension.
    std::vector<uint64_t> log_device_fault();

    // VK_KHR_pipeline_executable_properties enabled: pipelines created with
    // VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR report the driver's compile statistics.
    bool supports_executable_stats() const { return has_exec_props_; }
    // VK_EXT_graphics_pipeline_library (+ VK_KHR_pipeline_library) enabled: pipelines linked from per-stage libraries
    // (metal_runtime_pso_gpl.inl). fast_linking: the driver says a link without link-time optimisation is cheap.
    bool supports_pipeline_library() const { return has_gpl_; }
    bool pipeline_library_fast_linking() const { return gpl_fast_linking_; }
    // VK_EXT_shader_image_atomic_int64 enabled with shaderImageInt64Atomics, and R64_UINT storage images take atomics
    // (Metal ulong texture atomics through R64_UINT views, metal_shaders.hpp kR64Binding).
    bool image_atomic_int64() const { return has_image_atomic64_; }
    // VK_KHR_fragment_shader_barycentric enabled ([[barycentric_coord]]).
    bool fragment_barycentric() const { return has_barycentric_; }
    // shaderBufferInt64Atomics enabled (with shaderInt64): 64-bit atomics on buffers.
    bool buffer_atomic_int64() const { return has_buffer_atomic64_; }
    // pipelineCreationCacheControl (Vulkan 1.3): VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT asks the
    // pipeline cache only and returns VK_PIPELINE_COMPILE_REQUIRED instead of compiling.
    bool supports_cache_control() const { return has_cache_control_; }
    // shaderIntegerDotProduct enabled (OpSDot on 4x8-bit packed ints; the network upscaler, runtime/graphics/nn), and
    // whether the hardware does the signed packed form in one instruction (VK 1.3 properties).
    bool supports_int_dot() const { return has_int_dot_; }
    bool int_dot_accelerated() const { return int_dot_accel_; }
    // What FSR 4 Lite uses where it is there (graphics/fsr4lite): 16-bit floats in shaders, quads in compute shaders
    // (VK_KHR_compute_shader_derivatives), Android's shared buffers as Vulkan memory (the NPU writes into them).
    bool supports_float16() const { return has_float16_; }
    bool supports_compute_derivatives() const { return has_cs_derivatives_; }
    bool supports_android_buffers() const { return has_android_buffers_; }
    // VK_EXT_shader_module_identifier enabled (with cache control): a pipeline stage can name its module by the
    // identifier the driver gave it, so a pipeline-cache hit needs no SPIR-V (metal_runtime_pso_library.inl).
    bool supports_module_identifiers() const { return has_module_ids_; }
    PFN_vkGetShaderModuleIdentifierEXT get_module_identifier() const { return get_module_identifier_; }
    // VK_EXT_image_compression_control enabled for its query only (nullptr = unavailable).
    PFN_vkGetImageSubresourceLayout2EXT get_image_layout2() const { return has_img_compression_query_ ? get_image_layout2_ : nullptr; }
    // VK_EXT_image_compression_control is on: t_image_uncompressed can take an image's compression out.
    bool can_disable_image_compression() const { return has_img_compression_query_; }
    // Memory requirements of an uncompressed optimal-tiling image as create_image would make it under
    // t_image_uncompressed (a throw-away image is created and destroyed; no memory is allocated). False when the
    // device cannot make it.
    bool uncompressed_image_requirements(VkImageType type, VkFormat format, VkExtent3D extent, uint32_t mips,
                                         uint32_t layers, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                         VkImageCreateFlags flags, VkMemoryRequirements& out);
    // VK_AMD_buffer_marker enabled: vkCmdWriteBufferMarkerAMD, allowed inside a render pass (null when not enabled).
    PFN_vkCmdWriteBufferMarkerAMD write_buffer_marker() const { return write_buffer_marker_; }
    // The GPU's generation, the driver and its version, and the choices that follow from them; known from init on.
    const GpuProfile& gpu() const { return profile_; }
    // The driver the runtime was developed against (Mesa Turnip). Used only to leave its shaders exactly as they
    // are where another driver needs something requested explicitly.
    bool is_mesa_turnip() const { return profile_.turnip(); }
    bool is_qualcomm_driver() const { return profile_.qualcomm_driver(); }
    // Constant buffers as UBOs is on (requested, Qualcomm's driver, every feature present); buffers with uniform usage
    // are then 256-byte aligned.
    bool ubo_cbuffers() const { return ubo_cbuffers_; }
    bool ubo_cbuffers_exact() const { return ubo_cbuffers_exact_; }  // Mali (metal_shaders.hpp set_ubo_cbuffers_exact)
    // No shaderClipDistance (Mali): the translator emulates [[clip_distance]] (metal_shaders.hpp).
    bool clip_distance_emulated() const { return clip_distance_emulated_; }
    // Uniform texel buffers in an update-after-bind, dynamically / non-uniformly indexed bindless array (native
    // texture-buffer reads, metal_shaders.hpp kTexelBufferBinding).
    bool texel_buffer_views() const { return texel_buffer_views_; }
    // Storage texel buffers likewise, read and written without a format in the shader (kStorageTexelBufferBinding).
    bool storage_texel_buffers() const { return storage_texel_buffers_; }
    // What the offset of a texel-buffer view of `bpp`-byte elements must be a multiple of.
    VkDeviceSize texel_buffer_align(uint32_t bpp) const {
        return texel_buffer_align_single_ && bpp != 0 ? std::min<VkDeviceSize>(min_texel_buffer_align_, bpp)
                                                      : std::max<VkDeviceSize>(1, min_texel_buffer_align_);
    }
    uint32_t max_texel_buffer_elems() const { return max_texel_buffer_elems_; }
    PFN_vkCmdPushDescriptorSetKHR push_descriptor_set() const { return push_descriptor_set_; }

    // Wave width of translated shaders. The translator models Metal's 32-lane SIMD-groups as the two halves of a
    // 64-lane wave (air_lower_builtins.cpp, var_sg_lane: ballot words x / y, cluster reads of lanes 0-31 / 32-63).
    // Adreno 825 / 830 run only 64-lane waves; Adreno 6xx / 7xx and the 840 can also run 128 (Turnip then reports
    // subgroupSize 128 and compiles every fragment / compute shader for SubgroupSize 128), which breaks that model on
    // lanes 64-127.
    static constexpr uint32_t kTranslatorWave = 64;
    // VkPipelineShaderStageRequiredSubgroupSizeCreateInfo (requiredSubgroupSize 64) for a translated shader of
    // `stage`, or nullptr when the stage already runs 64-lane waves only or the device cannot be asked.
    const void* wave64_stage_pnext(VkShaderStageFlagBits stage) const {
        return (wave64_pinned_stages_ & stage) ? &wave64_info_ : nullptr;
    }
    // Most invocations of a compute workgroup with the wave pinned to 64 (maxComputeWorkgroupSubgroups * 64), 0 = no
    // extra limit.
    uint32_t wave64_max_invocations() const { return wave64_max_invocations_; }
    // Subgroup size the translated fragment / compute shaders see: 64 when native or pinned, else the device's.
    uint32_t translated_subgroup_size() const { return translated_subgroup_size_; }
    // "VS[mwpc=4 ic=2310 ...] Binning VS[...] FS[...]": every executable of `pipe` with its statistics, names
    // shortened to the initials of their words (the full names are logged once, as a legend). Empty when the
    // extension is off or the pipeline has no statistics.
    std::string pipeline_executable_stats(VkPipeline pipe);
    // Internal representations of a pipeline created with VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR:
    // (executable name, representation name, text) for every representation whose name contains `ir_filter`
    // (e.g. "Assembly"). Empty when unsupported.
    struct ExecutableIr {
        std::string executable;
        std::string name;
        std::string text;
    };
    std::vector<ExecutableIr> pipeline_executable_ir(VkPipeline pipe, const char* ir_filter);

private:
    void destroy_swapchain();
    static int64_t steady_ns();  // CLOCK_MONOTONIC, the clock of VK_GOOGLE_display_timing on Android
    // Log lines of acquire_next_image / present: a long run without an image, OUT_OF_DATE, SURFACE_LOST.
    void note_acquire_result(VkResult r);
    void log_swapchain_error(const char* op, VkResult r);
    static constexpr uint64_t kAcquireForeverSliceNs = 1'000'000'000ULL;  // one wait of an acquire "forever"
    static constexpr int64_t kAcquireStallLogNs = 1'000'000'000LL;        // first log of a run without an image
    static constexpr int64_t kAcquireStallGapNs = 250'000'000LL;          // a longer pause between tries ends a run
    std::atomic<int64_t> acquire_wait_since_ns_{0};  // start of the current run of VK_TIMEOUT / VK_NOT_READY, 0 = none
    std::atomic<int64_t> acquire_wait_next_log_ns_{kAcquireStallLogNs};
    std::atomic<int64_t> acquire_last_try_ns_{0};
    std::atomic<uint64_t> swapchain_out_of_date_{0}, swapchain_surface_lost_{0};
    // vkAllocateMemory / vkFreeMemory through these: they feed take_alloc_window().
    VkResult alloc_memory(const VkMemoryAllocateInfo& mai, VkDeviceMemory& out, AllocKind kind);
    bool refuse_alloc(uint64_t bytes, AllocKind kind) const;
    void free_memory(VkDeviceMemory mem, VkDeviceSize bytes, AllocKind kind);
    void note_alloc_call(AllocKind kind, uint64_t bytes, uint32_t mem_type, int64_t t0, int64_t t1, bool is_free);
    std::mutex alloc_stats_mtx_;
    AllocWindow alloc_win_;
    std::atomic<uint64_t> alloc_busy_ns_{0};
    void collect_display_timing_locked(int64_t now);
    // Loads the loader (custom first when configured), creates instance_. Logs every fallback.
    bool create_instance(const std::vector<const char*>& inst_exts, const VkDriverConfig* driver);
    void log_gpu_summary(const VkPhysicalDeviceProperties& props, const std::string& missing) const;
    // Validation layer (MACHLATOR_VK_VALIDATION, diagnostic): its messages go to the log as MLR_VKVAL.
    void install_validation_messenger();
    bool validation_ = false;
    VkDebugUtilsMessengerEXT val_messenger_ = VK_NULL_HANDLE;
    // Address report (set_address_report_requested).
    void note_memory(VkDeviceMemory mem, VkDeviceSize size, uint32_t mem_type);
    bool address_report_requested_ = false, address_report_ = false;
    uint32_t vrs_requested_ = 0, vrs_size_ = 0;  // set_vrs_requested

    std::string driver_label_;

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue graphics_queue_ = VK_NULL_HANDLE;
    std::mutex queue_mtx_;
    struct BindNote {
        uint64_t after = 0;  // queued after this command buffer
        int64_t ns = 0;
        uint32_t buffers = 0, images = 0, bound = 0, unbound = 0;
        uint64_t bytes = 0;
    };
    std::atomic<uint64_t> submit_mark_{0};
    std::mutex bind_notes_mtx_;
    std::vector<BindNote> bind_notes_;  // ring
    uint64_t bind_note_count_ = 0;
    VkFence bind_idle_fence_ = VK_NULL_HANDLE;  // MACHLATOR_SPARSE_SYNC=1 (queue_mtx_)
    std::atomic<uint64_t> bind_idle_waits_{0}, bind_idle_ns_{0}, bind_idle_late_{0};
    uint32_t graphics_qf_ = 0;
    VkCommandPool command_pool_ = VK_NULL_HANDLE;
    VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
    bool driver_keeps_pipelines_ = false;

    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat swapchain_format_ = VK_FORMAT_B8G8R8A8_UNORM;
    bool swapchain_readable_ = false;
    bool window_refused_ = false;
    std::atomic<uint32_t> extra_swapchain_images_{0};
    VkExtent2D forced_extent_{0, 0};  // one-shot size for the next create_swapchain (recreate_swapchain(w, h))
    VkExtent2D swapchain_extent_{0, 0};
    VkExtent2D swapchain_image_extent_{0, 0};
    uint32_t swapchain_rotation_ = 0;
    VkSurfaceTransformFlagBitsKHR swapchain_pre_transform_ = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkSurfaceTransformFlagBitsKHR swapchain_created_for_ = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;  // currentTransform then
    bool prerotate_ = true;
    bool present_unlocked_ = false;
    VkPresentModeKHR present_mode_ = VK_PRESENT_MODE_FIFO_KHR;
    std::atomic<bool> rotation_stale_{false};
    std::atomic<int64_t> last_transform_check_ns_{0};
    // After a VK_SUBOPTIMAL_KHR from acquire or present: asks for a swapchain rebuild (rotation_stale_) when the
    // display's orientation is no longer the one the swapchain was made for.
    void note_suboptimal();
    std::vector<VkImage> swapchain_images_;
    std::vector<VkImageView> swapchain_views_;

    VkPhysicalDeviceMemoryProperties mem_props_{};
    bool has_dynamic_rendering_ = false;
    bool has_bda_ = false;
    bool has_depth_clip_control_ = false;
    bool has_depth_bias_clamp_ = false;
    bool has_depth_clamp_ = false;
    bool has_tessellation_ = false;
    bool has_mesh_shaders_ = false;
    bool has_vertex_layer_ = false;
    const char* mesh_off_reason_ = nullptr;
    VkPhysicalDeviceMeshShaderPropertiesEXT mesh_props_{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT};
    PFN_vkCmdDrawMeshTasksEXT draw_mesh_tasks_ = nullptr;
    PFN_vkCmdDrawMeshTasksIndirectEXT draw_mesh_tasks_indirect_ = nullptr;
    bool has_raster_order_color_ = false;
    bool swapchain_input_attachment_ = false;
    bool has_occlusion_precise_ = false;
    bool has_dual_src_blend_ = false;
    bool has_a8_format_ = false;
    bool has_dyn_depth_clamp_ = false;
    bool has_sampler_aniso_ = false;
    float max_sampler_aniso_ = 1.0f;
    AllocLimits alloc_limits_;  // alloc_guard.hpp
    bool update_unused_while_pending_ = false;
    bool has_mirror_clamp_ = false;
    bool has_depth_bounds_ = false;
    bool has_draw_indirect_count_ = false;
    bool has_multi_draw_indirect_ = false;
    bool has_headless_ = false;
    bool has_swapchain_colorspace_ = false;  // VK_EXT_swapchain_colorspace (instance): HDR / wide-gamut color spaces
    bool surface_formats_logged_ = false;    // every format / color space of the surface, logged at the first swapchain
    // HDR output (set_hdr_output): the surface offers A2B10G10R10 + HDR10_ST2084 (checked at every swapchain), the
    // output is wanted, the current swapchain is HDR10; VK_EXT_hdr_metadata and the panel's luminances.
    std::atomic<bool> hdr10_surface_{false};
    std::atomic<bool> want_hdr_{false};
    std::atomic<bool> hdr_refused_{false};
    std::atomic<bool> hdr_active_{false};
    // sRGB SDR swapchain (set_srgb_swapchain): surface offers BGRA8/RGBA8_SRGB + SRGB_NONLINEAR.
    std::atomic<bool> srgb_surface_{false};
    std::atomic<bool> want_srgb_{false};
    std::atomic<bool> srgb_active_{false};
    ANativeWindow* window_ = nullptr;  // the surface's window (init / replace_surface): HDR10 dataspace check
    bool has_hdr_metadata_ = false;
    PFN_vkSetHdrMetadataEXT set_hdr_metadata_ = nullptr;
    float hdr_max_nits_ = 0.0f, hdr_max_avg_nits_ = 0.0f, hdr_min_nits_ = 0.0f;
    bool has_device_fault_ = false;
    bool has_exec_props_ = false;
    bool has_gpl_ = false;
    bool has_image_atomic64_ = false;
    bool has_barycentric_ = false;
    bool has_buffer_atomic64_ = false;
    bool has_dmabuf_export_ = false;
    bool has_memory_fd_ = false;  // VK_KHR_external_memory_fd is enabled
    bool has_ready_fd_ = false;   // VK_KHR_external_semaphore_fd is, and the driver imports sync_files
    bool sparse_heaps_ = false;              // see sparse_heaps()
    bool heap_ranges_ = false;               // see heap_ranges()
    bool heap_ranges_hold(bool bda);         // tried out on the GPU in init(), before the device is made
    const char* try_heap_range(uint32_t mem_type, bool& stuck);  // null: right
    std::atomic<uint64_t> range_made_{0}, range_binds_{0}, range_unbinds_{0}, range_late_{0}, range_failed_{0}, range_ns_{0};
    bool sparse_pieces_ = false;             // see sparse_pieces()
    bool placed_maps_requested_ = false;
    bool placed_maps_ = false;               // see placed_maps(); always on with sparse_heaps_
    VkDeviceSize placed_map_align_ = 4096;   // see placed_map_alignment()
    PFN_vkVoidFunction map_memory2_ = nullptr;    // vkMapMemory2KHR (own structures in vk_context.cpp: older headers)
    PFN_vkVoidFunction unmap_memory2_ = nullptr;  // vkUnmapMemory2KHR
    bool unmap_reserve_ = false;             // VK_MEMORY_UNMAP_RESERVE_BIT_EXT is offered
    bool placed_quiet_ = false;              // init() tries placed maps out: a refusal is no error yet
    // The driver's mappings are moved to their place (placed_move.hpp): where each of them is now. `stuck`: the driver may
    // neither unmap nor free it any more (MoveResult::kHole).
    struct MovedMap {
        void* at = nullptr;
        VkDeviceSize size = 0;
        bool stuck = false;
    };
    bool placed_by_move_ = false;
    std::mutex moved_mtx_;
    std::unordered_map<VkDeviceMemory, MovedMap> moved_;
    std::atomic<uint32_t> moved_stuck_{0};
    bool move_block_to(VkDeviceMemory mem, VkDeviceSize size, void* addr);
    bool placed_maps_hold();
    void guard_uncached_memory(uint32_t vendor);
    bool gpl_fast_linking_ = false;
    bool has_cache_control_ = false;
    bool has_int_dot_ = false;
    bool int_dot_accel_ = false;
    bool has_float16_ = false;
    bool has_cs_derivatives_ = false;
    bool has_android_buffers_ = false;
    bool module_ids_requested_ = true;
    bool has_module_ids_ = false;
    bool ubo_cbuffers_requested_ = true;
    bool turnip_loop_ubo_requested_ = false;
    bool clip_distance_emulated_ = false;
    bool texel_buffer_views_ = false;
    bool storage_texel_buffers_ = false;
    bool texel_buffer_align_single_ = false;
    VkDeviceSize min_texel_buffer_align_ = 256;
    uint32_t max_texel_buffer_elems_ = 0;
    bool robust_image_off_ = false;
    bool robust_buffer_on_ = false;
    bool game_vulkan_ = false;
    GameVulkanInfo game_vulkan_info_;
    bool ubo_cbuffers_ = false;
    bool ubo_cbuffers_exact_ = false;
    PFN_vkCmdPushDescriptorSetKHR push_descriptor_set_ = nullptr;
    PFN_vkGetShaderModuleIdentifierEXT get_module_identifier_ = nullptr;
    bool has_img_compression_query_ = false;
    PFN_vkGetImageSubresourceLayout2EXT get_image_layout2_ = nullptr;
    bool has_buffer_marker_ = false;
    PFN_vkCmdWriteBufferMarkerAMD write_buffer_marker_ = nullptr;
    bool ray_query_requested_ = false;
    bool mali_ray_query_ = false;
    bool has_ray_query_ = false;
    uint32_t accel_scratch_align_ = 1;
    GpuProfile profile_;
    VkShaderStageFlags wave64_pinned_stages_ = 0;
    uint32_t wave64_max_invocations_ = 0;
    uint32_t translated_subgroup_size_ = kTranslatorWave;
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo wave64_info_{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, nullptr, kTranslatorWave};
    std::atomic<bool> exec_legend_logged_{false};
    std::atomic<uint64_t> mem_buffers_{0}, mem_buffers_mapped_{0}, mem_images_{0}, mem_heaps_{0}, mem_heaps_mapped_{0};
    std::atomic<uint64_t> mem_pool_blocks_{0}, mem_pool_used_{0}, img_dedicated_pref_{0};
    std::unique_ptr<GpuAllocator> allocator_;
    bool suballoc_requested_ = false;
    std::mutex lazy_map_mtx_;  // map_lazily
    std::mutex one_time_mtx_;  // command_pool_: held from begin_one_time_commands to end_one_time_commands
    VkDeviceSize buffer_image_granularity_ = 1;
    std::atomic<size_t> last_saved_cache_size_{0};

    // VK_GOOGLE_display_timing (present / collect_display_timing_locked; all dt_ fields under queue_mtx_).
    bool has_display_timing_ = false;
    bool has_filter_cubic_ = false;
    PFN_vkGetRefreshCycleDurationGOOGLE get_refresh_cycle_ = nullptr;
    PFN_vkGetPastPresentationTimingGOOGLE get_past_timing_ = nullptr;
    std::atomic<int64_t> refresh_cycle_ns_{0};
    static constexpr uint32_t kDtCalls = 64;
    struct DtCall {
        uint32_t id = 0;
        int64_t call_ns = 0;
    };
    DtCall dt_calls_[kDtCalls] = {};
    uint32_t dt_present_id_ = 0, dt_last_id_ = 0;
    int64_t dt_last_actual_ns_ = 0, dt_win_start_ns_ = 0, dt_refresh_checked_ns_ = 0;
    uint64_t dt_frames_ = 0, dt_late_ = 0, dt_iv_n_ = 0, dt_lat_n_ = 0;
    uint64_t dt_refreshes_[5] = {};
    double dt_iv_sum_ms_ = 0.0, dt_iv_min_ms_ = 0.0, dt_iv_max_ms_ = 0.0, dt_lat_sum_ms_ = 0.0, dt_lat_max_ms_ = 0.0;
};

}  // namespace machlator::gfx::vk
