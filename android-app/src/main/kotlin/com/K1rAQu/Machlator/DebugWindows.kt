package com.K1rAQu.Machlator

import android.app.Activity
import android.os.Build
import android.view.View
import android.widget.LinearLayout
import android.widget.ScrollView
import java.io.File

/** The windows of the debug section: the runtime's switches and Turnip's flags. [onChanged]: a tick was made (and saved). */
class DebugWindows(private val activity: Activity, private val ui: UiKit, private val setup: GameSetup, private val onChanged: () -> Unit) {
    /** A runtime switch the debug variables window offers: the line it puts in the variables field, and what it does. */
    // Every variable a player is asked to set for a test belongs in this window, so that nobody types it by hand (owner,
    // 2026-12-19): a new MACHLATOR_* on/off variable of the runtime gets its line in runtimeSwitches() with the same change.
    // What the runtime does by itself is [onByDefault]: its box is ticked, and taking the tick out writes the line that
    // turns it off (owner, 2026-12-20: before, a tick turned such a thing off).
    private class RuntimeSwitch(val name: String, val value: String, val hint: String, val onByDefault: Boolean = false)

    /** The runtime takes this game for one converted from Windows: the pad has Windows' order by itself. */
    private val padAsOnWindows by lazy {
        val contents = File(setup.game.exePath).parentFile?.parentFile  // .app/Contents/MacOS/<program>
        RuntimeVars.windowsRewired(File(contents, "Resources/Data/Managed").list().orEmpty().toList())
    }

    /** Cronos with Turnip: its profile (runtime/profiles/cronos) sets the switches made with [forCronos] by itself. */
    private val cronosWithTurnip: Boolean get() = GameProfiles.isCronos(setup.game.bundleId) && setup.driver()?.isMesa == true

    private fun forCronos(name: String, value: String, hint: String, itself: Boolean = cronosWithTurnip, why: Int = R.string.switch_on_with_turnip) =
        if (itself) RuntimeSwitch(name, "0", str(why) + " " + hint, onByDefault = true) else RuntimeSwitch(name, value, hint)

