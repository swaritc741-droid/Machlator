package com.K1rAQu.Machlator

import kotlin.math.abs

// The in-game overlay (the panel behind the gear) as data: which sections it has, what stands in each and in what
// order, what needs a restart, the choices of the picture's selects, how the sheet answers a swipe. Nothing here uses an Android
// class: GameSettingsPanel and the Overlay*Page files only draw what this file describes, and the PC test
// (tests/test_overlay) runs it as it is; the only outside names are str() and R.string (strings.xml; the test
// compiles them from tools/launcher_strings.py).

/**
 * The destinations of the overlay's rail, in the order they are shown. The HUD has a section of its own again since
 * 2026-12-22 (owner: it has very many settings); from 2026-12-10 to then it stood on the first page.
 */
enum class OverlaySection { GAME, HUD, PICTURE, PERFORMANCE, CONTROLS, GAME_GRAPHICS, DEBUG }

/** The frame generation select's choices (user, 2026-12-10; NFRU since 2026-12-26). */
enum class FrameGenChoice(val label: String) {
    OFF(""), LSFG("LSFG"), FSR("FSR 3.1"), NFRU("NFRU");

    /** nativeSetFrameGenEngine's number (LiveSettings.fgEngine). */
    val engine: Int get() = when (this) { FSR -> 1; NFRU -> 2; else -> 0 }
    /** Made by the runtime from the game's motion vectors: the same options, one frame per game frame. */
    val fromVectors: Boolean get() = this == FSR || this == NFRU
    /** The runtime has passes that repair its frames (LiveSettings.fgRepair). */
    val repairable: Boolean get() = this == LSFG || this == FSR
}

/** The shape of the screen the game gets (LiveSettings.aspectMode): the stored values and what the choices do with them. */
object ScreenShape {
    const val RATIO_16_9 = 0
    const val SCREEN = 1
    const val RATIO_21_9 = 2
    const val RATIO_16_10 = 3
    const val RATIO_4_3 = 4

    /** The launcher's list: the screen's own shape first. */
    val ORDER = listOf(SCREEN, RATIO_16_9, RATIO_21_9, RATIO_16_10, RATIO_4_3)

    /** What the runtime does with a picture of another shape than the screen (nativeSetScreenFill). */
    const val FILL_BARS = 0
    const val FILL_CROP = 1
    const val FILL_STRETCH = 2

    fun fill(mode: Int, stretch: Boolean): Int = if (mode != SCREEN) FILL_BARS else if (stretch) FILL_STRETCH else FILL_CROP

    /** The game's "full screen" switch: off gives back [launched], the shape the game was started with. */
    fun forFullScreen(on: Boolean, launched: Int): Int = when {
        on -> SCREEN
        launched == SCREEN -> RATIO_16_9
        else -> launched
    }
}

/** When a change of a setting takes effect. */
enum class OverlayApply {
    /** At once, while the game runs. */
    LIVE,
    /** At once if the game picks it up; otherwise at its next start. */
    MAYBE_NEXT_START,
    /** Only at the next start of the game (chosen in the launcher, or needs something the launcher hands over). */
    NEXT_START,
}

/** What this run of the game was started with: decides what the overlay offers and what it only reports. */
class OverlayFacts(
    val profileId: String = "",
    /** Frame generation (LSFG) can be switched in this run: the launcher passed a Lossless.dll. */
    val frameGenLaunched: Boolean = false,
    /** The phone has an NPU that NFRU may run on / and the files for it are installed (Components). */
    val npu: Boolean = false,
    val nfruReady: Boolean = false,
    /** The shader warm-up run: no game picture. */
    val warmupRun: Boolean = false,
    /** Follows the aspect ratio chosen while the game runs (GameActivity.applyAspect). */
    var renderWidth: Int = 0,
    val renderHeight: Int = 0,
    /** The shape the game was started with (ScreenShape): what "full screen" off goes back to. */
    val launchedAspect: Int = ScreenShape.RATIO_16_9,
    /** The Vulkan driver's library name, "" = the system driver. */
    val driver: String = "",
    /** Memory the game is told the machine has, MiB; 0 = the phone's own. */
    val gameRamMb: Int = 0,
    val version: String = "",
    val logPath: String = "",
    val gameName: String = "",
    /** The launcher's debug mode is on for this run: Debug-only tools (frame probe, FSR 4) are offered. */
    val debugMode: Boolean = false,
    /** The launcher searched the game's files for MetalFX (MetalFxProbe); false = not yet. */
    val mfxKnown: Boolean = false,
    /** The game's files name a MetalFX upscaler. It may still never use it (an engine's code). */
    val mfxNamed: Boolean = false,
    /**
     * The game has run its MetalFX upscaler, in an earlier run or in this one (then GameActivity sets it on the way): the
     * choice of its implementation and FSR 3.1 frame generation are offered.
     */
    var mfxUpscaler: Boolean = false,
    /** The game has MetalFX frame generation: the choice of its generator is offered. */
    val mfxFrameGen: Boolean = false,
)

