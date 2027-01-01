package com.K1rAQu.Machlator

import android.app.Activity
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.os.Build
import android.view.View
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import java.io.File
import java.util.Locale

/**
 * Every setting of a game's page: what it is called, where it stands, how it is read and written ([setup]). A setter only
 * changes the value; the page saves and shows what follows from it ([GameHome]). [host]: what needs the screen itself.
 */
class GameSettingsList(private val activity: Activity, private val ui: UiKit, private val setup: GameSetup, private val host: Host) {
    interface Host {
        /** Something changed outside a setting's own control. */
        fun changed()
        /** The section is to be built anew (what the game's files say has changed). */
        fun rebuild()
        fun compileNow()
        fun clearCache()
        fun deleteTranslatedCode()
        fun installDriver()
        fun deleteDriver(d: DriverStore.Driver)
        /** Leaves for a page of the library's screen. */
        fun openLibrary(tab: Int)
        fun openSteamParts()
        /** Another version of the game from Steam: asks, then downloads what differs. */
        fun chooseBranch(b: SteamSession.Branch)
        fun saves(): View
        fun layouts(): View
        fun log(): View
    }

    companion object {
        const val PICTURE = "pic"
        const val PROFILE = "prf"
        const val NXNATIVE = "nxn"
        const val SPEED = "spd"
        const val DRIVER = "drv"
        const val CONTROLS = "ctl"
        const val SAVES = "sav"
        const val LAUNCH = "lau"
        const val DEBUG = "dbg"
        const val LOGS = "log"
    }

    private val game = setup.game
    private val live get() = setup.live
    private val debug = DebugWindows(activity, ui, setup) { host.changed() }
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    private val out = ArrayList<GameOption>()
    private var section = ""
    private var group = ""

    private fun add(id: String, title: String, control: Control, about: () -> String = { "" }, warn: () -> String = { "" },
                    shown: () -> Boolean = { true }) {
        out += GameOption(id, section, group, title, control, about, warn, shown)
    }

    private fun toggle(id: String, title: String, about: String, usual: Boolean, get: () -> Boolean, shown: () -> Boolean = { true },
                       warn: () -> String = { "" }, set: (Boolean) -> Unit) =
        add(id, title, Control.Toggle({ usual }, get, set = set), { about }, warn, shown)

    private fun choice(id: String, title: String, about: String, options: List<String>, usual: Int, get: () -> Int,
                       shown: () -> Boolean = { true }, brief: ((Int) -> String)? = null, set: (Int) -> Unit) =
        add(id, title, Control.Choice({ options }, { usual }, get, brief = brief, set = set), { about }, shown = shown)

    private fun percent(id: String, title: String, about: String, min: Int, max: Int, step: Int, usual: Int, get: () -> Int,
                        shown: () -> Boolean = { true }, set: (Int) -> Unit) =
        add(id, title, Control.Slider(min, max, step, usual, { "$it %" }, get, set), { about }, shown = shown)

    fun options(): GameOptions {
        out.clear()
        section = PICTURE; picture()
        section = PROFILE; profile()
        section = NXNATIVE; nxNative()
        section = SPEED; speed()
        section = DRIVER; driver()
        section = CONTROLS; controls()
        section = SAVES; group = ""
        add("saves", str(R.string.saves), Control.Custom(bare = true) { host.saves() }, { str(R.string.the_saves_and_the_game_s) })
        section = LAUNCH; launch()
        section = DEBUG; debugging()
        section = LOGS; logs()
        return GameOptions(ArrayList(out))
    }

    fun sections(): List<GameHome.Section> = listOfNotNull(
        GameHome.Section(PICTURE, Icon.DISPLAY, str(R.string.picture)) {
            listOf(resolutionName(), LiveSettings.aspectLabel(live.aspectMode), when {
                setup.mfxRan -> MtlfxUpscaler.inUse(live.mtlfxUpscaler).let { if (it == MtlfxUpscaler.OFF) "" else MtlfxUpscaler.label(it) }
                live.spatialUpscaler != LiveSettings.SPATIAL_OFF -> LiveSettings.SPATIAL_LABELS[live.spatialUpscaler]
                else -> ""
            })
        },
        GameHome.Section(PROFILE, Icon.PAINT, str(R.string.game_profile), ::profileParts).takeIf { GameProfiles.hasSettings(game.profileId) },
        GameHome.Section(NXNATIVE, Icon.SETTINGS, "NxNative") {
            listOfNotNull(nx?.changed().orEmpty().take(2).joinToString(", ") { nxValue(it) }.ifEmpty { null }).ifEmpty { listOf(str(R.string.nxnative_settings_brief)) }
        }.takeIf { nx != null },
        GameHome.Section(SPEED, Icon.GAUGE, str(R.string.sec_speed)) {
            listOf(if (live.fpsLimit == 0) str(R.string.no_limit) else live.fpsLimitLabel(),
                if (live.thermalGuard) str(R.string.guard_on) else str(R.string.guard_off))
        },
        GameHome.Section(DRIVER, Icon.CHIP, str(R.string.sec_driver)) {
            listOf(driverName(), str(R.string.build_mode, LiveSettings.START_LABELS[live.startupBuild].lowercase()))
        },
        GameHome.Section(CONTROLS, Icon.GAMEPAD, str(R.string.sec_controls)) {
            listOf(runCatching { ControlStore.load(activity).selected.name }.getOrDefault(""))
        },
        GameHome.Section(SAVES, Icon.SAVE, str(R.string.saves)) { listOf(str(R.string.saves_note)) },
        GameHome.Section(LAUNCH, Icon.ROCKET, str(R.string.sec_launch)) {
            if (setup.canUseSteamMode()) listOf("Steam: " + str(if (setup.steamMode) R.string.on else R.string.off_2).lowercase())
            else listOf(str(R.string.launch_options))
        },
        GameHome.Section(DEBUG, Icon.BUG, str(R.string.debug)) { listOf(str(if (setup.debugMode) R.string.on else R.string.off_2)) },
        GameHome.Section(LOGS, Icon.LOG, str(R.string.logs)) { listOf(str(R.string.run_log)) },
    )

    // ---- what stands beside "Play"

    private fun resolutionName(): String = GameActivity.resolutionForHeight(setup.renderHeight).first
    private fun driverName(): String = setup.driver()?.name ?: str(R.string.system_driver)

    /** What the next start will use, in two short lines; the second in colour when debugging is on or a file is missing. */
    fun quick(): Triple<String, String, Boolean> {
        val frames = when (frameGenNow()) {
            FrameGenChoice.OFF -> ""
            FrameGenChoice.FSR, FrameGenChoice.NFRU -> frameGenNow().label + " ×2"
            FrameGenChoice.LSFG -> if (setup.hasLsfgDll) "LSFG ×${live.frameGen}" else ""
        }
        val top = listOf(resolutionName(), if (live.fpsLimit == 0) "" else live.fpsLimitLabel(), frames).filter { it.isNotEmpty() }.joinToString(" · ")
        val dbg = debug.summary()
        val noDll = frameGenNow() == FrameGenChoice.LSFG && !setup.hasLsfgDll
        return Triple(top, if (dbg.isNotEmpty()) str(R.string.debug_2, dbg) else if (noDll) str(R.string.no_lossless_dll) else driverName(), dbg.isNotEmpty() || noDll)
    }

