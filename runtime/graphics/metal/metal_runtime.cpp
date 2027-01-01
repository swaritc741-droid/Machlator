#include "metal_api.hpp"
#include "metal_shaders.hpp"
#include "function_index.hpp"
#include "spirv_relaxed.hpp"
#include "metal_tess.hpp"
#include "constexpr_sampler.hpp"
#include "metal_runtime_draw_trail.hpp"
#include "indexed_draw_split.hpp"
#include "metal_runtime_msl_entries.hpp"
#include "metal_runtime_msl_known.hpp"
#include "metal_runtime_msl_rescue.hpp"
#include "metal_runtime_recent_functions.hpp"
#include "metal_runtime_shaders_ahead.hpp"
#include "metal_runtime_source_text.hpp"
#include "msl_to_air.hpp"
#include "compile_governor.hpp"
#include "metal_bg3fx.hpp"
#include "metal_runtime_away.hpp"
#include "metal_runtime_begun_pipelines.hpp"
#include "metal_runtime_buffer_mirror.hpp"
#include "metal_runtime_compute_run.hpp"
#include "metal_runtime_constant_limit.hpp"
#include "metal_runtime_cpu_copy.hpp"
#include "metal_runtime_empty_fragment.hpp"
#include "metal_runtime_fault_point.hpp"
#include "metal_runtime_fetch_order.hpp"
#include "metal_runtime_gpu_pauses.hpp"
#include "metal_runtime_event_order.hpp"
#include "metal_runtime_queue_ahead.hpp"
#include "metal_runtime_flash_rule.hpp"
#include "metal_runtime_white_patch_rule.hpp"
#include "metal_runtime_group_join.hpp"
#include "metal_runtime_group_loops.hpp"
#include "metal_runtime_arm_rules.hpp"
#include "metal_runtime_group_rules.hpp"
#include "metal_runtime_loop_guard.hpp"
#include "metal_runtime_loop_search.hpp"
#include "metal_runtime_group_size.hpp"
#include "pass_skip_command.hpp"
#include "metal_runtime_heap_faults.hpp"
#include "metal_runtime_heap_pieces.hpp"
#include "metal_runtime_heap_rules.hpp"
#include "metal_runtime_heap_twins.hpp"
#include "metal_runtime_icb_batches.hpp"
#include "metal_runtime_memory_views.hpp"
#include "metal_runtime_mesh_compute.hpp"
#include "metal_runtime_mesh_fallback.hpp"
#include "metal_runtime_mesh_passes.hpp"
#include "metal_runtime_mesh_stages.hpp"
#include "metal_runtime_only_drawn.hpp"
#include "metal_runtime_particles.hpp"
#include "metal_runtime_pass_overlap.hpp"
#include "metal_runtime_program.hpp"
#include "metal_runtime_pso_wait.hpp"
#include "metal_runtime_driver_crowd.hpp"
#include "metal_runtime_format_rules.hpp"
#include "metal_runtime_link_rule.hpp"
#include "../vulkan/format_blocks.hpp"
#include "metal_runtime_present_pacing.hpp"
#include "metal_runtime_queued_uploads.hpp"
#include "metal_runtime_readback_run.hpp"
#include "metal_runtime_span_index.hpp"
#include "metal_runtime_staging_pool.hpp"
#include "metal_runtime_submit_note.hpp"
#include "metal_runtime_surface_picture.hpp"
#include "metal_runtime_compiler_crash.hpp"
#include "metal_runtime_args_refs.hpp"
#include "metal_runtime_args_spare.hpp"
#include "metal_runtime_cmd_parts.hpp"
#include "metal_runtime_enc_state.hpp"
#include "metal_runtime_xfer_ranges.hpp"
#include "present_fit.hpp"
#include "metal4_tables.hpp"
#include "metal_runtime_buffer_cover.hpp"
#include "shared_memory_regions.hpp"
#include "metal_runtime_sampler_limit.hpp"
#include "metal_runtime_scene_detail.hpp"
#include "metal_runtime_mtl4_buffers.hpp"
#include "metal_runtime_second_view.hpp"
#include "metal_runtime_one_piece.hpp"
#include "metal_runtime_scene_rule.hpp"
#include "bake_skip.hpp"
#include "copy_wait.hpp"
#include "heap_reserve.hpp"
#include "heat_hold.hpp"
#include "spirv_draw_merge.hpp"
#include "split_pass.hpp"
#include "metal_runtime_vis_join.hpp"
#include "vis_slots.hpp"
#include "lost_pipelines.hpp"
#include "open_cmdbufs.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <dlfcn.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <climits>
#include <fcntl.h>
#include <malloc.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <semaphore.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <linux/futex.h>
#include "../vela/vela_fsr4.hpp"

#include "../../core/device_info.hpp"
#include "../../core/logger.hpp"
#include "../../core/memory_fault_hook.hpp"
#include "../../core/thread_annotations.hpp"
#include "../../core/uncached_memory.hpp"
#include "../../game/memory_holders.hpp"
#include "../../darwin/cold_memory.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../darwin/darwin_sync.hpp"
#include "../../darwin/freed_memory.hpp"
#include "../../darwin/thread_placement.hpp"
#include "../../darwin/thread_policy.hpp"
#include "../../objc/objc_runtime.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../frameworks/vsync_pacer.hpp"
#include "../../media/game_recorder.hpp"
#include "../../media/recorder_picture.hpp"
#include "../../media/recorder_time.hpp"
#include "../framegen/lsfg_host.hpp"
#include "../fsr4lite/fsr4lite_host.hpp"
#include "../nfru/nfru_host.hpp"
#include "../mvk/late_pipelines.hpp"
#include "../mvk/mvk_direct.hpp"
#include "../mvk/pipeline_book.hpp"
#include "../nn/nn_vk.hpp"
#include "../../vfs/net_vfs.hpp"
#include "../vulkan/perf_hint.hpp"
#include "../vulkan/gpu_allocator.hpp"
#include "../vulkan/gpu_turbo.hpp"
#include "../vulkan/mali_counters.hpp"
#if defined(__ANDROID__)
#include "../vulkan/vk_driver_loader.hpp"
#include "../../core/driver_fault.hpp"
#endif

#include <condition_variable>
#include <deque>
#include <functional>
#include <sys/resource.h>
#ifdef __ANDROID__
#include <android/native_window.h>
#endif

// Apple Blocks runtime (darwin_dispatch.cpp): heap copy of a guest block (MTLCommandBuffer handlers,
// MTLSharedEvent listeners are kept past the call that hands them over).
extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
extern "C" void* darwin_dispatch_queue_create(const char* label, void* attr);
extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*));
extern "C" bool darwin_dispatch_on_concurrent_worker();
// Blocking dispatch_semaphore_wait calls and time (darwin_dispatch.cpp), for the frame pacing log.
extern "C" void darwin_dispatch_semaphore_stats(uint64_t* blocked_waits, uint64_t* blocked_ns);
extern "C" bool darwin_dispatch_data_get(void* data, const uint8_t** out_bytes, size_t* out_size);
// [0] semaphore_signal calls, [1] semaphore_wait calls, [2] semaphores created, [3] QoS requests, [4] applied, [5] failed.
extern "C" void darwin_thread_stats(uint64_t out[6]);