/**
 * One block of the overlay: a setting, a group of settings that belong together, an action or a fact about the run.
 * [id] names the view that draws it (the builders of the Overlay*Page files).
 */
class OverlayItem(
    val id: String,
    val section: OverlaySection,
    private val applies: OverlayApply = OverlayApply.LIVE,
    /** Shown in this run at all. */
    val shown: (OverlayFacts) -> Boolean = { true },
    /** Its own rule for when a change takes effect (frame generation depends on how the game was started). */
    private val appliesBy: ((OverlayFacts) -> OverlayApply)? = null,
) {
    fun apply(f: OverlayFacts): OverlayApply = appliesBy?.invoke(f) ?: applies
}

object OverlayModel {

    private val G = OverlaySection.GAME
    private val H = OverlaySection.HUD
    private val P = OverlaySection.PICTURE
    private val F = OverlaySection.PERFORMANCE
    private val C = OverlaySection.CONTROLS
    private val X = OverlaySection.GAME_GRAPHICS
    private val D = OverlaySection.DEBUG

    /**
     * Everything the overlay holds, section by section, in the order it is shown. Every page is one block of rows
     * (title, a line under it, the control at the right); an item may draw more than one row. Nothing is offered twice
     * (user, 2026-12-10: the first page's copies of the frame limit, the HUD and the controls are gone), and the facts
     * of the run (render size, driver, memory) are in Debug → "This run" only.
     */
    val ITEMS: List<OverlayItem> = listOf(
        // The game: the video recorder (user, 2026-12-19: the frames as they are shown, generated ones included) and how
        // this panel behaves.
        OverlayItem("record", G, shown = { !it.warmupRun }),
        OverlayItem("panel", G),
        // The HUD over the game: what it says, then how it looks and where it stands.
        OverlayItem("hud_mode", H),
        OverlayItem("hud_place", H),
        // The picture. The upscaler: the implementation of the game's MetalFX upscaler once the game has run it, until
        // then the present-time FSR 1 / SGSR 1 (user, 2026-12-10 and 2026-12-14).
        OverlayItem("upscaler", P),
        // Live in any run that shows the game.
        OverlayItem("frame_gen", P, appliesBy = { if (it.warmupRun) OverlayApply.NEXT_START else OverlayApply.LIVE }),
        // The generator of the game's MetalFX frame generation: only a game that has it.
        OverlayItem("game_fg", P, shown = { it.mfxFrameGen }),
        OverlayItem("fps_limit", P),
        // The refresh rate the game is told: read by the game once, at its start.
        OverlayItem("screen_rate", P, OverlayApply.NEXT_START),
        // Full screen, at once in every game: the runtime fills the screen with the picture of one that does not follow.
        OverlayItem("widescreen", P),
        // HDR output (off by default, user 2026-12-12): live; the game may need its own HDR menu or a restart to use it.
        OverlayItem("hdr", P),
        // Performance.
        OverlayItem("gpu_turbo", F),
        OverlayItem("adpf", F),
        OverlayItem("latency", F),
        OverlayItem("thermal", F),
        OverlayItem("cpu_cores", F),
        // Touch controls.
        OverlayItem("layout", C),
        OverlayItem("controls_show", C),
        // What a controller is in the game: itself, or a mouse and keys where the game does not read controllers.
        OverlayItem("pad_mode", C),
        OverlayItem("look", C),
        OverlayItem("haptics", C),
        OverlayItem("gyro", C),
        // The game engine's own switches: only the game they were measured in has them. A game whose profile is about
        // something else than its picture names the page after the profile (title).
        OverlayItem("own_gamepad", X, shown = { GameProfiles.hasOwnGamepadSwitch(it.profileId) }),
        OverlayItem("gfx_groups", X, shown = { GameProfiles.hasGraphicsGroups(it.profileId) }),
        OverlayItem("population", X, shown = { GameProfiles.hasPopulation(it.profileId) }),
        // Service things.
        OverlayItem("hud_pipelines", D),
        OverlayItem("wait_for_shaders", D, shown = { it.debugMode }),
        // The frame probe works only with performance diagnostics or shader debugging (runtime): debug mode only.
        OverlayItem("frame_probe", D, shown = { it.debugMode }),
        OverlayItem("log_tail", D),
        OverlayItem("run_info", D),
    )

