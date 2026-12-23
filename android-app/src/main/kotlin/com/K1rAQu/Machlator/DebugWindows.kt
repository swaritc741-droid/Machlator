package com.K1rAQu.Machlator

import android.app.Activity
import android.view.View
import android.widget.LinearLayout
import android.widget.ScrollView

/** The windows of the debug section: the runtime's switches and Turnip's flags. [onChanged]: a tick was made (and saved). */
class DebugWindows(private val activity: Activity, private val ui: UiKit, private val setup: GameSetup, private val onChanged: () -> Unit) {
    /** A runtime switch the debug variables window offers: the line it puts in the variables field, and what it does. */
    // Every variable a player is asked to set for a test belongs in this window, so that nobody types it by hand (owner,
    // 2026-12-19): a new MACHLATOR_* on/off variable of the runtime gets its line in runtimeSwitches() with the same change.
    // What the runtime does by itself is [onByDefault]: its box is ticked, and taking the tick out writes the line that
    // turns it off (owner, 2026-12-20: before, a tick turned such a thing off).
    private class RuntimeSwitch(val name: String, val value: String, val hint: String, val onByDefault: Boolean = false)

    private fun runtimeSwitches(): List<Pair<String, List<RuntimeSwitch>>> = listOf(
        str(R.string.saves) to listOf(
            RuntimeSwitch("MACHLATOR_CLOUD_SAVES", "off", str(R.string.on_by_default_the_game_s), onByDefault = true),
            RuntimeSwitch("MACHLATOR_CLOUD_UPLOAD", "0", str(R.string.on_by_default_the_upload), onByDefault = true)),
        str(R.string.shaders) to listOf(
            RuntimeSwitch("MACHLATOR_SHADER_AUDIT", "1", str(R.string.the_shader_translator_s_warnings_in)),
            RuntimeSwitch("MACHLATOR_AIR_STATIC_INIT_TRACE", "1", str(R.string.logs_the_shaders_static_initializers_the)),
            RuntimeSwitch("MACHLATOR_BUILD_ALL_PIPELINES", "1", str(R.string.builds_every_pipeline_the_game_makes)),
            RuntimeSwitch("MACHLATOR_DRAW_TRAIL", "1", str(R.string.a_test_for_games_that_end)),
            GameProfiles.hangsWithLrz(setup.game.bundleId).let { itself ->
                RuntimeSwitch(RuntimeVars.TURNIP_NOLRZ, if (itself) "0" else "1", if (itself) str(R.string.on_by_default_for_this_game) else str(R.string.turns_off_turnip_s_lrz_an), onByDefault = itself)
            },
            RuntimeSwitch("MACHLATOR_TURNIP_NO_OVERLAP", "1", str(R.string.a_test_for_games_that_lose)),
            RuntimeSwitch("MACHLATOR_TURNIP_ONE_WAVE", "1", str(R.string.the_stricter_form_of_the_test)),
            RuntimeSwitch("MACHLATOR_TURNIP_HELPER_TEX", "0", str(R.string.on_by_default_turnip_adreno_8xx), onByDefault = true),
            RuntimeSwitch("MACHLATOR_TURNIP_NO_SCALAR_ALU", "1", str(R.string.a_test_for_games_that_lose_2)),
            RuntimeSwitch("MACHLATOR_TURNIP_LOOP_UBO", "1", str(R.string.a_speed_test_for_turnip_len)),
            RuntimeSwitch("MACHLATOR_OCCLUSION_QUERIES", "0", str(R.string.on_by_default_the_graphics_chip), onByDefault = true),
            RuntimeSwitch("MACHLATOR_KEEP_PIPELINES", "1", str(R.string.a_test_for_games_that_end_2)),
            RuntimeSwitch("MACHLATOR_TEXBUF_CHECK", "1", str(R.string.turnip_shaders_check_the_range_of)),
            RuntimeSwitch("MACHLATOR_SERIAL_COMPUTE", "1", str(R.string.the_game_s_compute_work_runs)),
            RuntimeSwitch("MACHLATOR_HOST_PROLOGUE", "0", str(R.string.switch_host_prologue), onByDefault = true),
            RuntimeSwitch("MACHLATOR_SG_FENCE_DROP", "1", str(R.string.switch_sg_fence_drop)))
            .plus(if (!GameProfiles.isCyberpunk(setup.game.bundleId)) emptyList() else listOf(
                RuntimeSwitch("MACHLATOR_PROBE_SKIP", "1", str(R.string.switch_probe_skip)),
                RuntimeSwitch("MACHLATOR_AO_TILE", "1", str(R.string.switch_ao_tile)))),
        str(R.string.picture_checks) to listOf(
            RuntimeSwitch("MACHLATOR_VRS", "1", str(R.string.test_the_game_s_3d_scene)),
            RuntimeSwitch("MACHLATOR_VRS_4X4", "1", str(R.string.the_same_test_at_4x4_pixels)),
            RuntimeSwitch("MACHLATOR_SPLIT_PASS", "0", str(R.string.on_by_default_no_man_s), onByDefault = true),
            RuntimeSwitch("MACHLATOR_SKIP_COPY_WAIT", "0", str(R.string.on_by_default_no_man_s_2), onByDefault = true),
            RuntimeSwitch("MACHLATOR_SPARE_BAKES", "0", str(R.string.on_by_default_no_man_s_3), onByDefault = true),
            RuntimeSwitch("MACHLATOR_BINDLESS_FALLBACK", "magenta", str(R.string.textures_the_game_samples_but_never)),
            RuntimeSwitch("MACHLATOR_SWAP_CLEAR", "1", str(R.string.the_screen_s_pass_is_cleared)),
            RuntimeSwitch("MACHLATOR_NO_DEPTH", "1", str(R.string.depth_test_off_for_the_screen)),
            RuntimeSwitch("MACHLATOR_NO_BLEND", "1", str(R.string.blending_off_a_draw_whose_alpha))),
        str(R.string.memory) to listOf(
            RuntimeSwitch(RuntimeVars.DRIVER_HEAP, "0", str(R.string.on_by_default_our_fast_allocator), onByDefault = true),
            RuntimeSwitch("MACHLATOR_ENGINE_OBJECTS", "0", str(R.string.on_by_default_unreal_engine_4), onByDefault = true),
            RuntimeSwitch("MACHLATOR_HEAP_SCAN", "1", str(R.string.every_30_s_logs_how_much)),
            RuntimeSwitch(RuntimeVars.SPARSE_HEAPS, "1", str(R.string.experimental_the_game_s_placement_heaps)),
            RuntimeSwitch("MACHLATOR_SPARSE_KEEP", "1", str(R.string.only_with_machlator_sparse_heaps_memory)),
            RuntimeSwitch("MACHLATOR_SPARSE_SYNC", "1", str(R.string.only_with_machlator_sparse_heaps_every)))
            // This game has a switch of its own for it (GameSettingsList).
            .filter { it.name != RuntimeVars.SPARSE_HEAPS || !GameProfiles.hasMemoryProfile(setup.game.bundleId) },
        str(R.string.processor) to listOf(
            RuntimeSwitch("MACHLATOR_FSR4_NPU_LOG", "2", str(R.string.fsr_4_lite_on_the_npu)),
            RuntimeSwitch("MACHLATOR_CLOCK_SPIN", "1", str(R.string.a_game_thread_that_waits_for))),
        "OpenGL" to listOf(
            RuntimeSwitch("MACHLATOR_GL_ERRORS", "0", str(R.string.on_by_default_opengl_errors_go), onByDefault = true),
            RuntimeSwitch("ZINK_DEBUG", "noshobj,nobgc", str(R.string.opengl_games_the_driver_builds_a)),
            RuntimeSwitch("MACHLATOR_GL_PROBE", "1", str(R.string.a_few_seconds_after_the_start))),
        str(R.string.crashes) to listOf(
            RuntimeSwitch("MACHLATOR_ADDRESS_REPORT", "1", str(R.string.when_the_graphics_driver_fails_the)),
            RuntimeSwitch("MACHLATOR_INDIRECT_PLAIN", "1", str(R.string.turnip_draws_whose_size_the_graphics)),
            RuntimeSwitch("MACHLATOR_INDIRECT_COUNT", "1", str(R.string.turnip_the_graphics_chip_leaves_out)),
            RuntimeSwitch("MACHLATOR_SCHEDULED_LATE", "1", str(R.string.a_game_that_shows_its_frame)),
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