namespace machlator::gfx::metal {

// Pixel format audit (defined next to the kMtlFormats table).
void audit_format_use(uint64_t mtl_fmt, uint32_t use, const char* where);
void log_format_capabilities();
// Are A8Unorm textures images that hold alpha here (else R8 with a swizzle)?
bool a8_images();
namespace bcn {  // metal_runtime_bcn.inl
VkFormat volume_format(uint64_t mtl_fmt, VkFormat vk);
VkFormat view_format(uint64_t mtl_fmt, VkFormat vk, VkFormat image);
}  // namespace bcn

// The Metal runtime is one translation unit: this file holds the public functions (metal_api.hpp) and includes the
// parts below in a fixed order; each part sees everything before it. Split in 0.1.231 without changing the compiled
// code (docs/runtime-audit.md, phase 5, has the map from the old line numbers to the parts). Part names by module:
//   core_     object layouts, locks, shared state, formats and barriers, bindless
//   mem_      heaps, the texture pool, resource lifetime and the MTLBuffer / MTLTexture methods
//   shader_   libraries, functions, vertex input and pipeline descriptors (pso_library: the PSO library)
//   rec_      command buffers, render passes, encoders, draws and dispatches
//   submit_   completion tracking, command pools and the init batch, commit
//   present_  layer, surface, drawables (present, mtlfx: frame composite, upscalers, frame generation)
//   diag_     GPU forensics and timing, stage-0 measurements, the periodic log lines, draw statistics
//             (frame_probe, flash_probe: probes)
//   setup_    class registration and start-up
namespace {

constexpr const char* kTag = "MLR_MTL";

vk::VkContext* g_vk = nullptr;

// Metal ABI structs and the runtime's Metal objects: metal_runtime_core_objects.inl
#include "metal_runtime_core_objects.inl"

// GPU fault forensics and GPU timing: metal_runtime_diag_gpu.inl
#include "metal_runtime_diag_gpu.inl"

// Render and compute encoder objects, class pointers: metal_runtime_rec_encoder_types.inl
#include "metal_runtime_rec_encoder_types.inl"

// Per-thread statistics and the recording / submit locks: metal_runtime_core_locks.inl
#include "metal_runtime_core_locks.inl"

// Stage-0 measurements: metal_runtime_diag_stage0.inl
#include "metal_runtime_diag_stage0.inl"

// Recording guards and shared runtime state: metal_runtime_core_state.inl
#include "metal_runtime_core_state.inl"

// Draw trail: the draw a lost GPU stopped in: metal_runtime_diag_trail.inl
#include "metal_runtime_diag_trail.inl"

// Loops of pixel shaders that end whatever their count says: metal_runtime_diag_loops.inl
#include "metal_runtime_diag_loops.inl"

// Texture write history (diagnostic a game profile turns on): metal_runtime_diag_texhist.inl
#include "metal_runtime_diag_texhist.inl"

// Vulkan format helpers, render target views, barriers: metal_runtime_core_formats_barriers.inl
#include "metal_runtime_core_formats_barriers.inl"

// Driver self-test, bindless infrastructure and the args ring: metal_runtime_core_bindless.inl
#include "metal_runtime_core_bindless.inl"

// Heap memory made ahead of the game's next heap (a switch): metal_runtime_mem_heap_reserve.inl
#include "metal_runtime_mem_heap_reserve.inl"

// MTLHeap placement and the texture memory pool: metal_runtime_mem_heaps.inl
#include "metal_runtime_mem_heaps.inl"

// The program's own memory as GPU memory: metal_runtime_shared_memory.inl
#include "metal_runtime_shared_memory.inl"

// Large buffers that are ordinary memory for the game's CPU: metal_runtime_buffer_mirrors.inl
#include "metal_runtime_buffer_mirrors.inl"

// Resource lifetime, MTLDevice / MTLBuffer / MTLTexture: metal_runtime_mem_resources.inl
#include "metal_runtime_mem_resources.inl"

// MTLLibrary and MTLFunction, shader diagnostics: metal_runtime_shader_library.inl
#include "metal_runtime_shader_library.inl"

// Vertex input and render pipeline descriptors: metal_runtime_shader_pipeline_desc.inl
#include "metal_runtime_shader_pipeline_desc.inl"

// PSO library: recording of pipeline states and the warm-up that rebuilds them: metal_runtime_pso_library.inl
#include "metal_runtime_pso_library.inl"

// CAMetalLayer, the Android surface and the game's frame generation state: metal_runtime_present_layer.inl
#include "metal_runtime_present_layer.inl"

// Present path: FSR 1 / SGSR 1 upscaler, drawable composite, frame generation: metal_runtime_present.inl
#include "metal_runtime_present.inl"

// Swapchain textures, frame pacing and -nextDrawable: metal_runtime_present_drawable.inl
#include "metal_runtime_present_drawable.inl"

// GPU completion tracking: metal_runtime_submit_completion.inl
#include "metal_runtime_submit_completion.inl"

// What Metal draws into an IOSurface, for OpenGL: metal_runtime_surface_picture.inl
#include "metal_runtime_surface_picture.inl"

// Vulkan call accounting and the frame pacing log: metal_runtime_diag_perf_log.inl
#include "metal_runtime_diag_perf_log.inl"

// Command pools, the init batch and retired command buffers: metal_runtime_submit_cmd_pools.inl
#include "metal_runtime_submit_cmd_pools.inl"

// MTLCommandQueue -> MTLCommandBuffer, pipeline state variants: metal_runtime_rec_cmd_buffer.inl
#include "metal_runtime_rec_cmd_buffer.inl"

// Frame probe (per-frame CPU / GPU pacing diagnostics): metal_runtime_frame_probe.inl
#include "metal_runtime_frame_probe.inl"

// What chosen draws are fed, kept for the last frames (machlator_draw_inputs): metal_runtime_diag_draw_inputs.inl
#include "metal_runtime_diag_draw_inputs.inl"

// Scheduled shader-input watch a game profile sets up (DIAGWATCH lines): metal_runtime_diag_watch.inl
#include "metal_runtime_diag_watch.inl"

// Interface audit (UIAUDIT lines; only with the marker machlator_ui_audit): metal_runtime_diag_ui_audit.inl
#include "metal_runtime_diag_ui_audit.inl"

// Vertex work of a pass beside the fragment work of the one before (Mali): metal_runtime_rec_pass_overlap.inl
#include "metal_runtime_rec_pass_overlap.inl"

// An encoder that goes on with the render pass of the one before it (a test switch): metal_runtime_rec_pass_join.inl
#include "metal_runtime_rec_pass_join.inl"

// A pass that draws the scene and the interface, ended between the two for the frame generation:
// metal_runtime_rec_scene_split.inl
#include "metal_runtime_rec_scene_split.inl"

// Mesh pipelines without VK_EXT_mesh_shader, as compute work in front of the pass: metal_runtime_mesh_fallback.inl
#include "metal_runtime_mesh_fallback.inl"

// Render passes and the render command encoder: metal_runtime_rec_render_encoder.inl
#include "metal_runtime_rec_render_encoder.inl"

// Occlusion results the draws write themselves (a switch): metal_runtime_rec_vis_mark.inl
#include "metal_runtime_rec_vis_mark.inl"

// Skinning, LRZ stencil and compute threadgroup statistics: metal_runtime_diag_draw_stats.inl
#include "metal_runtime_diag_draw_stats.inl"

// Draws put off to the end of their render pass: metal_runtime_rec_postponed.inl
#include "metal_runtime_rec_postponed.inl"

// Runs of small draws recorded as one (a switch): metal_runtime_rec_draw_merge.inl
#include "metal_runtime_rec_draw_merge.inl"

// Draws, end of encoding, the compute encoder and dispatches: metal_runtime_rec_draw_dispatch.inl
#include "metal_runtime_rec_draw_dispatch.inl"

// Present brightness probe (performance diagnostics): metal_runtime_flash_probe.inl
#include "metal_runtime_flash_probe.inl"

// The graphics chip's clock on phones that let no app read it: metal_runtime_gpu_clock.inl
#include "metal_runtime_gpu_clock.inl"

// presentDrawable:, commit and present pacing: metal_runtime_submit_commit.inl
#include "metal_runtime_recorder.inl"
#include "metal_runtime_submit_commit.inl"

// MTLEvent and the submission order it asks for: metal_runtime_submit_event_order.inl
#include "metal_runtime_submit_event_order.inl"

// Compute work of a second MTLCommandQueue in front of a frame that is not begun: metal_runtime_submit_queue_ahead.inl
#include "metal_runtime_submit_queue_ahead.inl"

// Surface, swapchain and present of a game that calls Vulkan itself: metal_runtime_vk_direct.inl
#include "metal_runtime_vk_direct.inl"

}  // namespace

PFN_vkVoidFunction vk_direct_function(std::string_view name) { return vk_direct::function(name); }
bool vk_direct_shared_image(VkSwapchainKHR sc, uint32_t index, vk::VkContext::SharedImage& out) {
    return vk_direct::shared_image_of(sc, index, out);
}
void note_direct_pipelines(uint32_t n, int64_t ns) {
    g_pipelines_created.fetch_add(n, std::memory_order_relaxed);
    (ns < kHudCachedNs * n ? g_hud_done_cached : g_hud_done_compiled).fetch_add(n, std::memory_order_relaxed);
    maybe_save_pipeline_cache();
}
bool note_direct_pipeline(const std::string& name) { return !vk_direct::list_as_built(name); }
bool direct_pipeline_noted(const std::string& name) { return vk_direct::is_listed(name); }
std::string mtl_device_name() { return device_name_text(dev_supports_raytracing(nullptr, nullptr)); }

void set_away_wait(AwayWait how) {
    {
        std::lock_guard lock(g_surface_mtx);  // a request between its look at this and its wait would miss the news
        if (g_away_wait.exchange(how, std::memory_order_relaxed) == how) return;
    }
    g_surface_cv.notify_all();
    MLR_LOGI(kTag, "Without a surface a drawable request waits %s",
             how == AwayWait::kUntilBack ? "until the screen is back: the game stands still"
             : how == AwayWait::kShort   ? "50 ms: the game is ending"
                                         : "up to 1 s");
}

void surface_lost() {
    ANativeWindow* stale = nullptr;
    {
        std::lock_guard lock(g_surface_mtx);
        g_surface_epoch.fetch_add(1, std::memory_order_release);
        // A surface handed over but not yet swapped in is the one being destroyed (a quick round trip).
        stale = g_pending_window;
        g_pending_window = nullptr;
        g_surface_lost.store(true, std::memory_order_release);
    }
#ifdef __ANDROID__
    if (stale) ANativeWindow_release(stale);
#endif
    int64_t expected = 0;
    g_away_since_ns.compare_exchange_strong(expected, mono_now_ns(), std::memory_order_relaxed);
    MLR_LOGI(kTag, "Android surface destroyed: presenting paused%s", stale ? " (a surface not yet swapped in dropped)" : "");
    // Android: once surfaceDestroyed returns, no thread may touch the surface. Until 0.1.229 the swapchain stayed
    // until the game's next drawable request (docs/runtime-audit.md V1).
    std::lock_guard rel(g_surface_release_mtx);
    if (g_surface_closing || !g_vk || g_vk->device() == VK_NULL_HANDLE) return;
    const int64_t t0 = mono_now_ns();
    // Up to 100 ms for a frame the game is drawing straight into a swapchain image to be committed (g_swap_direct_open:
    // no wait at all on the usual phone, whose drawables are composited).
    const bool released = release_lost_swapchain(100'000'000);
    MLR_LOGI(kTag, "Surface lost (app in background): swapchain %s before surfaceDestroyed returned (%.1f ms on the "
             "activity's thread), nothing is presented until there is a new one",
             released ? "released" : "already gone", static_cast<double>(mono_now_ns() - t0) / 1e6);
}

void set_present_unlocked(bool on) {
    const bool prev = g_present_unlocked.exchange(on, std::memory_order_relaxed);
    if (prev == on) return;
    g_present_mode_dirty.store(true, std::memory_order_release);
    MLR_LOGI(kTag, "Refresh-rate cap: %s (applied at the next drawable)",
             on ? "UNLOCKED - presents do not wait for the display's refresh (MAILBOX)" : "on (FIFO, vsync)");
}

bool present_unlocked_requested() { return g_present_unlocked.load(std::memory_order_relaxed); }

void add_present_observer(void (*fn)(uint64_t frame)) {
    for (std::atomic<void (*)(uint64_t)>& slot : g_present_observers) {
        void (*expected)(uint64_t) = nullptr;
        if (slot.compare_exchange_strong(expected, fn, std::memory_order_acq_rel)) return;
    }
    MLR_LOGE(kTag, "add_present_observer: every place is taken, the new one is not called");
}

void set_screen_fill(int fill) {
    const ScreenFill f = fill == 1 ? ScreenFill::Crop : fill == 2 ? ScreenFill::Stretch : ScreenFill::Fit;
    if (g_screen_fill.exchange(f, std::memory_order_relaxed) == f) return;
    MLR_LOGI(kTag, "Picture on the screen: %s", screen_fill_name(f));
}

bool start_recording(const RecordOptions& options) {
    if (!g_vk) return false;
    {
        std::lock_guard lk(recorder::g_mtx);
        if (recorder::g_state.phase != RecordingState::kIdle) return false;
        recorder::g_state.phase = RecordingState::kStarting;
        recorder::g_state.path = options.path;
        recorder::g_state.error.clear();
        recorder::g_state.bytes = 0;
        recorder::g_state.microphone = false;
        recorder::g_stop = false;
    }
    std::thread(recorder::thread_main, options).detach();
    return true;
}

void stop_recording(int wait_ms) {
    std::unique_lock lk(recorder::g_mtx);
    if (recorder::g_state.phase == RecordingState::kIdle) return;
    recorder::g_stop = true;
    recorder::g_cv.notify_all();
    if (wait_ms > 0) {
        recorder::g_cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                                [] { return recorder::g_state.phase == RecordingState::kIdle; });
    }
}