    private fun runtimeSwitches(): List<Pair<String, List<RuntimeSwitch>>> = (if (!setup.game.intelOnly) emptyList() else listOf(
        str(R.string.intel_games) to listOf(RuntimeSwitch("MACHLATOR_X86_ORDER", "1", str(R.string.switch_x86_order)),
            RuntimeSwitch("MACHLATOR_X86_STORE", "0", str(R.string.switch_x86_store)),
            RuntimeSwitch("MACHLATOR_X86_TIER", "0", str(R.string.switch_x86_tier))),
    )) + listOf(
        str(R.string.shaders) to listOf(
            RuntimeSwitch("MACHLATOR_SHADER_AUDIT", "1", str(R.string.the_shader_translator_s_warnings_in)),
            RuntimeSwitch("MACHLATOR_ONLY_DRAWN", "1", str(R.string.switch_only_drawn)),
            RuntimeSwitch("MACHLATOR_BUILD_ALL_PIPELINES", "1", str(R.string.builds_every_pipeline_the_game_makes)),
            RuntimeSwitch("MACHLATOR_DRAW_TRAIL", "1", str(R.string.a_test_for_games_that_end)),
            GameProfiles.hangsWithLrz(setup.game.bundleId).let { itself ->
                RuntimeSwitch(RuntimeVars.TURNIP_NOLRZ, if (itself) "0" else "1", if (itself) str(R.string.on_by_default_for_this_game) else str(R.string.turns_off_turnip_s_lrz_an), onByDefault = itself)
            },
            GameProfiles.flickersWithPreamble(setup.game.bundleId, Build.SOC_MODEL).let { itself ->
                RuntimeSwitch(RuntimeVars.TURNIP_NOPREAMBLE, if (itself) "0" else "1", str(if (itself) R.string.switch_nopreamble_on else R.string.switch_nopreamble), onByDefault = itself)
            },
            if (cronosWithTurnip) RuntimeSwitch("MACHLATOR_TURNIP_HELPER_TEX", "1", str(R.string.switch_helper_tex_off))
            else RuntimeSwitch("MACHLATOR_TURNIP_HELPER_TEX", "0", str(R.string.on_by_default_turnip_adreno_8xx), onByDefault = true),
            RuntimeSwitch("MACHLATOR_TURNIP_LOOP_UBO", "1", str(R.string.a_speed_test_for_turnip_len)),
            RuntimeSwitch("MACHLATOR_OCCLUSION_QUERIES", "0", str(R.string.on_by_default_the_graphics_chip), onByDefault = true),
            RuntimeSwitch("MACHLATOR_TEXBUF_CHECK", "1", str(R.string.turnip_shaders_check_the_range_of)),
            RuntimeSwitch("MACHLATOR_SERIAL_COMPUTE", "1", str(R.string.the_game_s_compute_work_runs)),
            RuntimeSwitch("MACHLATOR_ROW_LOADS", "1", str(R.string.switch_row_loads)),
            RuntimeSwitch("MACHLATOR_JOINED_READS", "1", str(R.string.switch_joined_reads)),
            RuntimeSwitch("MACHLATOR_SUBMIT_THREAD", "1", str(R.string.switch_submit_thread)),
            RuntimeSwitch("MACHLATOR_GRID_CONSTANT", "1", str(R.string.switch_grid_constant)),
            RuntimeSwitch("MACHLATOR_HELPER_END_SWAP", "1", str(R.string.switch_helper_end_swap)),
            GameProfiles.isNintendo(java.io.File(setup.game.appDir)).let { itself ->
                RuntimeSwitch("MACHLATOR_HONEST_NAN", if (itself) "0" else "1", str(if (itself) R.string.switch_honest_nan_on else R.string.switch_honest_nan), onByDefault = itself)
            },
            forCronos("MACHLATOR_VOLUMES_DIRECT", "1", str(R.string.switch_volumes_direct), why = R.string.switch_on_with_turnip_830),
            RuntimeSwitch("MACHLATOR_ZONE_BLOCKS", "0", str(R.string.switch_zone_blocks)),
            RuntimeSwitch("MACHLATOR_KEEP_BLOCKS", "1", str(R.string.switch_keep_blocks)),
            RuntimeSwitch("MACHLATOR_SG_EMU", "1", str(R.string.switch_sg_emu)),
            RuntimeSwitch("MACHLATOR_ADDR_FLOOR", "1", str(R.string.switch_addr_floor)),
            RuntimeSwitch("MACHLATOR_JOIN_PASSES", "1", str(R.string.switch_join_passes)),
            forCronos("MACHLATOR_VIS_MARK", "1", str(R.string.switch_vis_mark)),
            forCronos("MACHLATOR_DRAW_MERGE", "1", str(R.string.switch_draw_merge)),
            RuntimeSwitch("MACHLATOR_PASS_OVERLAP", "1", str(R.string.switch_pass_overlap)),
            RuntimeSwitch("MACHLATOR_COMPRESS_MIPS", "1", str(R.string.switch_compress_mips)),
            RuntimeSwitch("MACHLATOR_MALI_CONST_HOIST", "0", str(R.string.switch_mali_const_hoist)),
            RuntimeSwitch("MACHLATOR_HOST_PROLOGUE", "0", str(R.string.switch_host_prologue), onByDefault = true),
            RuntimeSwitch("MACHLATOR_SG_FENCE_DROP", "1", str(R.string.switch_sg_fence_drop)))
            .plus(if (!GameProfiles.isCyberpunk(setup.game.bundleId)) emptyList() else listOf(
                RuntimeSwitch("MACHLATOR_PROBE_SKIP", "1", str(R.string.switch_probe_skip)),
                RuntimeSwitch("MACHLATOR_AO_TILE", "1", str(R.string.switch_ao_tile))))
            .plus(if (!GameProfiles.asksForApple8(setup.game.bundleId)) emptyList() else listOf(
                RuntimeSwitch("MACHLATOR_APPLE8", "1", str(R.string.switch_apple8))))
            .plus(if (!GameProfiles.isBaldursGate3(setup.game.bundleId)) emptyList() else listOf(
                RuntimeSwitch("MACHLATOR_BG3_SLICES", "0", str(R.string.switch_bg3_slices), onByDefault = true),
                RuntimeSwitch("MACHLATOR_BG3_PATCHES", "0", str(R.string.switch_bg3_patches), onByDefault = true)))
            .plus(if (!GameProfiles.isDeathStranding(setup.game.bundleId)) emptyList() else listOf(
                RuntimeSwitch("MACHLATOR_QUEUE_AHEAD", "0", str(R.string.switch_queue_ahead), onByDefault = true))),
        str(R.string.picture_checks) to listOf(
            RuntimeSwitch("MACHLATOR_EVENT_ORDER", "0", str(R.string.switch_event_order), onByDefault = true),
            RuntimeSwitch("MACHLATOR_JOIN_SUBMITS", "0", str(R.string.switch_join_submits), onByDefault = true),
            RuntimeSwitch("MACHLATOR_FETCH_READERS", "0", str(R.string.switch_fetch_readers), onByDefault = true),
            RuntimeSwitch("MACHLATOR_A8_FORMAT", "0", str(R.string.switch_a8_format), onByDefault = true),
            RuntimeSwitch("MACHLATOR_CHECKED_ACCESS", "0", str(R.string.switch_checked_access), onByDefault = true),
            RuntimeSwitch("MACHLATOR_MSAA", "0", str(R.string.switch_msaa), onByDefault = true),
            RuntimeSwitch("MACHLATOR_FIELD_CHECKS", "0", str(R.string.switch_field_checks), onByDefault = true),
            RuntimeSwitch("MACHLATOR_EMPTY_FRAGMENT", "1", str(R.string.switch_empty_fragment)),
            RuntimeSwitch("MACHLATOR_PREROTATE", "0", str(R.string.switch_prerotate), onByDefault = true),
            RuntimeSwitch(RuntimeVars.FAST_DISPLAY, "0", str(R.string.switch_fast_display), onByDefault = true),
            RuntimeSwitch("MACHLATOR_EVEN_PRESENTS", "1", str(R.string.switch_even_presents)),
            RuntimeSwitch("MACHLATOR_VRS", "1", str(R.string.test_the_game_s_3d_scene)),
            RuntimeSwitch("MACHLATOR_VRS_4X4", "1", str(R.string.the_same_test_at_4x4_pixels)),
            RuntimeSwitch("MACHLATOR_SPLIT_PASS", "0", str(R.string.on_by_default_no_man_s), onByDefault = true),
            RuntimeSwitch("MACHLATOR_SKIP_COPY_WAIT", "0", str(R.string.on_by_default_no_man_s_2), onByDefault = true),
            RuntimeSwitch("MACHLATOR_SPARE_BAKES", "0", str(R.string.on_by_default_no_man_s_3), onByDefault = true),
            RuntimeSwitch("MACHLATOR_BINDLESS_FALLBACK", "magenta", str(R.string.textures_the_game_samples_but_never)),
            RuntimeSwitch("MACHLATOR_SWAP_CLEAR", "1", str(R.string.the_screen_s_pass_is_cleared)),
            RuntimeSwitch("MACHLATOR_NO_DEPTH", "1", str(R.string.depth_test_off_for_the_screen)),
            RuntimeSwitch("MACHLATOR_NO_BLEND", "1", str(R.string.blending_off_a_draw_whose_alpha)),
            RuntimeSwitch("MACHLATOR_MOVIE_NETWORK", "1", str(R.string.switch_movie_network)),
            RuntimeSwitch("MACHLATOR_SHADERS_AHEAD", "0", str(R.string.switch_shaders_ahead), onByDefault = true),
            RuntimeSwitch("MACHLATOR_SHADERS_STEADY", "0", str(R.string.switch_shaders_steady), onByDefault = true),
            RuntimeSwitch("MACHLATOR_LIMIT_AT_PRESENT", "0", str(R.string.switch_limit_at_present), onByDefault = true),
            RuntimeSwitch("MACHLATOR_MESH_SHADERS", "0", str(R.string.switch_mesh_shaders), onByDefault = true),
            RuntimeSwitch("MACHLATOR_MESH_FALLBACK", "0", str(R.string.switch_mesh_fallback), onByDefault = true),
            RuntimeSwitch("MACHLATOR_METAL4_SCALER", "0", str(R.string.switch_metal4_scaler), onByDefault = true),
            RuntimeSwitch("MACHLATOR_METAL4_DLSS", "0", str(R.string.switch_metal4_dlss), onByDefault = true)),
        str(R.string.memory) to listOf(
            RuntimeSwitch(RuntimeVars.DRIVER_HEAP, "0", str(R.string.on_by_default_our_fast_allocator), onByDefault = true),
            RuntimeSwitch("MACHLATOR_ENGINE_OBJECTS", "0", str(R.string.on_by_default_unreal_engine_4), onByDefault = true),
            RuntimeSwitch("MACHLATOR_FACTORY_OBJECTS", "0", str(R.string.switch_factory_objects), onByDefault = true),
            RuntimeSwitch("MACHLATOR_PACK_MAPS", "0", str(R.string.switch_pack_maps), onByDefault = true),
            RuntimeSwitch("MACHLATOR_LAZY_CODE", "1", str(R.string.switch_lazy_code)),
            RuntimeSwitch("MACHLATOR_ARGS_RING_LEAN", "1", str(R.string.switch_args_ring_lean)),
            RuntimeSwitch("MACHLATOR_MEMORY_TWICE", "0", str(R.string.switch_memory_twice), onByDefault = true),
            RuntimeSwitch("MACHLATOR_BC_SMALL", "0", str(R.string.switch_bc_small), onByDefault = true),
            RuntimeSwitch("MACHLATOR_BC_DECODE", "1", str(R.string.switch_bc_decode)),
            RuntimeSwitch("MACHLATOR_MEM_RESERVE_MIB", "1024", str(R.string.switch_mem_reserve)),
            RuntimeSwitch("MACHLATOR_HEAP_SCAN", "1", str(R.string.every_30_s_logs_how_much)),
            forCronos("MACHLATOR_KEEP_MEMORY", "1", str(R.string.switch_keep_memory)),
            RuntimeSwitch("MACHLATOR_HEAP_PIECES", "0", str(R.string.switch_heap_pieces), onByDefault = true),
            RuntimeSwitch("MACHLATOR_HEAP_RESERVE", "1", str(R.string.switch_heap_reserve)),
            RuntimeSwitch(RuntimeVars.SPARSE_HEAPS, "1", str(R.string.experimental_the_game_s_placement_heaps)),
            RuntimeSwitch("MACHLATOR_HEAP_RANGES", "0", str(R.string.switch_heap_ranges), onByDefault = true),
            RuntimeSwitch("MACHLATOR_SPARSE_KEEP", "1", str(R.string.only_with_machlator_sparse_heaps_memory)),
            RuntimeSwitch("MACHLATOR_SPARSE_SYNC", "1", str(R.string.only_with_machlator_sparse_heaps_every)))
            // This game has a switch of its own for it (GameSettingsList).
            .filter { it.name != RuntimeVars.SPARSE_HEAPS || !GameProfiles.hasMemoryProfile(setup.game.bundleId) },
        str(R.string.processor) to listOf(
            RuntimeSwitch("MACHLATOR_FSR4_NPU_LOG", "2", str(R.string.fsr_4_lite_on_the_npu)),
            RuntimeSwitch("MACHLATOR_CLOCK_SPIN", "1", str(R.string.a_game_thread_that_waits_for)),
            forCronos("MACHLATOR_CLOCK_STARVED", "1", str(R.string.switch_clock_starved))),
        str(R.string.gamepad) to listOf(
            RuntimeSwitch(RuntimeVars.PAD_XINPUT_ORDER, if (padAsOnWindows) "0" else "1",
                str(if (padAsOnWindows) R.string.switch_pad_xinput_order_own else R.string.switch_pad_xinput_order), onByDefault = padAsOnWindows)),
        "OpenGL" to listOf(
            RuntimeSwitch("MACHLATOR_GL_WAIT", "1", str(R.string.switch_gl_wait), onByDefault = true),
            RuntimeSwitch("MACHLATOR_GL_ERRORS", "0", str(R.string.on_by_default_opengl_errors_go), onByDefault = true),
            RuntimeSwitch("ZINK_DEBUG", "noshobj,nobgc", str(R.string.opengl_games_the_driver_builds_a)),
            RuntimeSwitch("MACHLATOR_GL_PROBE", "1", str(R.string.a_few_seconds_after_the_start))),
        str(R.string.crashes) to listOf(
            RuntimeSwitch("MACHLATOR_LOOP_GUARD", "1", str(R.string.switch_loop_guard)),
            RuntimeSwitch("MACHLATOR_ARM_FIXES", "0", str(R.string.switch_arm_fixes), onByDefault = true),
            RuntimeSwitch("MACHLATOR_UNCACHED_ATOMICS", "0", str(R.string.switch_uncached_atomics), onByDefault = true),
            (GameProfiles.isNba2k(setup.game.bundleId) && !File("/dev/kgsl-3d0").exists()).let { itself ->
                RuntimeSwitch("MACHLATOR_CPU_COPY", if (itself) "0" else "1", str(if (itself) R.string.switch_cpu_copy_on else R.string.switch_cpu_copy), onByDefault = itself)
            },
            (GameProfiles.isNba2k(setup.game.bundleId) && !File("/dev/kgsl-3d0").exists()).let { itself ->
                RuntimeSwitch("MACHLATOR_CPU_COPY_SMALL", if (itself) "0" else "1", str(if (itself) R.string.switch_cpu_copy_small_on else R.string.switch_cpu_copy_small), onByDefault = itself)
            },
            RuntimeSwitch("MACHLATOR_CPU_COPY_COLD", "0", str(R.string.switch_cpu_copy_cold), onByDefault = true),
            RuntimeSwitch("MACHLATOR_MALI_COUNTERS", "1", str(R.string.switch_mali_counters)),
            RuntimeSwitch("MACHLATOR_ADDRESS_REPORT", "1", str(R.string.when_the_graphics_driver_fails_the)),
            RuntimeSwitch("MACHLATOR_GPU_FAULT_GO_ON", "0", str(R.string.switch_gpu_fault_go_on), onByDefault = true),
            RuntimeSwitch("MACHLATOR_RECORD_SURFACE", "1", str(R.string.video_recording_the_old_way)),
            RuntimeSwitch("MACHLATOR_TRACE_SIGNALS", "1", str(R.string.logs_every_fault_the_game_s)),
            RuntimeSwitch("MACHLATOR_HEAP_GUARD", "1", str(R.string.watches_the_small_memory_blocks_of))),
    )