    // ---- picture

    /** Long side / short side of this device's screen. */
    private fun screenAspect(): Double = runCatching {
        val b = activity.windowManager.currentWindowMetrics.bounds
        maxOf(b.width(), b.height()).toDouble() / minOf(b.width(), b.height()).coerceAtLeast(1)
    }.getOrDefault(16 / 9.0)

    /** The size the game draws at when its shape is not the usual 16:9; "" otherwise. */
    private fun shapedSize(): String {
        val (_, w, h) = GameActivity.resolutionForHeight(setup.renderHeight)
        val ww = GameActivity.renderWidth(live.aspectMode, h, w, screenAspect())
        return if (ww == w) "" else "$ww×$h (${LiveSettings.aspectLabel(live.aspectMode)})"
    }

    private fun picture() {
        group = str(R.string.grp_shape)
        val sizes = GameActivity.RESOLUTIONS
        add("res", str(R.string.render_resolution), Control.Choice({ sizes.map { (name, w, h) -> "$name — $w×$h" } },
            { sizes.indexOfFirst { it.third == GameActivity.DEFAULT_RENDER_HEIGHT } }, { sizes.indexOfFirst { it.third == setup.renderHeight } },
            brief = { sizes[it].first }) { setup.renderHeight = sizes[it].third }, { shapedSize() })
        // The screen's shape the game gets (user, 2026-12-09; up to 0.2.44 a 16:9 / widescreen switch).
        choice("asp", str(R.string.aspect_ratio), str(R.string.the_height_stays_the_chosen_render), LiveSettings.ASPECT_LABELS,
            ScreenShape.ORDER.indexOf(ScreenShape.RATIO_16_9), { ScreenShape.ORDER.indexOf(live.aspectMode) }) { live.aspectMode = ScreenShape.ORDER[it] }
        choice("fit", str(R.string.if_the_game_keeps_its_shape), str(R.string.cut_edges_right_proportions_but_the),
            listOf(str(R.string.cut_edges), str(R.string.stretch)), 0, { if (live.fullScreenStretch) 1 else 0 },
            { live.aspectMode == ScreenShape.SCREEN }) { live.fullScreenStretch = it == 1 }
        // Every game's (owner, 2026-12-19; up to 0.5.6 a debug variable): MACHLATOR_TEXTURE_MAX, taken at the next start.
        val sides = RuntimeVars.TEXTURE_SIDES
        add("texq", str(R.string.texture_quality), Control.Choice({ sides.map { if (it == 0) str(R.string.full) else "$it" } },
            { sides.indexOf(setup.textureSideByItself()).coerceAtLeast(0) }, { sides.indexOf(setup.textureMaxSide()).coerceAtLeast(0) },
            onReset = { setup.textureChoice = null }) { setup.textureChoice = sides[it] }, { str(R.string.if_the_game_runs_out_of) })
        // HDR10 output (off by default): with it on the game may switch the window to HDR10. On a Motorola edge 70 max
        // that window showed Cyberpunk 2077 dark grey without colours; off, the game's HDR frame is tone-mapped to SDR.
        toggle("hdr", str(R.string.hdr_output), str(R.string.the_game_may_turn_the_screen), false, { live.hdrOutput }) { live.hdrOutput = it }

        group = str(R.string.upscaler_2)
        // The game's MetalFX upscaler: which implementation runs it (0.1.237). Only for a game that has run one (user,
        // 2026-12-14): elsewhere the choice changes nothing and stays hidden.
        val ups = MtlfxUpscaler.choices()
        fun upscaler() = MtlfxUpscaler.inUse(live.mtlfxUpscaler)
        fun lite() = setup.mfxRan && MtlfxUpscaler.isLite(live.mtlfxUpscaler)
        fun fsr3() = setup.mfxRan && upscaler() == MtlfxUpscaler.FSR3
        choice("ups", str(R.string.metalfx_upscaler_game), str(R.string.when_metalfx_is_the_upscaler_chosen), ups.map { MtlfxUpscaler.label(it) }, 0,
            { MtlfxUpscaler.indexIn(ups, upscaler()) }, { setup.mfxRan }) { i ->
            // Chosen again, FSR 4 Lite keeps its switch for the NPU.
            if (i != MtlfxUpscaler.indexIn(ups, upscaler())) live.mtlfxUpscaler = ups[i]
        }
        toggle("npu", str(R.string.fsr_4_lite_on_the_npu_2), str(R.string.more_fps_slower_controls_the_picture), false,
            { live.mtlfxUpscaler == MtlfxUpscaler.FSR4_LITE_NPU }, { lite() && setup.npuPack != null },
            { setup.npuPack?.let { Components.npuWarning(it.arch) } ?: "" }) {
            live.mtlfxUpscaler = if (it) MtlfxUpscaler.FSR4_LITE_NPU else MtlfxUpscaler.FSR4_LITE
        }
        add("npuno", str(R.string.fsr_4_lite_on_the_npu_2), Control.Info,
            { str(if (Components.npuPossible()) R.string.fsr_4_lite_runs_on_the_2 else R.string.fsr_4_lite_runs_on_the) }) { lite() && setup.npuPack == null }
        add("npuf", str(R.string.npu_files), Control.Action {
            Components.chooseNpuPack(activity) { setup.lookAgain(); host.changed() }
        }, { setup.npuPack?.title ?: "" }) { lite() && setup.npuPackCount > 1 }
        choice("fmode", str(R.string.fsr_3_1_mode), str(R.string.fsr_3_1_mode_about), listOf(str(R.string.performance_2), str(R.string.quality)), 0,
            { if (live.fsrQuality) 1 else 0 }, { fsr3() }) { live.fsrQuality = it == 1 }
        percent("sharp", str(R.string.fsr_3_1_sharpness), "", 0, 100, 5, LiveSettings.FSR_SHARPNESS_DEFAULT, { live.fsrSharpness }, { fsr3() }) { live.fsrSharpness = it }
        toggle("ffil", str(R.string.gpu_filter_for_fsr_3_1), str(R.string.less_work_for_the_gpu_nearly), true, { live.fsrDeviceFilter }, { fsr3() }) { live.fsrDeviceFilter = it }
        choice("spatial", str(R.string.upscaler_2), "", LiveSettings.SPATIAL_LABELS, LiveSettings.SPATIAL_OFF, { live.spatialUpscaler }, { !setup.mfxRan }) { live.spatialUpscaler = it }
        percent("ssh", str(R.string.sharpness), "", 0, 100, 5, 80, { live.spatialSharpness },
            { !setup.mfxRan && live.spatialUpscaler != LiveSettings.SPATIAL_OFF }) { live.spatialSharpness = it }
        add("mfxno", "MetalFX", Control.Info, { str(R.string.the_game_s_files_have_a) }) { !setup.mfxRan && setup.mfx?.upscalerNamed == true }

        frameGeneration()
    }