bool set_recording_hud(const uint8_t* pixels, uint32_t row, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    return g_vk && recorder::set_hud(pixels, row, x, y, w, h);
}

RecordingState recording_state() {
    std::lock_guard lk(recorder::g_mtx);
    RecordingState s = recorder::g_state;
    if (s.phase == RecordingState::kRecording) s.seconds = (mono_now_ns() - recorder::g_began_ns.load()) / 1'000'000'000;
    s.frames = recorder::g_frames.load(std::memory_order_relaxed);
    s.missed = recorder::g_missed.load(std::memory_order_relaxed);
    return s;
}

void set_present_upscaler(uint32_t mode, float sharpness) {
    if (mode > 2) {
        MLR_LOGW(kTag, "set_present_upscaler: unknown mode %u: bilinear", mode);
        mode = 0;
    }
    sharpness = std::clamp(sharpness, 0.0f, 1.0f);
    const uint32_t prev = present_up::g_mode.exchange(mode, std::memory_order_relaxed);
    const float prev_sharp = present_up::g_sharp.exchange(sharpness, std::memory_order_relaxed);
    if (prev != mode || prev_sharp != sharpness) {
        static const char* const kNames[] = {"bilinear", "AMD FSR 1 (EASU + RCAS)", "Qualcomm SGSR 1"};
        MLR_LOGI(kTag, "Present upscaler: %s, sharpness %.0f%% (runs while the game's frame is smaller than the "
                 "swapchain)", kNames[mode], static_cast<double>(sharpness) * 100.0);
    }
}

PictureState picture_state() {
    const uint64_t frame = present_up::g_shown_frame.load(std::memory_order_relaxed);
    const uint64_t screen = present_up::g_shown_screen.load(std::memory_order_relaxed);
    const mvk::late::Size scene = mvk::late::scene();
    return {present_up::g_shown_by.load(std::memory_order_relaxed), static_cast<uint32_t>(frame >> 32),
            static_cast<uint32_t>(frame), static_cast<uint32_t>(screen >> 32), static_cast<uint32_t>(screen), scene.width,
            scene.height};
}

void surface_resized(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return;
    g_surface_resized.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_release);
    MLR_LOGI(kTag, "Android surface resized to %ux%u: swapchain will be rebuilt at the next drawable", width, height);
}

void surface_available(ANativeWindow* window) {
    if (!window) return;
    ANativeWindow* stale = nullptr;
    {
        std::lock_guard lock(g_surface_mtx);
        stale = g_pending_window;
        g_pending_window = window;
    }
    g_surface_cv.notify_all();  // a drawable request waiting for it (wait_for_surface)
#ifdef __ANDROID__
    if (stale) ANativeWindow_release(stale);
#endif
    MLR_LOGI(kTag, "Android surface recreated: swapchain will be rebuilt at the next drawable");
}