    /** The switches that are not as they are by themselves, by name; "" = none. */
    fun switchesOn(): String {
        val set = LogStorage.parseEnvVars(setup.envVars).associate { it.substringBefore('=') to it.substringAfter('=') }
        // Changed ones only: what is on by itself is named when the player turned it off ("DRIVER_HEAP=0").
        return runtimeSwitches().flatMap { it.second }.filter { it.name in set }
            .joinToString(", ") { it.name.removePrefix("MACHLATOR_") + set[it.name].let { v -> if (v == "1") "" else "=$v" } }
    }

    /** The runtime's switches as check boxes: each one is a line of the variables field. A tick counts at once. */
    fun chooseSwitches() {
        val list = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        val set = LogStorage.parseEnvVars(setup.envVars).associate { it.substringBefore('=') to it.substringAfter('=') }
        runtimeSwitches().forEachIndexed { i, (title, switches) ->
            list.addView(ui.label(title, Ui.ACCENT, top = if (i == 0) 0 else 14))
            for (s in switches) {
                list.addView(ui.check(if (s.onByDefault) s.name else "${s.name}=${s.value}", s.hint,
                    RuntimeVars.ticked(set[s.name], s.value, s.onByDefault)) { on ->
                    setup.envVars = RuntimeVars.with(setup.envVars, s.name,
                        RuntimeVars.valueFor(on, s.value, s.onByDefault))
                    setup.save()
                    onChanged()
                }, ui.full(View(activity), 0))
            }
        }
        val box = ui.panel()
        box.addView(ui.header("", str(R.string.runtime_switches_2)))
        box.addView(ScrollView(activity).apply { addView(list) },
            LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
        val dialog = ui.dialog(activity, box)
        box.addView(ui.primary(str(R.string.done)) { dialog.dismiss() }, ui.full(View(activity), 12))
        dialog.show()
    }

    /** The TU_DEBUG flags as check boxes in a window of their own. A tick counts at once; the button only closes. */
    fun chooseTuFlags() {
        val list = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        TuDebugFlags.GROUPS.forEachIndexed { i, group ->
            list.addView(ui.label(group.title, Ui.ACCENT, top = if (i == 0) 0 else 14))
            for (flag in group.flags) {
                list.addView(ui.check(flag.name, flag.hint, flag.name in setup.tuFlags) { on ->
                    if (on) setup.tuFlags += flag.name else setup.tuFlags -= flag.name
                    setup.save()
                    onChanged()
                }, ui.full(View(activity), 0))
            }
        }
        val box = ui.panel()
        box.addView(ui.header("", "TU_DEBUG"))
        // The list gives way to the header and the button when the window is as tall as the screen.
        box.addView(ScrollView(activity).apply { addView(list) },
            LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
        val dialog = ui.dialog(activity, box)
        box.addView(ui.primary(str(R.string.done)) { dialog.dismiss() }, ui.full(View(activity), 12))
        dialog.show()
    }

    /** What the debug section adds to the next launch ("" = nothing: the switch is off or nothing is set). */
    fun summary(): String {
        val driver = setup.driver()
        if (!setup.debugMode) return ""
        val parts = ArrayList<String>()
        if (setup.alarmSec != 0) parts += str(R.string.limit_s, setup.alarmSec)
        val tu = setup.tuDebugString()
        if (tu.isNotEmpty()) parts += "TU_DEBUG=$tu"
        if (driver != null && driver.isMesa && setup.tuAutotune.isNotEmpty()) parts += "autotune=${setup.tuAutotune}"
        if (driver != null && driver.isMesa && setup.ir3Debug.isNotEmpty()) parts += "ir3=${setup.ir3Debug}"
        if (setup.perfDiag) parts += str(R.string.diagnostics)
        if (setup.debugLog) parts += str(R.string.debug_log)
        if (setup.shaderDebug) parts += str(R.string.shader_debugging_2)
        if (setup.gpuBreadcrumbs) parts += "GPU breadcrumbs"
        if (setup.live.waitForShaders) parts += str(R.string.waits_for_shaders)
        if (setup.splitDraws == MachlatorJni.SPLIT_DRAWS_ON) parts += str(R.string.draw_split_on)
        if (setup.splitDraws == MachlatorJni.SPLIT_DRAWS_OFF) parts += str(R.string.draw_split_off)
        if (setup.abFlags != 0) parts += "A/B 0x" + Integer.toHexString(setup.abFlags)
        return parts.joinToString(" · ")
    }
}