    /**
     * What the panel of builds up to 0.1.107 offered, under today's ids: none of it may go missing (the PC test
     * checks). "Back to the game" and "Quit" are the rail's close and exit buttons since 2026-12-10.
     */
    val LEGACY_IDS: List<String> = listOf("upscaler", "widescreen", "fps_limit", "latency", "frame_gen", "game_fg", "gpu_turbo",
        "adpf", "cpu_cores", "layout", "look", "controls_show", "haptics", "gyro", "hud_mode", "hud_place", "gfx_groups",
        "population", "frame_probe")

    /**
     * The choices of the frame generation select, in order (user, 2026-12-10): off, LSFG, and FSR 3.1 only for a game
     * that has run its MetalFX upscaler (FSR 3.1 needs its motion vectors); NFRU for such a game on a phone with an NPU.
     */
    fun frameGenChoices(f: OverlayFacts): List<FrameGenChoice> =
        FrameGenChoice.values().filter { (!it.fromVectors || f.mfxUpscaler) && (it != FrameGenChoice.NFRU || f.npu) }

    /**
     * LSFG can be chosen only in a run that got a Lossless.dll from the launcher, NFRU with its files; otherwise they are
     * shown greyed out.
     */
    fun frameGenEnabled(c: FrameGenChoice, f: OverlayFacts): Boolean = when (c) {
        FrameGenChoice.LSFG -> f.frameGenLaunched
        FrameGenChoice.NFRU -> f.nfruReady
        else -> true
    }

    /**
     * What the select shows for the stored values: off, or the engine (an FSR 3.1 this game cannot run reads as LSFG, an NFRU
     * this phone cannot run as FSR 3.1, which the runtime then takes).
     */
    fun frameGenChoice(frameGen: Int, engine: Int, f: OverlayFacts): FrameGenChoice = when {
        frameGen == 0 -> FrameGenChoice.OFF
        !f.mfxUpscaler || engine == FrameGenChoice.LSFG.engine -> FrameGenChoice.LSFG
        engine == FrameGenChoice.NFRU.engine && f.npu -> FrameGenChoice.NFRU
        else -> FrameGenChoice.FSR
    }

    /**
     * The upscaler select (user, 2026-12-10): a game that runs a MetalFX upscaler chooses its implementation
     * (MtlfxUpscaler.choices); any other game the present-time spatial upscalers, which are not offered beside MetalFX.
     */
    fun spatialUpscalers(f: OverlayFacts): Boolean = !f.mfxUpscaler
    fun items(section: OverlaySection, f: OverlayFacts): List<OverlayItem> = ITEMS.filter { it.section == section && it.shown(f) }

    /** The sections that have something to show in this run. */
    fun sections(f: OverlayFacts): List<OverlaySection> = OverlaySection.values().filter { items(it, f).isNotEmpty() }