SurfacePicture::~SurfacePicture() {
    if (image.image == VK_NULL_HANDLE) return;
    wait_for_submission(newest.load(std::memory_order_acquire), 2'000'000'000);
    g_vk->destroy_image(image);
    if (memory.fd >= 0) ::close(memory.fd);
}

std::shared_ptr<SurfacePicture> surface_picture(void* surface, uint64_t plane, bool dma_buf) {
    if (!g_vk) return nullptr;
    std::lock_guard lock(surface_pictures::g_mtx);
    std::shared_ptr<void>* const place = frameworks::io_surface_picture(surface, plane);
    if (!place) return nullptr;
    if (!*place) {
        *place = std::make_shared<SurfacePicture>(dma_buf);
        surface_pictures::g_asked.fetch_add(1, std::memory_order_relaxed);
    }
    return std::static_pointer_cast<SurfacePicture>(*place);
}

bool wait_for_submission(uint64_t seq, int64_t max_ns) {
    if (g_completed_seq.load(std::memory_order_acquire) >= seq) return true;
    return max_ns > 0 && host_read_wait_gpu(seq, max_ns);
}

void report_pipelines_in_flight(int crash_tid, const char* dump_dir, void (*emit)(const char*)) {
    char line[640];
    note_link_crashed(crash_tid, emit);
    note_shader_crashed(crash_tid, emit);
    for (auto& s : g_inflight) {
        const int32_t tid = s.tid.load(std::memory_order_acquire);
        if (tid == 0) continue;
        const bool mine = tid == crash_tid;
        std::snprintf(line, sizeof(line), "  PIPELINE IN FLIGHT tid=%d%s: %s\n", tid,
                      mine ? " (crashing thread)" : "", s.desc);
        emit(line);
        // Every thread's pipeline is dumped, not only the crashing one: when several threads are inside the
        // driver's compiler at once, the fault may come from the combination rather than from one shader.
        (void)mine;
        if (!dump_dir || !dump_dir[0]) continue;
        // <tag>.spv = what the driver was compiling; <tag>.air.bc = its source (tests/test_shaders/air_corpus).
        for (int i = 0; i < 2; ++i) {
            if (!s.spv_tag[i][0]) continue;
            if (s.spv_file[i][0] || s.air_file[i][0]) {
                // Not held in memory any more: the files below have them (the .spv cache entry starts with a 40-byte
                // header and the fallback reason; fn_*.bin is the PSO-library record of the AIR function).
                std::snprintf(line, sizeof(line), "  PIPELINE IN FLIGHT: %s SPIR-V in %s | AIR in %s\n", s.spv_tag[i],
                              s.spv_file[i][0] ? s.spv_file[i] : "(memory, dumped below)",
                              s.air_file[i][0] ? s.air_file[i] : "(memory, dumped below)");
                emit(line);
                // Those files are in the app's private folder, which nothing outside the app can read on a
                // non-debuggable build (Palworld 0.1.69 log 184638: the driver's crash could only be traced through
                // the game's own metallib). Copied next to the log, as they are (header included).
                const char* const src_files[2] = {s.spv_file[i], s.air_file[i]};
                const char* const dst_suffix[2] = {".cache.spv", ".fn.bin"};
                for (int k = 0; k < 2; ++k) {
                    if (!src_files[k][0]) continue;
                    const int in = ::open(src_files[k], O_RDONLY | O_CLOEXEC);
                    if (in < 0) continue;
                    char path[512];
                    ::mkdir(dump_dir, 0775);
                    std::snprintf(path, sizeof(path), "%s/crash_%s%s", dump_dir, s.spv_tag[i], dst_suffix[k]);
                    const int out = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                    size_t copied = 0;
                    if (out >= 0) {
                        char buf[4096];
                        for (;;) {
                            const ssize_t n = ::read(in, buf, sizeof(buf));
                            if (n <= 0) break;
                            if (::write(out, buf, static_cast<size_t>(n)) != n) break;
                            copied += static_cast<size_t>(n);
                        }
                        ::close(out);
                    }
                    ::close(in);
                    std::snprintf(line, sizeof(line), "  PIPELINE IN FLIGHT: copied %zu bytes -> %s\n", copied, path);
                    emit(line);
                }
            }
            const struct {
                const char* suffix;
                const void* data;
                size_t bytes;
                const char* what;
            } files[2] = {{".spv", s.spv[i], s.spv_words[i] * 4, "SPIR-V"}, {".air.bc", s.air[i], s.air_bytes[i], "AIR"}};
            for (const auto& fdesc : files) {
                if (!fdesc.data || fdesc.bytes == 0) continue;
                char path[512];
                ::mkdir(dump_dir, 0775);  // created lazily elsewhere; a crash in the PSO warm-up comes before that
                std::snprintf(path, sizeof(path), "%s/crash_%s%s", dump_dir, s.spv_tag[i], fdesc.suffix);
                const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                if (fd < 0) continue;
                const auto* p = static_cast<const char*>(fdesc.data);
                size_t left = fdesc.bytes;
                while (left > 0) {
                    const ssize_t n = ::write(fd, p, left);
                    if (n <= 0) break;
                    p += n;
                    left -= static_cast<size_t>(n);
                }
                ::close(fd);
                std::snprintf(line, sizeof(line), "  PIPELINE IN FLIGHT: %s %zu bytes -> %s%s\n", fdesc.what,
                              fdesc.bytes, path, left ? " [short write]" : "");
                emit(line);
            }
        }
    }
}

void on_memory_trim(int level) {
    // TRIM_MEMORY_RUNNING_LOW (10) and worse while the game runs, or any level once it is in the background: malloc's
    // free memory too (rate-limited inside).
    if (level >= 10) purge_malloc_heap(level >= 15 ? "onTrimMemory, running critical" : "onTrimMemory", -1);
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) {
        MLR_LOGI(kTag, "onTrimMemory(%d): no GPU device yet, nothing to trim", level);
        return;
    }
    const vk::VkContext::MemoryStats ms = g_vk->memory_stats();
    g_vk->trim_memory();  // wakes the allocator's thread: it frees every empty block and the queued dedicated memory
    heap_reserve::trim();
    MLR_LOGI(kTag, "onTrimMemory(%d): GPU memory %llu MiB, of it %llu MiB free inside GPU allocator blocks: %s", level,
             static_cast<unsigned long long>(ms.device_total() >> 20),
             static_cast<unsigned long long>((ms.pool_blocks > ms.pool_used ? ms.pool_blocks - ms.pool_used : 0) >> 20),
             g_vk->suballocation_enabled()
                 ? "empty blocks freed on the allocator's thread (\"freed\" in the next GPU allocator line)"
                 : "GPU allocator off (legacy allocation), nothing to give back");
}

void on_app_background() {
    stop_recording(0);  // a process in the background may be ended at any moment: the file is completed now
    save_pipeline_cache_now(/*force=*/true, /*wait=*/false);
}

bool request_frame_probe(const std::string& label, const std::string& log_dir) {
    return frame_probe::request_on_demand(label, log_dir);
}
void plan_frame_probes(std::initializer_list<uint64_t> frames) {
    size_t i = 0;
    for (uint64_t f : frames) {
        if (i < frame_probe::g_planned.size()) frame_probe::g_planned[i++].store(f, std::memory_order_relaxed);
    }
}

void shutdown_flush() {
    stop_recording(5000);
    {
        // The runner's Vulkan context goes away after this: surface_lost() must not reach it (and one that is
        // releasing the swapchain right now finishes first).
        std::lock_guard rel(g_surface_release_mtx);
        g_surface_closing = true;
    }
    MLR_LOGI(kTag, "Shutdown requested: saving the pipeline cache and flushing the log");
    pso_pool_stop();  // no pool thread may be inside the driver once the device goes
    mvk::late::stop(std::chrono::seconds(5));
    bg_stop();        // nor a background pipeline compile (metal_runtime_pso_gpl.inl)
    particles::stop();
    save_pipeline_cache_now(/*force=*/true, /*wait=*/true);
    flush_log();
    const int fd = get_log_file_fd();
    if (fd >= 0) ::fsync(fd);
}