    private fun facts() = OverlayFacts(mfxUpscaler = setup.mfxRan, frameGenLaunched = setup.hasLsfgDll,
        npu = Components.npuPossible(), nfruReady = setup.nfruReady)
    private fun frameGenNow() = OverlayModel.frameGenChoice(live.frameGen, live.fgEngine, facts())

    private fun frameGeneration() {
        group = str(R.string.frame_generation)
        // FSR 3.1 only for a game that has run its MetalFX upscaler (it needs its motion vectors); any other game gets LSFG
        // (user, 2026-12-09 and 2026-12-14). LSFG's own settings show only while it is on.
        fun choices() = OverlayModel.frameGenChoices(facts())
        fun lsfg() = frameGenNow() == FrameGenChoice.LSFG
        fun fsr() = frameGenNow().fromVectors
        fun nfruWithoutFiles() = frameGenNow() == FrameGenChoice.NFRU && !setup.nfruReady
        add("fg", str(R.string.frame_generation), Control.Choice(
            { choices().map { it.label.ifEmpty { str(R.string.off_2) } } },
            { 0 }, { choices().indexOf(frameGenNow()).coerceAtLeast(0) }) { i ->
            when (choices()[i]) {
                FrameGenChoice.OFF -> live.frameGen = 0
                FrameGenChoice.LSFG -> { live.fgEngine = LiveSettings.FG_ENGINE_LSFG; live.frameGen = live.lsfgMultiplier }
                // One generated frame per game frame.
                FrameGenChoice.FSR, FrameGenChoice.NFRU -> { live.fgEngine = choices()[i].engine; live.frameGen = 2 }
            }
        }, { listOf(str(R.string.frames_inserted_between_the_game_s), if (FrameGenChoice.NFRU in choices()) str(R.string.nfru_in_short) else "",
            str(R.string.smoother_picture_but_the_response_comes)).filter { it.isNotEmpty() }.joinToString(" ") },
            { if (lsfg() && !setup.hasLsfgDll) str(R.string.lossless_dll_not_chosen_frame_generation)
              else if (nfruWithoutFiles()) str(R.string.nfru_needs_its_files) else "" })
        add("fgdll", str(R.string.lossless_dll_is_installed_in_components), Control.Action { host.openLibrary(LibraryActivity.TAB_COMPONENTS) }) { lsfg() && !setup.hasLsfgDll }
        add("fgnf", str(R.string.nfru_files_are_in_components), Control.Action { host.openLibrary(LibraryActivity.TAB_COMPONENTS) }) { nfruWithoutFiles() }
        choice("fgx", str(R.string.lsfg_multiplier), "", LiveSettings.LSFG_MULTIPLIERS.map { "×$it" }, 0,
            { LiveSettings.LSFG_MULTIPLIERS.indexOf(live.lsfgMultiplier).coerceAtLeast(0) }, { lsfg() }) {
            live.lsfgMultiplier = LiveSettings.LSFG_MULTIPLIERS[it]
            live.frameGen = live.lsfgMultiplier
        }
        choice("fgm", str(R.string.lsfg_mode), "", listOf(str(R.string.performance_2), str(R.string.quality)), 0,
            { if (live.fgPerformance) 0 else 1 }, { lsfg() }) { live.fgPerformance = it == 0 }
        choice("fgf", str(R.string.motion_field_resolution), str(R.string.lower_is_faster_higher_follows_fine), LiveSettings.FG_FLOW_VALUES.map { "$it %" },
            LiveSettings.FG_FLOW_VALUES.indexOf(50), { LiveSettings.FG_FLOW_VALUES.indexOf(live.fgFlow).coerceAtLeast(0) }, { lsfg() }) {
            live.fgFlow = LiveSettings.FG_FLOW_VALUES[it]
        }
        // NFRU has no such passes; the game's own frame generation runs through the same two generators.
        choice("fgr", str(R.string.fg_repair), str(R.string.fg_repair_hint), listOf(str(R.string.fg_repair_on), str(R.string.fg_repair_off)), 0,
            { if (live.fgRepair) 0 else 1 }, { frameGenNow().repairable || setup.mfxFrameGen }) { live.fgRepair = it == 0 }
        toggle("hls", str(R.string.auto_hudless), str(R.string.captures_the_scene_before_the_first), true, { live.fsrUiHudless }, { fsr() }) { live.fsrUiHudless = it }
        toggle("ffm", str(R.string.fast_motion_search), str(R.string.at_half_the_frame_s_size), true, { live.fsrHalfFlow }, { fsr() }) { live.fsrHalfFlow = it }
        toggle("fhud", str(R.string.keep_the_hud_still), str(R.string.for_games_without_a_separate_picture), true, { live.fsrHudMask }, { fsr() }) { live.fsrHudMask = it }
        // The game's own frame generation (its "MetalFX" setting): which generator makes the frame (0.1.201). Only for a game
        // whose files name MTLFXFrameInterpolator (user, 2026-12-09).
        choice("gfg", str(R.string.game_frame_generation_metalfx_generator), str(R.string.works_when_graphics_frame_generation_metalfx), LiveSettings.GAME_FG_LABELS,
            LiveSettings.gameFgIndex(LiveSettings.GAME_FG_AUTO), { LiveSettings.gameFgIndex(live.gameFgEngine) }, { setup.mfxFrameGen }) {
            live.gameFgEngine = LiveSettings.GAME_FG_CHOICES[it]
        }
        // The game's FSR 3 frame generation: always in the game's menu since 0.1.243. It needs AMD FSR 3 in Resolution Scaling
        // (the game's own upscaler, which gives the generator its sizes).
        add("gfg3", str(R.string.game_frame_generation_fsr_3), Control.Info, { str(R.string.in_the_game_graphics_resolution_scaling) }) {
            GameProfiles.hasGameFrameGeneration(game.profileId)
        }
    }

    // ---- the game's profile

    /** What the player changed there, or what the section is for. */
    private fun profileParts(): List<String> {
        val changed = GameGraphics.groupsFor(game.profileId).filter { live.gfxLevel(it) != it.ultra }
            .map { it.title + ": " + OverlayModel.sentenceCase(it.levels[live.gfxLevel(it)].label) } +
            listOfNotNull(str(R.string.gamepad).takeIf { GameProfiles.hasOwnGamepadSwitch(game.profileId) && live.ownGamepad })
        return changed.ifEmpty { listOf(str(R.string.profile_section_note)) }
    }