    fun title(s: OverlaySection, f: OverlayFacts = OverlayFacts()): String = when (s) {
        OverlaySection.GAME -> str(R.string.game_2)
        OverlaySection.HUD -> "HUD"
        OverlaySection.PICTURE -> str(R.string.picture_2)
        OverlaySection.PERFORMANCE -> str(R.string.performance)
        OverlaySection.CONTROLS -> str(R.string.controls)
        OverlaySection.GAME_GRAPHICS -> if (GameProfiles.graphicsPageIsProfile(f.profileId)) str(R.string.game_profile)
            else str(R.string.game_graphics)
        OverlaySection.DEBUG -> str(R.string.debug)
    }

    /** The name under a section's icon on the rail: one short word. */
    fun railTitle(s: OverlaySection, f: OverlayFacts = OverlayFacts()): String = when (s) {
        OverlaySection.PICTURE -> str(R.string.picture)
        OverlaySection.PERFORMANCE -> str(R.string.speed)
        OverlaySection.GAME_GRAPHICS -> if (GameProfiles.graphicsPageIsProfile(f.profileId)) str(R.string.profile)
            else str(R.string.graphics)
        else -> title(s)
    }

    /** The mark on a block whose change does not (or may not) take effect while the game runs; "" = it does. */
    fun applyLabel(a: OverlayApply): String = when (a) {
        OverlayApply.LIVE -> ""
        OverlayApply.MAYBE_NEXT_START -> str(R.string.may_need_a_restart)
        OverlayApply.NEXT_START -> str(R.string.after_a_restart)
    }

    /**
     * What the frames on the screen go through at the moment, from MachlatorJni.nativeGetPictureState: the size the game draws
     * its scene at (where it can be told), its frame, and who enlarged that. Null before the first frame.
     */
    fun pictureLine(s: IntArray): String? {
        val (by, fw, fh, sw, sh) = s
        val cw = s[5]
        val ch = s[6]
        if (fw <= 0 || fh <= 0) return null
        val frame = "$fw×$fh"
        val shown = when {
            by != 0 -> (if (by == 1) "FSR 1" else "SGSR 1") + " → $sw×$sh"
            sw > fw || sh > fh -> str(R.string.plain_stretching, sw, sh)
            else -> str(R.string.stretched_by_the_phone)
        }
        val now = str(R.string.now)
        if (cw <= 0 || ch <= 0) return now + str(R.string.frame) + " $frame, $shown."
        val scene = now + str(R.string.scene) + " $cw×$ch, " + str(R.string.frame) + " $frame, $shown."
        if (cw * 50L >= fw * 49L) return scene
        return scene + " " + str(R.string.the_game_itself_draws_the_scene)
    }

    /** "1920×1080 (16:9)" for the run's render size; the aspect is named when it is a common one. */
    fun resolutionText(w: Int, h: Int): String {
        if (w <= 0 || h <= 0) return "—"
        val r = w.toDouble() / h
        val aspect = when {
            abs(r - 16.0 / 9.0) < 0.02 -> " (16:9)"
            abs(r - 4.0 / 3.0) < 0.02 -> " (4:3)"
            r > 16.0 / 9.0 + 0.02 -> String.format(java.util.Locale.US, " (%.1f:9)", r * 9.0)
            else -> ""
        }
        return "$w×$h$aspect"
    }

    /** An engine preset's stored name ("OFF", "ULTRA", "ВЫКЛ") as it is shown: sentence case, like every other label. */
    fun sentenceCase(label: String): String {
        if (label.isEmpty() || label.any { it.isLowerCase() }) return label
        return label.substring(0, 1) + label.substring(1).lowercase()
    }

    /** A page this wide (dp) splits its block into two columns (a tablet's wider sheet). */
    const val TWO_COLUMNS_DP = 560
}

/**
 * The overlay's own settings, kept with the game's live settings (LiveSettings reads and writes them through the two
 * functions here, so the keys and their reading are tested without Android).
 */
class OverlayPrefs {
    /**
     * While the panel is open the game is told its window lost the focus (what it is told when the app goes to the
     * background): a game that pauses by itself then pauses. Off by default: the game keeps running behind the panel,
     * as it always did.
     */
    var pauseOnOpen = false
    /**
     * While the game's screen is hidden (another app, the phone's screen off) the game stands still instead of going on
     * without sound (GameActivity.applyHidden). Off by default: standing still ends an online session and stops a load.
     */
    var stillWhenHidden = false
    /** The panel stands at the left edge of the screen instead of the right. */
    var leftSide = false