void get_perf_stats(MetalPerfStats& out) {
    out.total_frames = g_present_count.load(std::memory_order_relaxed);
    out.total_draws = g_total_draw_count.load(std::memory_order_relaxed);
    out.fps_x10 = g_fps_x10.load(std::memory_order_relaxed);
    out.draws_per_sec = g_draws_per_sec.load(std::memory_order_relaxed);
    out.last_present_ns = g_last_present_ns.load(std::memory_order_relaxed);
    out.surface_lost = g_surface_lost.load(std::memory_order_relaxed);
    if (out.surface_lost) {
        std::lock_guard lock(g_surface_mtx);
        out.surface_back = g_pending_window != nullptr;
    }
    out.compiling_pipeline = g_pipeline_compile_depth.load(std::memory_order_relaxed) > 0;
    out.gpu_busy_ns = g_gpu_busy_ns_total.load(std::memory_order_relaxed);
    out.gpu_queue_busy_ns = g_stat_gpu_busy_ns.load(std::memory_order_relaxed);
    out.generated_frames = framegen::stats().generated;
    out.gpu_fault_stubs = gpu_fault_stub_count();
}

void note_opengl_gpu_time(uint64_t ns, bool waited_for) {
    g_gpu_busy_ns_total.fetch_add(ns, std::memory_order_relaxed);
    if (!waited_for) g_stat_gpu_busy_ns.fetch_add(ns, std::memory_order_relaxed);
}

uint32_t measured_gpu_clock_mhz() { return gpu_clock::for_hud(); }

uint32_t pipelines_left_by_start() { return g_hud_q_later.load(std::memory_order_relaxed); }

void get_pipeline_hud_stats(PipelineHudStats& out) {
    constexpr auto r = std::memory_order_relaxed;
    out.building_gfx = std::max(0, g_hud_building_gfx.load(r));
    out.building_cs = std::max(0, g_hud_building_cs.load(r));
    const auto& pool = g_pso_pool.stats;
    const uint32_t pool_wanted = pool.wanted.load(r), pool_queued = pool.queued.load(r);
    out.queue_urgent = pool_wanted;
    out.queue_background = g_hud_q_background.load(r) + (pool_queued > pool_wanted ? pool_queued - pool_wanted : 0);
    out.done_cached = g_hud_done_cached.load(r);
    out.done_compiled = g_hud_done_compiled.load(r);
    uint64_t hits = 0, stores = 0;
    get_shader_disk_cache_stats(hits, stores);
    out.translated = stores;
    out.waits = pool.waits.load(r) + g_cs_dispatch_compiles.load(r);
    out.wait_ns = pool.wait_ns.load(r) + g_cs_dispatch_compile_ns.load(r);
    out.skips = g_gfx_skipped_draws.load(r);
    if (mvk::late::on()) {  // a game that calls Vulkan itself
        const mvk::late::Stats s = mvk::late::stats();
        out.building_gfx += static_cast<int32_t>(s.running);
        out.queue_urgent += s.wanted;
        out.queue_background += s.queued - std::min(s.queued, s.wanted);
        out.waits += s.waits;
        out.wait_ns += s.wait_ns;
        out.skips += s.draws_left_out;
    }
    // The name slot the writer flipped to last; a copy torn by a writer in the same instant is retried once.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const uint64_t gen = g_hud_last_gen.load(std::memory_order_acquire);
        const uint32_t slot = g_hud_last_slot.load(std::memory_order_acquire) & 1;
        std::memcpy(out.last_name, g_hud_last_name[slot], sizeof(out.last_name));
        out.last_name[sizeof(out.last_name) - 1] = 0;
        out.last_ms_x10 = g_hud_last_ms_x10.load(r);
        if (g_hud_last_gen.load(std::memory_order_acquire) == gen) break;
    }
}

namespace bcn {
void set_force(bool on);  // metal_runtime_bcn.inl
}