    /**
     * The same settings as on the panel's page in the game ([GameGraphicsPage]), before the start (owner, 2026-12-22). The
     * runtime gives them to the game with its first frames ([GameGraphics.applyAll]).
     */
    private fun profile() {
        group = str(R.string.gamepad)
        toggle("own", LiveSettings.OWN_GAMEPAD_TITLE, LiveSettings.OWN_GAMEPAD_TEXT, false, { live.ownGamepad }, { GameProfiles.hasOwnGamepadSwitch(game.profileId) }) { live.ownGamepad = it }

        group = str(R.string.game_graphics)
        for (g in GameGraphics.groupsFor(game.profileId)) {
            add("gfx_" + g.id, g.title, Control.Choice({ g.levels.map { OverlayModel.sentenceCase(it.label) } }, { g.ultra }, { live.gfxLevel(g) }) { live.setGfxLevel(g, it) },
                { g.levels[live.gfxLevel(g)].hint })
        }
        add("pop", str(R.string.crowds_and_traffic), Control.Slider(0, 100, 5, 100, { if (it == 0) str(R.string.off) else "$it %" }, { live.population }) { live.population = it },
            { str(R.string.affects_people_and_cars_that_spawn) }) { GameProfiles.hasPopulation(game.profileId) }
    }

    // ---- speed and heat

    /** What NxNative lets the player choose for a game it made; null for every other game. */
    private val nx: NxNativeFiles.Settings? =
        if (NxNativeGames.isOne(game)) NxNativeFiles.Settings(File(game.appDir), L10n.russian) else null

    private fun nxValue(r: NxNativeFiles.Row): String {
        val value = nx!!.value(r)
        val name = r.values.firstOrNull { it.first == value }?.second ?: value
        return if (r.toggle) r.label + ": " + str(if (value == r.values[0].first) R.string.on else R.string.off_2).lowercase() else name
    }

    /** NxNative's own list ([NxNativeFiles]); a choice goes into the game's folder at once, where NxNative reads it too. */
    private fun nxNative() {
        val nx = nx ?: return
        if (nx.rows.isEmpty()) {
            group = ""
            add("nxnone", str(R.string.nxnative_no_settings), Control.Info, { str(R.string.nxnative_no_settings_about) })
        }
        fun choose(r: NxNativeFiles.Row, value: String) {
            if (!nx.choose(r, value)) Toast.makeText(activity, str(R.string.nxnative_game_not_writable), Toast.LENGTH_LONG).show()
        }
        for (r in nx.rows) {
            group = r.section
            val id = "nx_" + r.name
            when {
                nx.fixed(r) -> add(id, r.label, Control.Info, { str(R.string.nxnative_set_by_env, nxValue(r)) }, shown = { nx.shown(r) })
                r.toggle -> toggle(id, r.label, r.note, r.usual == r.values[0].first, { nx.value(r) == r.values[0].first }, { nx.shown(r) }) {
                    choose(r, r.values[if (it) 0 else 1].first)
                }
                else -> choice(id, r.label, r.note, r.values.map { it.second }, r.values.indexOfFirst { it.first == r.usual },
                    { r.values.indexOfFirst { it.first == nx.value(r) } }, { nx.shown(r) }) { choose(r, r.values[it].first) }
            }
        }
    }

    private fun speed() {
        group = str(R.string.grp_frames)
        add("fps", str(R.string.fps_limit), Control.Slider(LiveSettings.FPS_SLIDER_OFF, LiveSettings.FPS_LIMIT_MAX, LiveSettings.FPS_STEP, LiveSettings.FPS_SLIDER_OFF,
            { LiveSettings.fpsSliderText(it) }, { LiveSettings.fpsToSlider(live.fpsLimit) }) { live.fpsLimit = LiveSettings.fpsFromSlider(it) },
            { str(R.string.an_even_pace_less_heat_and) })
        choice("hz", str(R.string.screen_rate_for_the_game), str(R.string.what_the_game_takes_for_its), LiveSettings.SCREEN_RATE_LABELS,
            LiveSettings.SCREEN_RATE_PANEL, { live.screenRate }) { live.screenRate = it }
        toggle("lat", str(R.string.low_latency), str(R.string.without_frame_generation_the_next_frame), false, { live.lowLatency }) { live.lowLatency = it }
        toggle("unl", str(R.string.unlock_the_refresh_rate_cap), str(R.string.frames_go_to_the_screen_without), false, { live.unlockRefresh }) { live.unlockRefresh = it }

        group = str(R.string.grp_heat)
        toggle("thr", str(R.string.thermal_guard), str(R.string.when_the_phone_is_about_to), true, { live.thermalGuard }) { live.thermalGuard = it }
        choice("adpf", str(R.string.adpf_android_performance_hints), str(R.string.android_learns_how_much_of_the), LiveSettings.ADPF_LABELS,
            LiveSettings.ADPF_ON, { live.adpf }) { live.adpf = it }
        // Not an Adreno phone: there is no KGSL device to ask (the runtime's request would only log a failure).
        choice("turbo", "GPU Turbo", str(R.string.adreno_only_kgsl_max_clock_while), LiveSettings.TURBO_LABELS, LiveSettings.TURBO_OFF,
            { live.gpuTurbo }, { File("/dev/kgsl-3d0").exists() }) { live.gpuTurbo = it }

        group = str(R.string.processor)
        add("cores", str(R.string.cpu_cores), Control.Custom(isChanged = { live.cpuMask != 0L }, text = { live.cpuSummary() }, toUsual = { live.cpuMask = 0L }) { cores() },
            { str(R.string.all_by_default_the_game_does) })

        group = str(R.string.memory)
        add("mem", str(R.string.game_profile), Control.Info, {
            str(if (GameProfiles.savesMemoryByItself(game.bundleId, GameSetup.DEVICE_RAM_MB)) R.string.this_game_needs_a_lot_of else R.string.this_game_needs_a_lot_of_2)
        }) { GameProfiles.hasMemoryProfile(game.bundleId) }
        // Each game its own since 0.4.13. Cyberpunk 2077's profile turns it into budgets the game keeps (texture detail, ray
        // tracing cache); an Unreal game gets a texture pool limit (LiveSettings.ueCvars); any other is told a smaller machine.
        choice("ram", str(R.string.memory_for_the_game), if (GameProfiles.hasOwnMemoryText(game.profileId)) str(R.string.how_much_memory_the_game_may)
            else str(R.string.what_the_game_is_told_the) + if (game.engine.startsWith("UE")) str(R.string.unreal_games_also_get_a_limit) else "",
            GameSetup.GAME_RAM_LABELS, 0, { GameSetup.GAME_RAM_OPTIONS_MB.indexOf(setup.gameRamMb).coerceAtLeast(0) }) { setup.gameRamMb = GameSetup.GAME_RAM_OPTIONS_MB[it] }
        add("spr", str(R.string.memory_only_where_it_is_used), Control.Toggle({ setup.sparseHeapsByItself() }, { setup.sparseHeaps() },
            onReset = { setup.sparseChoice = null }) { setup.sparseChoice = it }, { str(R.string.the_game_reserves_more_video_memory) }) {
            GameProfiles.hasMemoryProfile(game.bundleId)
        }
        add("cold", str(R.string.cold_memory), Control.Toggle({ setup.coldMemoryByItself() }, { setup.coldMemory() },
            onReset = { setup.coldChoice = null }) { setup.coldChoice = it }, { str(R.string.cold_memory_hint) })
    }