    fun read(get: (String) -> String?) {
        pauseOnOpen = get(K_PAUSE)?.trim() == "true"
        stillWhenHidden = get(K_STILL)?.trim() == "true"
        leftSide = get(K_SIDE)?.trim() == SIDE_LEFT
    }

    fun write(put: (String, String) -> Unit) {
        put(K_PAUSE, pauseOnOpen.toString())
        put(K_STILL, stillWhenHidden.toString())
        put(K_SIDE, if (leftSide) SIDE_LEFT else SIDE_RIGHT)
    }

    companion object {
        const val K_PAUSE = "overlay_pause"
        const val K_STILL = "overlay_still_when_hidden"
        const val K_SIDE = "overlay_side"
        const val SIDE_LEFT = "left"
        const val SIDE_RIGHT = "right"
    }
}

/** What the open overlay remembers while the game runs: the section on screen and what was unfolded. */
class OverlayState {
    var section = OverlaySection.GAME
        private set
    /** Ids of unfolded explanations and debug blocks. */
    val unfolded = HashSet<String>()

    /** The section to show: the remembered one, or the first when this run does not have it. */
    fun current(available: List<OverlaySection>): OverlaySection =
        if (section in available) section else available.firstOrNull() ?: OverlaySection.GAME

    fun select(s: OverlaySection, available: List<OverlaySection>): OverlaySection {
        if (s in available) section = s
        return current(available)
    }

    fun fold(id: String, open: Boolean) {
        if (open) unfolded += id else unfolded -= id
    }
}

/**
 * An action that takes two taps in a row (quit the game, reset a layout): the first arms it for [windowMs], the
 * second within that time confirms. Time is passed in, so the rule is the same on the phone and in the test.
 */
class ConfirmTap(private val windowMs: Long = 3000L) {
    private var armedAt = Long.MIN_VALUE

    fun armed(nowMs: Long): Boolean = armedAt != Long.MIN_VALUE && nowMs - armedAt in 0 until windowMs

    /** True: this tap confirms. False: it armed the action (again). */
    fun tap(nowMs: Long): Boolean {
        if (armed(nowMs)) {
            armedAt = Long.MIN_VALUE
            return true
        }
        armedAt = nowMs
        return false
    }

    /** Disarms (the panel closed while armed). */
    fun reset() {
        armedAt = Long.MIN_VALUE
    }
}

/** The overlay's sheet: its width, and how a horizontal drag moves and closes it. */
object OverlayGesture {
    /** The sheet's width for a screen [screenDp] wide: over half of it at most, so the game stays in view. */
    fun sheetWidthDp(screenDp: Int): Int =
        // A tablet (1100 dp and wider) gets a sheet that holds two columns of settings; still at most 55 % of the screen.
        if (screenDp >= 1100) minOf(760, (screenDp * 0.55f).toInt())
        else minOf(470, (screenDp * 0.55f).toInt()).coerceAtLeast(300).coerceAtMost(screenDp)

    /**
     * A finger moved by ([dx], [dy]) since it came down: does it start dragging the sheet shut? [dir] is the way out:
     * +1 for a sheet at the right edge, -1 at the left. Twice the touch slop, clearly sideways: a slider or a switch
     * under the finger takes its own drag first, the page's scroll takes a vertical one.
     */
    fun starts(dx: Float, dy: Float, slop: Float, dir: Float): Boolean = dx * dir > slop * 2f && abs(dx) > abs(dy) * 1.5f

    /** How far out the sheet is for a drag of [dx]: never past its closed place, never inwards of its open one. */
    fun offset(dx: Float, dir: Float, width: Float): Float = (dx * dir).coerceIn(0f, width)

    /** The finger left with the sheet [offset] out, moving [velocity] px/s outwards: shut it, or let it spring back. */
    fun closes(offset: Float, velocity: Float, width: Float, flingMin: Float): Boolean =
        velocity > flingMin || (offset > width / 3f && velocity > -flingMin)
}