void set_debug_options(const MetalDebugOptions& opts) {
    bcn::set_force(opts.bc_decode_force);
    {
        std::lock_guard lock(g_dump_mtx);
        g_debug_opts = opts;
        g_bc_forensic = opts.gpu_breadcrumbs;
        g_perf_diag = opts.perf_diagnostics;
        g_dump_dir_ready = false;
        g_dump_dir_failed = false;
        set_shader_dump_dir(opts.dump_dir);
    }
    fg_eco::g_on.store(opts.mtlfx_fg_eco, std::memory_order_relaxed);
    heapmem::g_on.store(opts.heap_placement, std::memory_order_relaxed);
    heapmem::g_alias.store(opts.heap_placement && opts.heap_aliasing, std::memory_order_relaxed);
    heapmem::g_small_chunks.store(opts.heap_placement && opts.heap_small_blocks, std::memory_order_relaxed);
    texmem::g_on.store(opts.texture_pool, std::memory_order_relaxed);
    heapmem::g_tex_place.store(opts.placement_heap_textures, std::memory_order_relaxed);
    if (opts.placement_heap_textures) {
        MLR_LOGI(kTag, "Placement heap textures: in the heap's memory at the game's offsets, uncompressed (the game's "
                 "memory profile, or the Debug switch \"Textures in the game's heap memory\")");
    }
    g_linear_alias.store(opts.linear_alias, std::memory_order_relaxed);
    g_force_shader_quirks.store(opts.force_shader_quirks, std::memory_order_relaxed);
    set_translator_ab(opts.translator_ab | (msaa_on() ? 0u : kTranslatorAbSingleSample));
    MLR_LOGI(kTag, "Translator A/B (machlator_translator_ab): D3D-semantic varyings %s, [[sample_mask]] input %s, "
             "clearUavInt %s, unguarded address offsets %s, dynamic root loads %s, texture-buffer entries %s%s",
             (opts.translator_ab & kTranslatorAbLegacyVaryings) ? "LEGACY (per-stage fallback Locations)"
                                                                : "fixed Locations 20..29",
             (opts.translator_ab & kTranslatorAbLegacySampleMaskIn) ? "LEGACY (reads 0)" : "BuiltIn SampleMask",
             (opts.translator_ab & kTranslatorAbNoClearUav) ? "LEGACY (not synthesized)" : "synthesized",
             (opts.translator_ab & kTranslatorAbLegacyAddr64)
                 ? "LEGACY (OpUConvert + 64-bit multiply)"
                 : "32-bit, widened by join where the u64 split self-test fails",
             (opts.translator_ab & kTranslatorAbLegacyRootLoad) ? "LEGACY (one pointer per word)"
                                                                 : "chained off the first word (vectorizable)",
             (opts.translator_ab & kTranslatorAbLegacyTexBufEntry) ? "LEGACY (three guarded loads)"
                                                                    : "one unguarded 16-byte load",
             (opts.translator_ab & kTranslatorAbCacheBits) ? " -- shader cache variant _a<mask>, shaders are translated anew"
                                                           : "");
    if (opts.translator_ab & kTranslatorAbRowLoads) {
        MLR_LOGW(kTag, "Shaders read vectors at computed addresses whole, not word by word (MACHLATOR_ROW_LOADS=1)");
    }
    if (opts.translator_ab & kTranslatorAbOwnChecks) {
        MLR_LOGW(kTag, "Shaders check every field of a buffer's element by itself, as they are written (MACHLATOR_FIELD_CHECKS=0)");
    }
    if (opts.translator_ab & kTranslatorAbJoinedRuns) {
        MLR_LOGW(kTag, "Vertex shaders check a run of up to %u neighbouring words of a buffer once, not each word "
                 "(MACHLATOR_JOINED_READS=1)%s", kJoinedRunWords,
                 (opts.translator_ab & kTranslatorAbOwnChecks) ? "; without effect while MACHLATOR_FIELD_CHECKS=0" : "");
    }
    if (opts.translator_ab & kTranslatorAbCheckedAccess) {
        MLR_LOGW(kTag, "Shaders keep the shader converter's checked reads where they are written, and its checked writes and "
                 "float fields in their dearer forms, as before 2026-12-25 (MACHLATOR_CHECKED_ACCESS=0)");
    }
    if (opts.translator_ab & kTranslatorAbGridConstant) {
        MLR_LOGW(kTag, "Kernels: a dispatch without a grid takes a pipeline of its own, in which no thread asks whether it lies "
                 "outside one; nothing builds that pipeline ahead of the first dispatch (MACHLATOR_GRID_CONSTANT=1)");
    }
    if (opts.translator_ab & kTranslatorAbEndSwapWrites) {
        MLR_LOGW(kTag, "Helper pixels: a fragment function that writes an image and has three reads or more gets one swap at "
                 "its end and one in each write, not one behind each read (MACHLATOR_HELPER_END_SWAP=1); only where helper pixels "
                 "are kept through reads (Turnip on Adreno 8xx)");
    }
    sync_test::g_sites.store(opts.sync_test_sites, std::memory_order_relaxed);
    sync_test::g_serial.store(opts.sync_test_serial, std::memory_order_relaxed);
    g_args_delay_frames.store(opts.args_ring_delay, std::memory_order_relaxed);
    if (g_draw_bounds_check.exchange(opts.draw_bounds_check, std::memory_order_relaxed) != opts.draw_bounds_check) {
        MLR_LOGW(kTag, "Draw bounds check: %s", opts.draw_bounds_check ? "ON (every draw's vertex, index and indirect "
                 "reads are checked against the buffer sizes; \"DRAW BOUNDS\" lines)" : "off");
    }
    g_slot_quarantine_frames.store(opts.slot_quarantine, std::memory_order_relaxed);
    if (g_uncached_buffers.exchange(opts.uncached_buffers, std::memory_order_relaxed) != opts.uncached_buffers) {
        MLR_LOGW(kTag, "Debug (launcher): Shared / Managed buffers in %s memory from now on",
                 opts.uncached_buffers ? "UNCACHED (write-combined)" : "cached, IO-coherent");
    }
    if (opts.slot_quarantine) {
        MLR_LOGW(kTag, "Texture slot quarantine: a freed bindless slot is reused only %u presents later (diagnostic)",
                 opts.slot_quarantine);
    }
    g_depth_clamp_allowed.store(opts.depth_clamp, std::memory_order_relaxed);
    {
        // Logged at start and whenever the value changes (set_debug_options may be called again).
        static std::atomic<int> s_logged{-1};
        const int mode = opts.legacy_recording_lock ? 1 : 0;
        g_legacy_recording_lock.store(opts.legacy_recording_lock, std::memory_order_relaxed);
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode) {
            MLR_LOGI(kTag, "Recording lock mode: %s (legacy_recording_lock=%d)",
                     mode ? "LEGACY - blit copies, uploads, mipmaps, command buffer and texture creation, buffer "
                            "zeroing, replaceRegion, every commit (with the reaping) and the present's semaphore retire "
                            "take the lock exclusively, as in 0.1.222"
                          : "shared commits - blits, uploads, mipmaps and commits without a present record in recording "
                            "mode; command buffer / texture creation, buffer zeroing and the reaping take no recording "
                            "lock (own locks: g_submit_mtx, g_init_mtx, g_cmd_book_mtx); exclusive: presenting / "
                            "swapchain commits, presentDrawable:, the swapchain, the frame probe",
                     mode);
        }
    }
    {
        // docs/runtime-audit.md R1 step 5: the implementation of the shared mode (fixed at the lock's first use).
        g_vk_cmd_mtx.set_legacy_rwlock(opts.legacy_rwlock);
        static std::atomic<int> s_logged{-1};
        const int mode = g_vk_cmd_mtx.legacy_rwlock() ? 1 : 0;
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode) {
            MLR_LOGI(kTag, "Recording lock implementation: %s (legacy_rwlock=%d)",
                     mode ? "LEGACY - writer-preferring pthread rwlock, every shared acquisition an atomic on one "
                            "cache line shared by all recording threads, as up to 0.1.225"
                          : "per-thread readers - each thread counts its shared holds in its own cache line; an "
                            "exclusive locker raises the writer word and waits for the counts to drain",
                     mode);
        }
    }
    {
        // docs/runtime-audit.md R3-R6, R10: logged at start and whenever the value changes.
        static std::atomic<int> s_logged{-1};
        const int mode = opts.legacy_record_paths ? 1 : 0;
        g_legacy_record_paths.store(opts.legacy_record_paths, std::memory_order_relaxed);
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode) {
            MLR_LOGI(kTag, "Record paths mode: %s (legacy_record_paths=%d)",
                     mode ? "LEGACY - args ring allocations under g_bindless_mtx each, every dynamic state call per "
                            "draw, PSO / viewport / scissor and dispatch prologue under their own recording locks, "
                            "command pools freed, every fence polled, semaphores created per use, the global trace / "
                            "keep / compute variant maps, as in 0.1.224"
                          : "new - args ring blocks per command buffer, dynamic state diffed per field, PSO / viewport "
                            "/ scissor flushed under the draw's lock, one lock per dispatch, command pools reset and "
                            "reused, fences behind the completion thread not polled, semaphores recycled, per-command "
                            "buffer trace / keeps and per-pipeline compute variant slots",
                     mode);
        }
    }
    {
        static std::atomic<int> s_logged{-1};
        const int mode = opts.parallel_inline ? 1 : 0;
        g_parallel_inline.store(opts.parallel_inline, std::memory_order_relaxed);
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode && mode) {
            MLR_LOGW(kTag, "Parallel render encoders: sub-encoders draw straight into the pass's command buffer, no "
                     "secondary command buffers (launcher Debug switch; their occlusion queries write \"visible\")");
        }
    }
    if (opts.translator_ab & kTranslatorAbOcclusionFar) {
        MLR_LOGW(kTag, "GPU occlusion culling off (launcher Debug switch): in compute kernels every level sample of a "
                 "texture the shader names OcclusionTexture reads 3e38 (farthest), so every instance passes the "
                 "occlusion test; shaders are translated anew (cache variant _a64)");
    }
    {
        // docs/runtime-audit.md M2: logged at start and whenever the value changes.
        static std::atomic<int> s_logged{-1};
        const int mode = opts.legacy_private_mapped ? 1 : 0;
        g_legacy_private_mapped.store(opts.legacy_private_mapped, std::memory_order_relaxed);
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode) {
            MLR_LOGI(kTag, "Private MTLBuffers: %s (legacy_private_mapped=%d)",
                     mode ? "LEGACY - host-visible mapped memory, memset zeroing below 1 MiB, -contents returns the "
                            "mapping, as up to 0.1.226"
                          : "device-local without a host mapping, zeroed on the GPU, -contents returns nil (Metal); "
                            "runtime CPU readers map on demand",
                     mode);
        }
    }
    if (!opts.depth_clamp) {
        MLR_LOGW(kTag, "DEPTH CLAMP TEST (machlator_no_depth_clamp): setDepthClipMode:Clamp is ignored, geometry "
                 "outside the depth range is clipped as on Qualcomm's driver -- diagnostic, remove the file afterwards");
    }
    if (opts.sync_test_sites != 0 || opts.sync_test_serial) {
        MLR_LOGW(kTag, "SYNC TEST (machlator_sync_test): %s%s%s%s -- diagnostic for the idle black silhouettes; "
                 "remove the file afterwards",
                 opts.sync_test_sites != 0 ? "extra barrier at: " : "",
                 sync_test::sites_text(opts.sync_test_sites).c_str(),
                 opts.sync_test_sites != 0 && opts.sync_test_serial ? "; " : "",
                 opts.sync_test_serial ? "recording into command buffers serialized by one lock" : "");
    }
    MLR_LOGI(kTag,
             "Metal debug options: dump_dir='%s' dump_all_fallback_air=%d swap_fullscreen_debug_vs=%d "
             "perf_diagnostics=%d",
             opts.dump_dir.c_str(), opts.dump_all_fallback_air ? 1 : 0, opts.swap_fullscreen_debug_vs ? 1 : 0,
             opts.perf_diagnostics ? 1 : 0);
    g_gbuffer_null_fs = opts.gbuffer_null_fs;
    if (g_gbuffer_null_fs) {
        MLR_LOGW(kTag, "EXPERIMENT (machlator_gbuffer_null_fs): G-buffer pipelines (depth + >= 3 colors, the first "
                 "A2R10G10B10_UNORM) use a constant fragment shader that only sums its varyings; textures, discard and depth "
                 "export are gone, the picture is wrong. Compare \"GPU rt\" us/draw of the G-buffer with a run without "
                 "the marker. Remove the file afterwards.");
    }
    g_gbuffer_null_vs = opts.gbuffer_null_vs;
    if (g_gbuffer_null_vs) {
        MLR_LOGW(kTag, "EXPERIMENT (machlator_gbuffer_null_vs): the same G-buffer pipelines use a vertex shader that "
                 "puts every vertex outside the clip volume (no attribute reads, nothing rasterized) and a fragment "
                 "shader without inputs: the G-buffer draws keep only their fixed cost, the world is not drawn. "
                 "Compare \"GPU rt\" us/draw with the other runs. Remove the file afterwards.");
    }
    g_gbuffer_raster_discard = opts.gbuffer_raster_discard && !g_gbuffer_null_fs && !g_gbuffer_null_vs;
    if (g_gbuffer_raster_discard) {
        MLR_LOGW(kTag, "EXPERIMENT (machlator_gbuffer_raster_discard): the same G-buffer pipelines keep the game's "
                 "shaders but rasterize nothing (rasterizerDiscardEnable): the G-buffer draws keep the vertex work and "
                 "the fixed draw cost, the world is not drawn. Compare \"GPU rt\" us/draw with the other runs. Remove "
                 "the file afterwards.");
    }
    g_clear_new_cubes = opts.clear_new_cubes;
    g_clear_new_textures = opts.clear_new_textures;
    if (g_clear_new_textures) {
        MLR_LOGW(kTag, "DEBUG \"Zero new textures\": every new colour texture (not block-compressed) is cleared to zero "
                 "when created (\"Cleared new textures\" counts in the perf log)");
    }
    if (g_clear_new_cubes) {
        MLR_LOGW(kTag, "A/B (machlator_clear_new_cubes): new colour cube textures are cleared to zero when created");
    }
}