    private fun cores(): View {
        val status = TextView(activity).apply {
            setTextColor(Ui.MUTED)
            textSize = 13f
            setPadding(0, 0, 0, dp(8))
        }
        fun paint() { status.text = str(R.string.cores_available_to_the_game, live.cpuSummary()) }
        paint()
        lateinit var repaint: () -> Unit
        val (grid, again) = ui.chips(LiveSettings.coreLabels(), 4, isOn = { live.coreEnabled(it) }) { i ->
            if (live.toggleCore(i)) { paint(); host.changed() }
            else Toast.makeText(activity, str(R.string.at_least_one_core_must_stay), Toast.LENGTH_SHORT).show()
        }
        repaint = again
        return LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(status)
            addView(grid, ui.full(View(activity), 0))
            addView(ui.ghost(str(R.string.all_cores)) { live.cpuMask = 0L; paint(); repaint(); host.changed() }, ui.full(View(activity), 8))
        }
    }

    // ---- driver and shaders

    private fun driver() {
        group = str(R.string.vulkan_driver)
        fun ids() = listOf(DriverStore.SYSTEM_ID) + setup.drivers.map { it.id }
        add("drv", str(R.string.driver), Control.Choice({ listOf(str(R.string.system_driver)) + setup.drivers.map { it.name } }, { 0 },
            { ids().indexOf(setup.driverId).coerceAtLeast(0) }) { setup.driverId = ids()[it] },
            {
                val d = setup.driver()
                (if (d == null) str(R.string.built_into_the_phone) else listOf(d.vendor, d.driverVersion, sizeText(d.sizeBytes)).filter { it.isNotBlank() }.joinToString(" · ")) +
                    ". " + str(R.string.the_driver_this_game_runs_on)
            },
            { setup.driver()?.takeIf { it.minApi > Build.VERSION.SDK_INT }?.let { str(R.string.the_driver_needs_api_this_device, it.minApi, Build.VERSION.SDK_INT) } ?: "" })
        // From here too, without the way through the components (user, 2026-12-22); what is installed is chosen at once.
        add("drvs", str(R.string.install_a_driver), Control.Action { host.installDriver() }, { str(R.string.install_a_driver_note) })
        add("drvd", str(R.string.delete_this_driver), Control.Action(danger = true) { setup.driver()?.let { host.deleteDriver(it) } },
            { str(R.string.delete_this_driver_note) }) { setup.driver() != null }

        group = str(R.string.shaders)
        // What the game drew before is recorded and compiled again after an update or a change of driver; this is when.
        add("pre", str(R.string.what_to_compile_before_the_game), Control.Choice({ LiveSettings.START_LABELS }, { LiveSettings.START_REST_IN_GAME },
            { live.startupBuild }) { live.startupBuild = it }, { LiveSettings.startupBuildText(live.startupBuild) })
        // How hard the compiles may heat the phone (compile_gov in the runtime): all cores while cool, then fewer
        // threads with rests between jobs as the CPU warms up; the modes differ in where that starts.
        choice("heat", str(R.string.compiling_speed_and_heat), str(R.string.fast_all_cores_up_to_85), LiveSettings.COMPILE_LABELS,
            LiveSettings.COMPILE_BALANCED, { live.compileMode }) { live.compileMode = it }
        add("now", str(R.string.compile_now), Control.Action { host.compileNow() })
        add("cache", str(R.string.clear_cache), Control.Action(danger = true) { host.clearCache() })
        add("x86c", str(R.string.translated_code_delete), Control.Action(danger = true) { host.deleteTranslatedCode() }, {
            val bytes = setup.translatedCodeBytes
            if (bytes == 0L) str(R.string.translated_code_none) else str(R.string.translated_code_note, sizeText(bytes))
        }) { game.intelOnly }
        fun stubs() = setup.gpuFaults.any { it.value >= 2 }
        fun faults() = str(if (stubs()) R.string.shaders_disabled_after_gpu_faults_the_2 else R.string.shaders_suspected_in_gpu_faults) +
            str(R.string.a_reset_brings_them_back_if, setup.gpuFaults.entries.joinToString("\n") { (k, n) ->
                str(R.string.faults, k, n) + str(if (n >= 2) R.string.disabled_stub else R.string.works_under_suspicion)
            })
        add("fault", str(R.string.reset_the_gpu_fault_list), Control.Action(danger = true) {
            val ok = setup.clearGpuFaults()
            Toast.makeText(activity, str(if (ok) R.string.gpu_fault_list_reset_all_shaders else R.string.could_not_delete_the_gpu_fault), Toast.LENGTH_LONG).show()
            host.changed()
        }, { if (stubs()) "" else faults() }, { if (stubs()) faults() else "" }) { setup.gpuFaults.isNotEmpty() }

        group = str(R.string.engine)
        // Unreal Engine 5 games: Nanite off (user, 2026-12-15), taken at the next start through the game's saved Engine.ini.
        toggle("nan", LiveSettings.NANITE_OFF_TITLE, LiveSettings.NANITE_OFF_TEXT, false, { live.naniteOff }, { setup.isUnreal5 }) { live.naniteOff = it }
        // r.PSOPrecaching=0 + r.ShaderPipelineCache.Enabled=0 (owner, 2026-12-16): no pipelines built ahead of time.
        toggle("psp", LiveSettings.PSO_PRECACHE_OFF_TITLE, LiveSettings.PSO_PRECACHE_OFF_TEXT, false, { live.psoPrecacheOff }, { setup.isUnreal5 }) { live.psoPrecacheOff = it }
        // The user.ini editor of earlier builds is gone; a user.ini it left behind is still applied at every start.
        add("ini", str(R.string.delete_the_old_user_ini), Control.Action(danger = true) {
            setup.oldUserIni().delete()
            setup.lookAgain()
            Toast.makeText(activity, str(R.string.the_old_user_ini_was_deleted), Toast.LENGTH_SHORT).show()
            host.changed()
        }, { str(R.string.a_user_ini_from_an_old) }) { setup.hasOldUserIni }
    }

    // ---- controls and HUD

    private fun controls() {
        val sensMin = LiveSettings.LOOK_SENS_MIN
        val sensMax = LiveSettings.LOOK_SENS_MAX
        group = str(R.string.grp_touch)
        toggle("tch", str(R.string.touch_controls), str(R.string.on_screen_controls_a_usb_bluetooth), true, { live.padEnabled }) { live.padEnabled = it }
        add("lay", str(R.string.layout_2), Control.Custom(bare = true) { host.layouts() }, { str(R.string.controls_are_moved_added_and_restyled) })
        choice("hid", str(R.string.hide_when_not_touched), str(R.string.hidden_controls_keep_working_the_first), LiveSettings.AUTO_HIDE_LABELS,
            LiveSettings.AUTO_HIDE_SECONDS.indexOf(5), { LiveSettings.AUTO_HIDE_SECONDS.indexOf(live.padAutoHideSec).coerceAtLeast(0) }) { live.padAutoHideSec = LiveSettings.AUTO_HIDE_SECONDS[it] }
        percent("opa", str(R.string.opacity), "", 20, 100, 5, 80, { live.padOpacity }) { live.padOpacity = it }
        percent("psz", str(R.string.size_of_every_control), str(R.string.each_control_s_own_size_is), LiveSettings.PAD_SCALE_MIN, LiveSettings.PAD_SCALE_MAX, 5, 100, { live.padScale }) { live.padScale = it }
        choice("vib", str(R.string.vibration_on_a_press), "", LiveSettings.HAPTIC_LABELS, 1, { live.padHaptics }) { live.padHaptics = it }

        group = str(R.string.gamepad)
        fun asMouse() = live.padMode == PadMode.MOUSE
        choice("pmd", str(R.string.gamepad_in_the_game), "", listOf(str(R.string.by_itself), str(R.string.gamepad), str(R.string.mouse_and_keys)), 0,
            { live.padMode.ordinal }) { live.padMode = PadMode.values()[it] }
        choice("stk", str(R.string.left_stick), "", listOf("W A S D", str(R.string.walks_to_it), str(R.string.arrow_keys)),
            PadScheme.forGame(game.bundleId).ordinal, { live.padMap.scheme.ordinal }, { asMouse() }) { live.padMap.scheme = PadScheme.values()[it] }
        percent("pms", str(R.string.speed_of_the_right_stick), "", sensMin, sensMax, 10, 100, { live.padMouseSpeed }, { asMouse() }) { live.padMouseSpeed = it }

        group = str(R.string.grp_look)
        percent("look", str(R.string.look_sensitivity), str(R.string.the_camera_swipe_the_camera_area), sensMin, sensMax, 10, 100, { live.lookSens }) { live.lookSens = it }
        choice("cur", str(R.string.cursor_in_menus_and_on_the), str(R.string.keyboard_and_mouse_layouts_touch_the), LiveSettings.POINTER_LABELS, 0,
            { if (live.pointerMouse) 1 else 0 }) { live.pointerMouse = it == 1 }
        percent("cus", str(R.string.pointer_speed), "", sensMin, sensMax, 10, 100, { live.pointerSpeed }, { live.pointerMouse }) { live.pointerSpeed = it }
        percent("mus", str(R.string.speed_of_the_connected_mouse), str(R.string.the_camera_and_the_cursor_ctrl), sensMin, sensMax, 10, 100, { live.mouseSpeed }) { live.mouseSpeed = it }

        group = str(R.string.grp_gyro)
        fun gyro() = live.gyroMode != 0
        choice("gyro", str(R.string.gyroscope_aiming), str(R.string.marked_buttons_only_while_a_button), LiveSettings.GYRO_LABELS, 0, { live.gyroMode }) { live.gyroMode = it }
        percent("gys", str(R.string.gyroscope_speed), "", sensMin, sensMax, 10, 100, { live.gyroSens }, { gyro() }) { live.gyroSens = it }
        percent("gysy", str(R.string.gyroscope_speed_up_down), str(R.string.gyroscope_speed_up_down_hint), sensMin, sensMax, 10, 100, { live.gyroSensY }, { gyro() }) { live.gyroSensY = it }
        toggle("gyy", str(R.string.invert_up_down), "", false, { live.gyroInvertY }, { gyro() }) { live.gyroInvertY = it }
        toggle("gyx", str(R.string.invert_left_right), "", false, { live.gyroInvertX }, { gyro() }) { live.gyroInvertX = it }

        group = "HUD"
        add("hud", str(R.string.hud_over_the_game), Control.Action { host.openLibrary(LibraryActivity.TAB_HUD) }, { str(R.string.hud_for_all_games) })
    }

    // ---- start and store

    fun targetLabel(t: MacBundles.LaunchTarget): String =
        t.name + (if (t.main) str(R.string.main) else "") + (if (t.helper) str(R.string.tool) else "")

    private fun launch() {
        group = "Steam"
        // On: the game's Steam library talks to Valve's Steam client (the store's Steam settings download it); off: the game
        // runs offline. A game that bundles the Steam API and whose app id is known.
        add("stm", str(R.string.start_with_steam), Control.Toggle({ null }, { setup.steamMode }) { setup.chooseSteamMode(it) }, {
            str(if (SteamRuntime.installedVersion(activity) != null) R.string.on_the_game_works_through_the else R.string.the_steam_client_is_not_downloaded_2)
        }) { setup.canUseSteamMode() }
        // Its add-ons and language pack are chosen in the Steam tab's window (user, 2026-12-10: an installed game had no way
        // to its add-ons).
        add("dlc", str(R.string.add_ons_and_language_steam), Control.Action { host.openSteamParts() }) { setup.isSteamInstall() }
        // The versions a developer keeps beside the usual one (Steam's "betas").
        fun branches() = SteamStore.games.firstOrNull { it.appId == setup.steamAppId() }?.let { SteamStore.branchesFor(activity, it) }
        add("brn", str(R.string.game_branch), Control.Choice({ branches()?.first.orEmpty().map { SteamStore.label(it) } }, { 0 }, { branches()?.second ?: 0 },
            brief = { i -> branches()?.first?.getOrNull(i)?.let { if (it.name == SteamSession.PUBLIC) SteamStore.label(it) else it.name }.orEmpty() }) { i ->
            branches()?.first?.getOrNull(i)?.let { host.chooseBranch(it) }
        }, { str(R.string.game_branch_note) }) { setup.isSteamInstall() && (branches()?.first?.size ?: 0) > 1 && StoreJob.find("steam", game.storeAppId) == null }
        // Bypasses the ownership check by pretending SteamAPI_Init succeeded.
        toggle("drm", str(R.string.steam_drm_free), str(R.string.on_the_game_believes_steam_is), false, { setup.steamDrmFree }, { setup.hasSteamApi() }) { setup.steamDrmFree = it }

        group = str(R.string.start)
        // A bundle with more than one thing to start (the game and its own launcher, say): which one "Start" opens.
        fun targets() = setup.launchTargets.orEmpty()
        add("tgt", str(R.string.what_to_start), Control.Choice({ listOf(str(R.string.ask_every_time)) + targets().map { targetLabel(it) } }, { 0 },
            { setup.launchTarget.let { saved -> targets().indexOfFirst { it.file.absolutePath == saved } } + 1 }) { i ->
            setup.launchTarget = if (i == 0) null else targets()[i - 1].file.absolutePath
        }) { targets().size > 1 }
        add("opt", str(R.string.launch_options), Control.Field("-windowed", 6, { setup.launchOptions }) { setup.launchOptions = it }, { str(R.string.given_to_this_game_when_it) })
        val preset = GameProfiles.javaOptionsByItself(game.bundleId, GameSetup.DEVICE_RAM_MB)
        add("java", str(R.string.java_options), Control.Field("-Xmx2g", 6, { setup.javaOptions }) { setup.javaOptions = it }, {
            str(R.string.for_the_java_inside_the_game) + if (preset.isEmpty()) "" else " " + str(R.string.this_game_already_starts_with_what, preset)
        }) { setup.isJavaGame }
        // Only for a game that ships the Discord SDK next to its executable (Palworld: libdiscord_partner_sdk.dylib).
        add("dsc", str(R.string.disable_discord_sdk), Control.Toggle({ true }, { setup.discordStub }) { setup.discordStub = it },
            { str(R.string.the_game_s_is_replaced_by, setup.discordSdk ?: "") }) { setup.discordSdk != null }

        // A game from the Mac App Store checks its receipt at start (Apple's scheme: the receipt is signed for the
        // network address of the Mac it was downloaded on) and quits at once when it does not match (exit 173).
        group = "App Store"
        add("mas", str(R.string.mac_s_network_address), Control.Custom { appStore() }, { str(R.string.on_the_mac_the_game_was) }) { setup.isAppStoreGame() }

        // A game from a PC: where it comes from and the phone's cache of it (the same setting as in "Games from a PC").
        group = str(R.string.game_from_a_pc)
        add("net", str(R.string.game_from_a_pc), Control.Custom(bare = true) {
            val host = NetHosts.find(activity, game.netHost)
            LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(0, dp(8), 0, dp(12))
                addView(ui.stat(str(R.string.pc), host?.let { "${it.name} (${it.addr})" } ?: game.netHost, Ui.TEXT))
                addView(ui.stat(str(R.string.cache_folder), GameLibrary.netCacheDir(activity, game.id).absolutePath, Ui.TEXT))
                addView(NetHosts.cacheSizeBlock(activity, ui))
            }
        }) { game.isNet }
    }

    /**
     * A Mac App Store game: whether its receipt is there, and the network address (en0) of the Mac it was downloaded on.
     * The game matches the two at start. Without the address the check fails and the game calls exit(173), which the
     * runtime answers by returning (darwin_crt.cpp): some games go on from there, others stop for good before their first
     * picture (Resident Evil 2, 2026-12-19), so a start without it is allowed but said to be unsure.
     */
    private fun appStore(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        // A game run from a PC: its folder is not readable from here, so there is nothing to say about the receipt.
        if (!game.isNet) {
            val there = File(game.appDir, "Contents/_MASReceipt/receipt").isFile
            addView(ui.body(str(if (there) R.string.app_store_receipt_found else R.string.no_app_store_receipt_contents_masreceipt), if (there) Ui.OK else Ui.WARN))
        }
        val status = ui.body("", Ui.MUTED)
        fun showStatus() {
            val t = setup.macAddress.trim()
            status.text = str(when {
                t.isEmpty() -> R.string.not_set_the_receipt_check_will
                GameSetup.isMacAddress(t) -> R.string.will_be_given_to_the_game
                else -> R.string.not_an_address_six_pairs_of
            })
            status.setTextColor(if (GameSetup.isMacAddress(t)) Ui.MUTED else Ui.WARN)
        }
        val field = ui.input(setup.macAddress).apply { hint = "a4:83:e7:12:34:56" }
        field.onText { setup.macAddress = it.trim(); showStatus(); setup.save() }
        addView(field, ui.full(View(activity), 8))
        showStatus()
        addView(status)
        addView(ui.ghost(str(R.string.copy_the_terminal_command)) {
            (activity.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager)
                .setPrimaryClip(ClipData.newPlainText("macOS command", "networksetup -getmacaddress en0"))
            Toast.makeText(activity, str(R.string.command_copied), Toast.LENGTH_SHORT).show()
        }, ui.full(View(activity), 8))
    }

    // ---- debug

    private fun debugging() {
        val on = { setup.debugMode }
        fun flag(bit: Int, title: Int, text: Int) = toggle("ab$bit", str(title), str(text), false, { setup.abFlags and bit != 0 }, on) {
            setup.abFlags = if (it) setup.abFlags or bit else setup.abFlags and bit.inv()
        }
        group = str(R.string.debug_mode)
        toggle("dbg", str(R.string.apply_debug_settings), str(R.string.off_the_game_starts_clean_with), false, on) { setup.debugMode = it }

        group = str(R.string.logs_and_diagnostics)
        val limits = listOf(0, 15, 30)
        choice("alarm", str(R.string.diagnostic_run), str(R.string.t_15_30_sec_the_game_quits), listOf(str(R.string.no_limit), str(R.string.t_15_s), str(R.string.t_30_s)), 0,
            { limits.indexOf(setup.alarmSec).coerceAtLeast(0) }, on) { setup.alarmSec = limits[it] }
        toggle("perf", str(R.string.performance_diagnostics), str(R.string.frame_gpu_profile_gpu_top_driver), false, { setup.perfDiag }, on) { setup.perfDiag = it }
        toggle("dlog", str(R.string.verbose_debug_logs), str(R.string.mlr_logd_many_more_lines_in), false, { setup.debugLog }, on) { setup.debugLog = it }
        toggle("shd", str(R.string.shader_debugging), str(R.string.air_dump_of_all_stubs_and), false, { setup.shaderDebug }, on) { setup.shaderDebug = it }
        toggle("crumbs", str(R.string.gpu_breadcrumbs), str(R.string.for_gpu_crashes_device_lost_marks), false, { setup.gpuBreadcrumbs }, on) { setup.gpuBreadcrumbs = it }
        toggle("wait", str(R.string.wait_for_shader_compiles), str(R.string.normally_what_the_game_draws_for), false, { live.waitForShaders }, on) { live.waitForShaders = it }
        val splits = listOf(MachlatorJni.SPLIT_DRAWS_AUTO, MachlatorJni.SPLIT_DRAWS_OFF, MachlatorJni.SPLIT_DRAWS_ON)
        choice("split", str(R.string.split_large_indexed_draws), str(R.string.for_device_lost_on_adreno_830), listOf(str(R.string.auto), str(R.string.off_2), str(R.string.on)), 0,
            { splits.indexOf(setup.splitDraws).coerceAtLeast(0) }, on) { setup.splitDraws = splits[it] }

        group = str(R.string.environment_variables)
        add("sw", str(R.string.runtime_switches_2), Control.Action { debug.chooseSwitches() }, { debug.switchesOn().ifEmpty { str(R.string.tap_to_choose_the_runtime_s) } }, shown = on)
        add("env", str(R.string.environment_variables), Control.Field("MACHLATOR_SHADER_AUDIT=1", 8, { setup.envVars }) { setup.envVars = it }, { str(R.string.one_name_value_a_line_set) }, shown = on)
        // An empty field is every switch at its default: what is on by itself has a line only when it was turned off.
        add("env0", str(R.string.reset), Control.Action(danger = true) { setup.envVars = ""; host.changed() }, { str(R.string.empties_the_field_and_puts_every) }) { on() && setup.envVars.isNotBlank() }

        group = "Turnip / ir3"
        add("tu", "TU_DEBUG", Control.Action { debug.chooseTuFlags() },
            { setup.tuDebugString().ifEmpty { str(R.string.tu_debug_not_set) } + ". " + str(R.string.environment_variables_of_the_mesa_turnip) }, shown = on)
        add("tux", str(R.string.extra_tu_debug_flags_comma_separated), Control.Field(str(R.string.e_g_flag1_flag2), 1, { setup.tuDebugExtra }) { setup.tuDebugExtra = it }, shown = on)
        add("tu0", str(R.string.reset), Control.Action(danger = true) { setup.tuFlags.clear(); setup.tuDebugExtra = ""; host.changed() }, { "TU_DEBUG" }) {
            on() && setup.tuDebugString().isNotEmpty()
        }
        val algos = TuDebugFlags.AUTOTUNE_ALGOS
        choice("tune", "TU_AUTOTUNE_ALGO", str(R.string.profiled_times_every_pass_on_the), algos.map { it.name.ifEmpty { "default" } + " — " + it.hint },
            algos.indexOfFirst { it.name.isEmpty() }, { algos.indexOfFirst { it.name == setup.tuAutotune } }, on, { algos[it].name.ifEmpty { "default" } }) { setup.tuAutotune = algos[it].name }
        val ir3 = TuDebugFlags.IR3_DEBUG_OPTIONS
        choice("ir3", "IR3_SHADER_DEBUG", str(R.string.with_a_value_set_a_separate), ir3.map { it.name.ifEmpty { str(R.string.not_set) } + " — " + it.hint },
            ir3.indexOfFirst { it.name.isEmpty() }, { ir3.indexOfFirst { it.name == setup.ir3Debug } }, on, { ir3[it].name.ifEmpty { str(R.string.not_set) } }) { setup.ir3Debug = ir3[it].name }

        // GPU diagnostics and experiments (2026-12-08 clean-up: the old-code-path A/B switches, the thread policy
        // experiments, robustImageAccess off, the object life cycle test and the texture garbage hunt switches were
        // retired; marker files next to the game folder became the switches below).
        group = str(R.string.gpu_diagnostics)
        add("gpunote", str(R.string.gpu_diagnostics), Control.Info, { str(R.string.for_hunting_picture_errors_and_gpu) }, shown = on)
        flag(MachlatorJni.EXP_SYNC_FULL_BLIT, R.string.full_barrier_after_every_copy, R.string.a_full_gpu_barrier_at_every)
        flag(MachlatorJni.EXP_BARRIERS_ALL, R.string.full_barriers_everywhere, R.string.a_full_gpu_barrier_at_every_2)
        flag(MachlatorJni.EXP_ZERO_NEW_TEXTURES, R.string.zero_new_textures, R.string.every_new_color_texture_is_cleared)
        flag(MachlatorJni.EXP_PARALLEL_INLINE, R.string.parallel_passes_without_secondary_buffers, R.string.passes_a_game_records_on_several)
        flag(MachlatorJni.EXP_DRAW_BOUNDS, R.string.draw_bounds_check, R.string.before_every_draw_the_cpu_checks)
        flag(MachlatorJni.EXP_ROBUST_BUFFER, R.string.robustbufferaccess, R.string.out_of_range_vertex_and_buffer)
        flag(MachlatorJni.EXP_NO_UBO_CBUFFERS, R.string.constant_buffers_without_ubos, R.string.system_adreno_driver_only_shaders_read)

        group = str(R.string.experiments)
        flag(MachlatorJni.EXP_RELAXED_MATH, R.string.t_16_bit_maths_in_shaders, R.string.pixel_shaders_count_colours_in_16)
        flag(MachlatorJni.EXP_CPU_PROFILE, R.string.cpu_function_profiler, R.string.writes_to_the_log_every_10)
        flag(MachlatorJni.EXP_APPLE_DRAW_ORDER, R.string.old_draw_order_in_unity_games, R.string.leave_off_for_normal_play_near)
        flag(MachlatorJni.EXP_HEAP_TEXTURES, R.string.textures_in_the_game_s_heap, R.string.saves_memory_in_games_that_keep)
        flag(MachlatorJni.EXP_GAME_MOLTENVK, R.string.vulkan_games_through_their_moltenvk, R.string.leave_off_for_normal_play_a)
        flag(MachlatorJni.EXP_RT_GPU_FAMILY, R.string.report_a_ray_tracing_gpu_apple, R.string.mtldevice_answers_yes_for_gpu_families)
        flag(MachlatorJni.EXP_FREE_DISPLAY_LINK, R.string.old_frame_timer_as_before_0, R.string.leave_off_for_normal_play_frame)
        flag(MachlatorJni.EXP_OLD_THREAD_PLACEMENT, R.string.old_thread_placement_as_before_0, R.string.leave_off_for_normal_play_the)
        flag(MachlatorJni.EXP_OLD_WAKES, R.string.old_wake_up_of_worker_threads, R.string.leave_off_for_normal_play_worker)
        flag(MachlatorJni.EXP_UNCACHED_BUFFERS, R.string.game_buffers_in_uncached_memory_test, R.string.a_test_for_games_whose_frame)
        flag(MachlatorJni.EXP_RAM_8GB, R.string.simulate_an_8_gb_phone, R.string.at_start_the_game_process_takes)
        // "System" = the cores the game may use (all, or the "CPU cores" choice); then this phone's own count and the
        // two below it (the field holds up to 15).
        val top = LiveSettings.CPU_COUNT.coerceAtMost(15)
        val counts = listOf(0) + (0..2).map { top - it }.filter { it >= 1 }
        choice("cpun", str(R.string.cpu_count_told_to_the_game), "", listOf(str(R.string.system)) + counts.drop(1).map { it.toString() }, 0,
            { counts.indexOf((setup.abFlags and MachlatorJni.EXP_CPU_COUNT_MASK) ushr MachlatorJni.EXP_CPU_COUNT_SHIFT).coerceAtLeast(0) }, on) {
            setup.abFlags = (setup.abFlags and MachlatorJni.EXP_CPU_COUNT_MASK.inv()) or (counts[it] shl MachlatorJni.EXP_CPU_COUNT_SHIFT)
        }
    }

    // ---- logs

    private fun logs() {
        group = ""
        add("log", str(R.string.run_log), Control.Custom(bare = true) { host.log() })
        group = str(R.string.device)
        add("dev", str(R.string.device), Control.Custom(bare = true) {
            LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(0, dp(8), 0, dp(10))
                val version = runCatching { activity.packageManager.getPackageInfo(activity.packageName, 0).versionName }.getOrNull() ?: "?"
                addView(ui.stat(str(R.string.version), version, Ui.TEXT))
                addView(ui.stat(str(R.string.package_text), activity.packageName, Ui.TEXT))
                addView(ui.stat(str(R.string.device), "${Build.MANUFACTURER} ${Build.MODEL}", Ui.TEXT))
                addView(ui.stat("Android", "${Build.VERSION.RELEASE} (SDK ${Build.VERSION.SDK_INT})", Ui.TEXT))
                addView(ui.stat("SoC", SocNames.display(), Ui.TEXT))
                addView(ui.stat("CPU", LiveSettings.coreClassesText(), Ui.TEXT))
                if (GameSetup.DEVICE_RAM_MB > 0)
                    addView(ui.stat("RAM", String.format(Locale.US, str(R.string.size_gb), GameSetup.DEVICE_RAM_MB / 1024.0), Ui.TEXT))
            }
        })
    }
}