void add_diag_watch(DiagWatch w) { diag_watch::add(std::move(w)); }

void set_diag_schedule(const DiagSchedule& s) { diag_watch::schedule(s); }

void request_diag_window(const char* why) { diag_watch::request(why); }

void set_fps_limit(uint32_t fps) {
    if (fps != 0 && fps < 5) fps = 5;
    if (fps > 240) fps = 240;
    g_fps_limit.store(fps, std::memory_order_relaxed);  // logged where it is applied (pace_next_drawable)
}

void set_thermal_guard(bool on) {
    thermal_guard::g_on.store(on, std::memory_order_relaxed);
    MLR_LOGI(kTag, "Thermal guard: %s (30 fps from a 10 s thermal headroom forecast of %.2f, or of %.2f when it would reach %.2f "
             "in a minute; released at <= %.2f)", on ? "on" : "off", HeatHold::kAlways, HeatHold::kWatch, HeatHold::kSoon,
             HeatHold::kRelease);
}

bool thermal_guard_holds() { return thermal_guard::g_capped.load(std::memory_order_relaxed); }

void set_rt_gpu_family(bool on) {
    g_rt_gpu_family.store(on, std::memory_order_relaxed);
    MLR_LOGW(kTag, "Ray tracing GPU family: %s (supportsFamily: Apple8 / Apple9 answer yes while ray query is enabled; "
             "the game may take its ray tracing path and compile shaders for Apple9)", on ? "on" : "off");
}

void set_apple8_family(bool on) { g_apple8_family.store(on, std::memory_order_relaxed); }

void set_hdr_output(bool allowed, float sdr_white_nits, float max_nits) {
    if (!(sdr_white_nits > 1.0f)) sdr_white_nits = 203.0f;
    if (!(max_nits > sdr_white_nits)) max_nits = sdr_white_nits;
    g_hdr_sdr_white_nits.store(sdr_white_nits, std::memory_order_relaxed);
    g_hdr_max_nits.store(max_nits, std::memory_order_relaxed);
    g_hdr_allowed.store(allowed, std::memory_order_release);
    g_hdr_reeval.store(true, std::memory_order_release);  // a change while the game runs: the layer is looked at again
    MLR_LOGI(kTag, "HDR output: %s (a layer with wantsExtendedDynamicRangeContent + RGBA16Float gets an HDR10 "
             "swapchain; scRGB 1.0 = %.0f nits, clipped at %.0f nits)", allowed ? "allowed" : "not allowed",
             static_cast<double>(sdr_white_nits), static_cast<double>(max_nits));
}

bool hdr_output_on() { return g_vk && g_vk->hdr_output_active(); }

bool render_pipelines_no_wait() { return gfx_no_wait(); }
void set_render_pipelines_no_wait(bool on) {
    const bool was = g_gfx_no_wait.exchange(on, std::memory_order_relaxed);
    if (was != on || on) {
        MLR_LOGI(kTag, "Render pipelines: %s", on ? "built in the background; a draw of a scene pass is left out until its "
                 "pipeline is ready, the others are put off to the end of their pass" : "every draw waits for its pipeline");
    }
}

void set_pipelines_made_for_draws(bool on) { g_pso_for_draws.store(on, std::memory_order_relaxed); }

void set_low_latency(bool on) {
    if (on) {
        // Switched on while the game runs: the learned delay starts from zero again (frame_start_delay treats a
        // missing previous call as the first frame).
        std::lock_guard lk(low_latency::g_mtx);
        low_latency::g_last_ns = 0;
    }
    const bool prev = low_latency::g_on.exchange(on, std::memory_order_relaxed);
    if (prev != on) MLR_LOGI(kTag, "Low latency (no frame generation): %s", on ? "on" : "off");
}

void set_external_frame_gen_query(ExternalFrameGenQuery query) {
    external_fg::g_query.store(query, std::memory_order_release);
}

void share_game_memory(bool on) {
    on = on && g_vk && g_vk->placed_maps();
    if (on) {
        machlator::core::g_memory_moving_hook.store(&sharedmem::on_fault, std::memory_order_release);
        machlator::core::g_memory_unmap_hook.store(&sharedmem::before_unmap, std::memory_order_release);
        machlator::core::g_memory_protect_hook.store(&sharedmem::protect, std::memory_order_release);
        machlator::core::g_memory_keep_hook.store(&sharedmem::holds, std::memory_order_release);
        machlator::core::g_memory_twice_hook.store(&sharedmem::show_twice, std::memory_order_release);
        sharedmem::watch_joins();
        MLR_LOGI(kTag, "Shared memory: buffers made over the program's own memory give the GPU that memory itself");
    }
    sharedmem::g_on.store(on, std::memory_order_release);
}

void set_game_fg(uint32_t engine) {
    if (engine >= game_fg::kEngines) engine = game_fg::kEngineAuto;
    const uint32_t pe = game_fg::g_engine.exchange(engine, std::memory_order_relaxed);
    if (pe == engine) return;
    static const char* const kNames[game_fg::kEngines] = {"MetalFX (motion vectors, else camera)", "camera reprojection",
                                                          "motion vectors", "LSFG on the frame without the interface",
                                                          "FSR 3.1 (AMD: the game's vectors and optical flow)"};
    MLR_LOGI(kTag, "Game frame generation: generator %s -> %s (interpolation)", kNames[pe], kNames[engine]);
}


PipelineWarmupResult build_before_start(const std::vector<std::string>& shader_files, StartupBuild how, bool game_follows) {
    if (game_follows && only_drawn()) {
        how = StartupBuild::kLeast;
        MLR_LOGI(kTag, "Only what is drawn (MACHLATOR_ONLY_DRAWN=1): shaders and pipelines are compiled when a draw or a dispatch "
                 "asks for them; none ahead of that, none of earlier runs while the game runs");
        if (!gfx_no_wait()) {
            MLR_LOGW(kTag, "MACHLATOR_ONLY_DRAWN=1 does little while background compiling is switched off: every pipeline the "
                     "game makes is built during its call");
        }
    }
    if (game_follows) {  // the switches are set before there is a log
        static constexpr const char* kHow[]{"only what it would stand still for", "that and the effects",
                                            "that and the effects, the rest while the game runs", "all"};
        MLR_LOGI(kTag, "Render pipelines: %s | built before the start: %s", gfx_no_wait()
                 ? "built in the background while the game runs" : "the game waits for each (background compiling is switched off)",
                 kHow[static_cast<size_t>(how)]);
    }
    if (g_vk && g_vk->game_vulkan()) return vk_direct::build_before_start(how, game_follows);
    particles::open();
    return warm_up_pipelines_impl(shader_files, how, game_follows);
}
bool skip_startup_compiling() {
    int stage = 0;
    uint32_t done = 0, total = 0;
    get_startup_progress(stage, done, total);
    const bool shaders = stage == static_cast<int>(StartupStage::WarmupShaders), effects = stage == kStartupStageParticles;
    if (!shaders && !effects && stage != static_cast<int>(StartupStage::WarmupPipelines)) return false;
    if (g_skip_compiling.exchange(true)) return false;
    MLR_LOGI(kTag, "Compiling before the start skipped by the player at %u of %u %s: what is in work is finished first", done, total,
             shaders ? "shaders" : effects ? "effects" : "pipelines");
    return true;
}
uint32_t startup_seconds_left() { return particles::g_seconds_left.load(std::memory_order_relaxed); }

uint32_t pipelines_holding_frame() {
    return g_pso_pool.stats.waiting.load(std::memory_order_relaxed) +
           static_cast<uint32_t>(std::max(0, g_cs_game_waits.load(std::memory_order_relaxed)));
}

void start_shader_pretranslation(std::vector<std::string> files) {
    if (files.empty()) return;
    if (only_drawn()) {
        MLR_LOGI(kTag, "Shader pre-translation: off (MACHLATOR_ONLY_DRAWN=1), %zu file(s) left alone", files.size());
        return;
    }
    // A network game (runtime/vfs): pre-translation would fetch every shader cache file whole and keep it in the
    // phone's cache for the run; the shaders are translated as the game asks for them instead.
    if (vfs::active()) {
        MLR_LOGI(kTag, "Shader pre-translation: off for a game run from a PC (%zu file(s)); shaders are translated "
                 "when the game uses them", files.size());
        return;
    }
    std::thread([files = std::move(files)] {
        pthread_setname_np(pthread_self(), "mlr-pretrans");
        // Lowest priority, on the slowest cores: the game's own threads and the pipeline compiles always go first.
        darwin::apply_compile_thread_policy(CompileCores::kSlow, "mlr-pretrans", 19);
        uint64_t hits0 = 0, stores0 = 0;
        get_shader_disk_cache_stats(hits0, stores0);
        MLR_LOGI(kTag, "Shader pre-translation: started on %zu file(s) in the background", files.size());
        const PretranslateStats st = pretranslate_metallib_files(files, nullptr);
        if (st.files_done == 0 && st.files_skipped > 0) {
            MLR_LOGI(kTag, "Shader pre-translation: nothing to do (%u file(s) done in an earlier run for this cache "
                     "variant)", st.files_skipped);
            return;
        }
        MLR_LOGI(kTag, "Shader pre-translation done in %.1f s: %u file(s) (+%u done before), %llu metallibs, %llu "
                 "functions: %llu already cached, %llu translated now (%.1f MiB SPIR-V), %llu as stubs (fallback), %llu "
                 "failed, %llu ray tracing parts left to their kernels",
                 st.seconds, st.files_done, st.files_skipped, static_cast<unsigned long long>(st.libs),
                 static_cast<unsigned long long>(st.functions), static_cast<unsigned long long>(st.cached),
                 static_cast<unsigned long long>(st.translated), st.spirv_bytes / 1048576.0,
                 static_cast<unsigned long long>(st.fallbacks), static_cast<unsigned long long>(st.failed),
                 static_cast<unsigned long long>(st.other_stages));
    }).detach();
}

namespace {
std::atomic<int> g_startup_stage{0};
std::atomic<uint32_t> g_startup_done{0};
std::atomic<uint32_t> g_startup_total{0};
}  // namespace

void set_startup_stage(StartupStage stage, uint32_t done, uint32_t total) {
    g_startup_total.store(total, std::memory_order_relaxed);
    g_startup_done.store(done, std::memory_order_relaxed);
    g_startup_stage.store(static_cast<int>(stage), std::memory_order_relaxed);
}

void get_startup_progress(int& stage, uint32_t& done, uint32_t& total) {
    stage = g_startup_stage.load(std::memory_order_relaxed);
    done = g_startup_done.load(std::memory_order_relaxed);
    total = g_startup_total.load(std::memory_order_relaxed);
}

// MTLPixelFormat -> VkFormat table: metal_runtime_pixel_formats.inl
#include "metal_runtime_pixel_formats.inl"
// BC textures decoded on the GPU where the driver has no BC: metal_runtime_bcn.inl
#include "metal_runtime_bcn.inl"
// MetalFX temporal / spatial scaler: metal_runtime_mtlfx.inl
#include "metal_runtime_mtlfx.inl"

// Baldur's Gate 3: the temporal upscaler in place of FSR 1, the sun shadow mask: metal_runtime_bg3fx.inl
namespace {
#include "metal_runtime_bg3fx.inl"
}  // namespace

// Metal acceleration structures on VK_KHR_acceleration_structure: metal_runtime_raytracing.inl
#include "metal_runtime_raytracing.inl"

// Pipeline reflection (MTLArgument, MTLStructType, ...) from the functions' AIR: metal_runtime_reflection.inl
#include "metal_runtime_reflection.inl"

// MTLArgumentEncoder (argument buffers filled by the CPU): metal_runtime_arg_encoder.inl
#include "metal_runtime_arg_encoder.inl"

// Asynchronous compiles, argument descriptors, counters, CALayer properties: metal_runtime_device_extra.inl
#include "metal_runtime_device_extra.inl"

// Indirect command buffers (render commands written by shaders): metal_runtime_icb.inl
#include "metal_runtime_icb.inl"

// Mesh pipelines (object and mesh functions, drawMesh...): metal_runtime_mesh_desc.inl
#include "metal_runtime_mesh_desc.inl"

// MetalFX classes, storage self-test, pipeline cache per driver: metal_runtime_setup_support.inl
#include "metal_runtime_setup_support.inl"

// register_metal_framework: metal_runtime_setup_register.inl
#include "metal_runtime_setup_register.inl"

// The part of Metal 4 a program can draw with (off unless asked for): metal_runtime_mtl4.inl
#include "metal_runtime_mtl4.inl"
void offer_metal4(loader::SymbolResolver& resolver) { mtl4::turn_on(resolver); }
void offer_metal4_scaler() { mtl4::turn_on_scaler(); }
void offer_metal4_temporal_scaler() { mtl4::turn_on_temporal_scaler(); }
void keep_honest_nan() {
    g_debug_opts.translator_ab |= kTranslatorAbHonestNan;
    set_translator_ab(g_debug_opts.translator_ab | (msaa_on() ? 0u : kTranslatorAbSingleSample));
}
void compile_shaders_ahead(bool on) { g_shaders_ahead_on.store(on, std::memory_order_relaxed); }
void set_usual_thread_group(uint32_t x, uint32_t y, uint32_t z) { g_group_sizes.set_unsaid({x, y, z}); }
void set_library_stand_in(LibraryStandIn ask) { g_library_stand_in = ask; }

}  // namespace machlator::gfx::metal
