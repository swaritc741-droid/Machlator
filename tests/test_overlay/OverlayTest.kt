// PC test of the in-game overlay's model (OverlayModel.kt): the sections and what stands in each, what needs a
// restart, the choices of the upscaler, frame generation and HUD selects, the panel's own settings and their keys, the two-tap confirmation, the swipe that shuts
// the sheet, the implementations of the game's MetalFX upscaler (MtlfxUpscaler.kt) and when they are offered
// (MetalFxProbe.kt). Compiled with those files by run_overlay_test.py; no Android class is involved.
package com.K1rAQu.Machlator

import java.io.File
import kotlin.system.exitProcess

/** The launcher's texts come from strings.xml (R.kt and str() of tools/launcher_strings.py); either language here. */
var russian: Boolean
    get() = stringsLanguage == "ru"
    set(v) { stringsLanguage = if (v) "ru" else "en" }

private var failed = 0
private var passed = 0

private fun check(ok: Boolean, what: String) {
    if (ok) passed++ else {
        failed++
        println("FAIL: $what")
    }
}

private fun <T> eq(got: T, want: T, what: String) = check(got == want, "$what: got $got, want $want")

private val CP2077 = OverlayFacts(profileId = "cp2077", frameGenLaunched = true, renderWidth = 1920, renderHeight = 1080,
    driver = "libvulkan_freedreno.so", gameRamMb = 16384, version = "0.1.107", logPath = "/sdcard/x/machlator.log", gameName = "Cyberpunk 2077",
    mfxKnown = true, mfxUpscaler = true, mfxFrameGen = true)
private val OTHER = OverlayFacts(profileId = "", frameGenLaunched = false, renderWidth = 2400, renderHeight = 1080)

private fun testCatalogue() {
    val ids = OverlayModel.ITEMS.map { it.id }
    eq(ids.size, ids.toSet().size, "every block has its own id")
    for (id in OverlayModel.LEGACY_IDS) check(id in ids, "nothing the old panel offered is lost: $id")
    // Every section of a full run has something in it, and the order on the rail is the order of the enum.
    eq(OverlayModel.sections(CP2077), OverlaySection.values().toList(), "a game with a profile has every section")
    for (s in OverlaySection.values()) check(OverlayModel.items(s, CP2077).isNotEmpty(), "section $s is not empty")
    // The engine's presets belong to the game they were measured in.
    check(OverlaySection.GAME_GRAPHICS !in OverlayModel.sections(OTHER), "another game has no engine presets")
    // Path of Exile's profile is about its controller support: the page has that switch alone and its own name. The second
    // game's has two graphics settings below it.
    val poe2 = OverlayFacts(profileId = GameProfiles.POE2)
    eq(OverlayModel.items(OverlaySection.GAME_GRAPHICS, poe2).map { it.id }, listOf("own_gamepad", "gfx_groups"), "Path of Exile 2's profile page")
    check(GameProfiles.hasSettings(GameProfiles.POE) && GameProfiles.hasSettings(GameProfiles.PALWORLD) && !GameProfiles.hasSettings(""), "who has a profile section")
    val shadows = OverlayFacts(profileId = GameProfiles.ACSHADOWS)
    eq(OverlayModel.items(OverlaySection.GAME_GRAPHICS, shadows).map { it.id }, listOf("gfx_groups"), "the profile page of Assassin's Creed Shadows")
    val stranding = OverlayFacts(profileId = GameProfiles.DEATHSTRANDING)
    eq(OverlayModel.items(OverlaySection.GAME_GRAPHICS, stranding).map { it.id }, listOf("gfx_groups"), "the profile page of Death Stranding")
    eq(OverlayModel.title(OverlaySection.GAME_GRAPHICS, stranding), OverlayModel.title(OverlaySection.GAME_GRAPHICS, shadows), "it is named after the profile too")
    val poe = OverlayFacts(profileId = GameProfiles.POE)
    eq(OverlayModel.items(OverlaySection.GAME_GRAPHICS, poe).map { it.id }, listOf("own_gamepad"), "Path of Exile's profile page")
    eq(OverlayModel.ITEMS.first { it.id == "own_gamepad" }.apply(poe), OverlayApply.LIVE, "its switch works while the game runs")
    check(OverlayModel.items(OverlaySection.GAME_GRAPHICS, CP2077).none { it.id == "own_gamepad" }, "another profile does not have it")
    for (ru in listOf(false, true)) {
        russian = ru
        check(OverlayModel.title(OverlaySection.GAME_GRAPHICS, poe) != OverlayModel.title(OverlaySection.GAME_GRAPHICS, CP2077), "the page is named after the profile")
        check(OverlayModel.railTitle(OverlaySection.GAME_GRAPHICS, poe).length <= 10, "its name on the rail is short")
    }
    russian = false
    check(OverlayModel.items(OverlaySection.CONTROLS, OTHER).any { it.id == "pad_mode" }, "every game has the choice of what a controller is")
    eq(OverlayModel.sections(OTHER).first(), OverlaySection.GAME, "the panel opens on the game page")
    eq(OverlayModel.sections(OTHER).last(), OverlaySection.DEBUG, "debug is the last section")
    // 2026-12-10: the way back and out are the rail's buttons, the HUD is on the game page, nothing is offered twice.
    val ids0 = OverlayModel.ITEMS.map { it.id }
    check("resume" !in ids0 && "quit" !in ids0, "back to the game and quit are rail buttons, not page items")
    check(ids0.none { it.startsWith("quick_") }, "no quick copies of other pages' settings")
    eq(ids0.count { it == "fps_limit" }, 1, "the frame limit once")
    eq(ids0.indexOf("screen_rate"), ids0.indexOf("fps_limit") + 1, "the screen rate for the game stands under the frame limit")
    val game = OverlayModel.items(OverlaySection.GAME, OTHER).map { it.id }
    eq(game, listOf("record", "panel"), "the game page: the recorder and the panel")
    eq(OverlayModel.items(OverlaySection.HUD, OTHER).map { it.id }, listOf("hud_mode", "hud_place"), "the HUD has a page of its own")
    eq(OverlayModel.sections(OTHER).indexOf(OverlaySection.HUD), 1, "next to the game's")
    // Service things are on the debug page and nowhere else.
    eq(OverlayModel.ITEMS.first { it.id == "frame_probe" }.section, OverlaySection.DEBUG, "the frame probe is a debug thing")
    eq(OverlayModel.ITEMS.first { it.id == "hud_pipelines" }.section, OverlaySection.DEBUG, "the HUD's pipelines are switched in debug")
    check(OverlayModel.items(OverlaySection.GAME, CP2077).none { it.id == "frame_probe" }, "and is not among the game's actions")
    // The run's facts live in Debug → This run only.
    check(ids0.none { it in listOf("game_ram", "driver", "resolution") }, "no separate fact blocks")
    // 0.2.26: the frame probe is a debugging tool, offered only while the launcher's debug mode is on.
    check(OverlayModel.items(OverlaySection.DEBUG, OTHER).none { it.id == "frame_probe" }, "no frame probe outside debug mode")
    check(OverlayModel.ITEMS.filter { it.id == "wait_for_shaders" }.all { it.section == OverlaySection.DEBUG } &&
        OverlayModel.items(OverlaySection.DEBUG, OTHER).none { it.id == "wait_for_shaders" } &&
        OverlayModel.items(OverlaySection.DEBUG, OverlayFacts(debugMode = true)).any { it.id == "wait_for_shaders" },
        "waiting for shader compiles is offered in debug mode only")
    check(OverlayModel.items(OverlaySection.DEBUG, OverlayFacts(debugMode = true)).any { it.id == "frame_probe" }, "frame probe in debug mode")
    // The upscaler row is always there (MetalFX's implementation or FSR 1 / SGSR 1); the generator only with MetalFX FG.
    val pic = { f: OverlayFacts -> OverlayModel.items(OverlaySection.PICTURE, f).map { it.id } }
    check("upscaler" in pic(OTHER) && "upscaler" in pic(OverlayFacts(mfxKnown = true, mfxUpscaler = true)), "the upscaler row always")
    check("game_fg" !in pic(OTHER), "no generator choice while the game's MetalFX is unknown")
    check("game_fg" !in pic(OverlayFacts(mfxKnown = true, mfxUpscaler = true)), "no generator choice without MetalFX frame generation")
    check("game_fg" in pic(OverlayFacts(mfxKnown = true, mfxFrameGen = true)), "the generator choice with it")
    check("frame_gen" in pic(OTHER) && "widescreen" in pic(OTHER), "frame generation and the aspect are always there")
}

private fun testChoices() {
    val mfx = OverlayFacts(mfxKnown = true, mfxUpscaler = true, frameGenLaunched = true)
    val plain = OverlayFacts(mfxKnown = true)
    // Spatial upscalers only where MetalFX is not.
    check(!OverlayModel.spatialUpscalers(mfx), "a MetalFX game chooses MetalFX's implementation")
    check(OverlayModel.spatialUpscalers(plain), "another game gets FSR 1 / SGSR 1")
    // 2026-12-14: an engine's MetalFX code in the files is not enough, the game must have run it; the first pass seen in
    // a run brings the choices while the panel is in use.
    val named = OverlayFacts(mfxKnown = true, mfxNamed = true, frameGenLaunched = true)
    check(OverlayModel.spatialUpscalers(named), "MetalFX only named in the files: FSR 1 / SGSR 1")
    eq(OverlayModel.frameGenChoices(named), listOf(FrameGenChoice.OFF, FrameGenChoice.LSFG), "and no FSR 3.1 frame generation")
    eq(OverlayModel.frameGenChoice(2, 1, named), FrameGenChoice.LSFG, "a saved FSR 3.1 reads as LSFG until then")
    named.mfxUpscaler = true
    check(!OverlayModel.spatialUpscalers(named), "once it ran: MetalFX's implementation")
    eq(OverlayModel.frameGenChoice(2, 1, named), FrameGenChoice.FSR, "and the saved FSR 3.1 is back")
    // Frame generation: FSR 3.1 only with a MetalFX upscaler; LSFG greyed out without a Lossless.dll.
    eq(OverlayModel.frameGenChoices(mfx), listOf(FrameGenChoice.OFF, FrameGenChoice.LSFG, FrameGenChoice.FSR), "all three with MetalFX")
    eq(OverlayModel.frameGenChoices(plain), listOf(FrameGenChoice.OFF, FrameGenChoice.LSFG), "no FSR 3.1 without MetalFX")
    check(OverlayModel.frameGenEnabled(FrameGenChoice.LSFG, mfx), "LSFG with a Lossless.dll")
    check(!OverlayModel.frameGenEnabled(FrameGenChoice.LSFG, plain), "LSFG greyed out without one")
    check(OverlayModel.frameGenEnabled(FrameGenChoice.OFF, plain) && OverlayModel.frameGenEnabled(FrameGenChoice.FSR, mfx), "off and FSR always")
    eq(OverlayModel.frameGenChoice(0, 1, mfx), FrameGenChoice.OFF, "multiplier 0 is off")
    eq(OverlayModel.frameGenChoice(2, 1, mfx), FrameGenChoice.FSR, "FSR engine reads as FSR")
    eq(OverlayModel.frameGenChoice(2, 1, plain), FrameGenChoice.LSFG, "an FSR this game cannot run reads as LSFG")
    eq(OverlayModel.frameGenChoice(3, 0, mfx), FrameGenChoice.LSFG, "the LSFG engine")
    // NFRU: the same games, on a phone with an NPU; greyed out without its files.
    val npu = OverlayFacts(mfxKnown = true, mfxUpscaler = true, npu = true)
    eq(OverlayModel.frameGenChoices(npu), FrameGenChoice.values().toList(), "NFRU with MetalFX and an NPU")
    eq(OverlayModel.frameGenChoices(OverlayFacts(npu = true)), listOf(FrameGenChoice.OFF, FrameGenChoice.LSFG), "no NFRU without MetalFX")
    check(!OverlayModel.frameGenEnabled(FrameGenChoice.NFRU, npu), "NFRU greyed out without its files")
    check(OverlayModel.frameGenEnabled(FrameGenChoice.NFRU, OverlayFacts(mfxUpscaler = true, npu = true, nfruReady = true)), "NFRU with them")
    eq(OverlayModel.frameGenChoice(2, 2, npu), FrameGenChoice.NFRU, "the NFRU engine")
    eq(OverlayModel.frameGenChoice(2, 2, mfx), FrameGenChoice.FSR, "without an NPU it reads as what runs then")
    eq(OverlayModel.frameGenChoice(2, 2, plain), FrameGenChoice.LSFG, "and without MetalFX as LSFG")
    for (c in FrameGenChoice.values().drop(1)) eq(OverlayModel.frameGenChoice(2, c.engine, npu), c, "the number of ${c.label}")
}

/** Where the HUD stands (HudPlace.kt) on a screen 2400 x 1080 with 28 and 16 pixels kept free at the edges. */
private fun testHudPlace() {
    fun x(share: Int, card: Int) = HudPlace.at(share, 2400, card, 28)
    eq((0..5).map { HudPlace.ofCorner(it) }, listOf(0 to 0, 500 to 0, 1000 to 0, 0 to 1000, 500 to 1000, 1000 to 1000), "the six old places")
    eq(HudPlace.ofCorner(9), 1000 to 1000, "a stored place that never was")
    eq(listOf(0, 500, 1000).map { x(it, 400) }, listOf(28, 1000, 1972), "left, middle and right")
    for (card in listOf(1, 400, 1200, 2300, 2400, 3000)) for (share in 0..1000 step 50) {
        val at = x(share, card)
        check(at >= 28 && (card > 2400 - 56 || at + card <= 2400 - 28), "a card of $card at $share is on the screen whole")
        if (card <= 1200) eq(HudPlace.share(at, 2400, card, 28), share, "a card of $card stands where its share says")
    }
    eq(HudPlace.share(500, 2400, 2400, 28), 0, "no room: no share")
    eq(HudPlace.share(-50, 2400, 400, 28), 0, "beyond the edge")
    eq(listOf(0, 30, 36, 480, 530, 540, 970).map { HudPlace.settle(it, middle = true) }, listOf(0, 0, 36, 500, 500, 540, 1000), "the edges and the middle draw it")
    eq(HudPlace.settle(480, middle = false), 480, "the middle of the height does not")
    // The panel at the right takes 1400..2400, at the left 0..1000.
    fun clear(at: Int, from: Int, to: Int) = HudPlace.clear(at, 2400, 400, 28, from, to)
    eq(clear(1972, 0, 0), 1972, "no panel")
    eq(clear(28, 1400, 2400), 28, "clear of the panel already")
    eq(clear(1972, 1400, 2400), 972, "out from under a panel at the right")
    eq(clear(990, 1400, 2400), 972, "and not close against it")
    eq(clear(28, 0, 1000), 1028, "out from under a panel at the left")
    eq(HudPlace.clear(28, 2400, 1600, 28, 0, 1000), 800, "no room beside it: at the screen's edge")
    // Its menu, 600 x 460.
    fun menu(l: Int, t: Int, r: Int, b: Int) = HudPlace.beside(l, t, r, b, 600, 460, 2400, 1080, 20, 16)
    eq(menu(28, 16, 428, 100), 20 to 116, "under a card at the top")
    eq(menu(1972, 980, 2372, 1064), 1780 to 504, "over a card at the foot")
    eq(menu(1000, 460, 1400, 600), 1416 to 300, "beside a card in the middle")
    eq(menu(1900, 460, 2372, 600), 1284 to 300, "on its other side at the screen's edge")
}

/** The window beside the card never lies on it where there is room for both. */
private fun testHudApart() {
    val w = 1600; val h = 840; val sw = 2400; val sh = 1080
    for (cw in listOf(300, 640, 2100)) for (ch in listOf(90, 160)) for (l in 28..(sw - cw - 28) step 97) for (t in 16..(sh - ch - 16) step 61) {
        val a = HudPlace.apart(l, t, cw, ch, w, h, sw, sh, 20, 16)
        val free = a.x >= a.cardX + cw || a.x + w <= a.cardX || a.y >= a.cardY + ch || a.y + h <= a.cardY
        check(free, "a card $cw x $ch at $l, $t: window ${a.x}, ${a.y}, card ${a.cardX}, ${a.cardY}")
        check(a.x >= 20 && a.x + w <= sw - 20 && a.y >= 20 && a.y + h <= sh - 20, "the window is on the screen ($cw x $ch at $l, $t)")
        check(a.cardX >= 0 && a.cardX + cw <= sw && a.cardY >= 0 && a.cardY + ch <= sh, "the card is on the screen ($cw x $ch at $l, $t)")
    }
    val stays = HudPlace.apart(28, 16, 300, 90, w, h, sw, sh, 20, 16)
    eq(listOf(stays.cardX, stays.cardY), listOf(28, 16), "a card in the corner stays")
}

/** What the HUD says (HudItems.kt). */
private fun testHudItems() {
    val all = HudItem.values().toSet()
    eq(all.map { it.key }.toSet().size, all.size, "every figure has its own key")
    check(HudLook().line, "one line unless the player asks for a column")
    for (i in all) eq(HudGroup.values().count { g -> g.runs.any { i in it.items } }, 1, "$i stands in one place")
    eq(HudItem.read(HudItem.write(all)), all, "all of them, kept and read")
    eq(HudItem.read("ms,cpu,somethingnew"), setOf(HudItem.FRAME_TIME, HudItem.CPU_LOAD), "a name this version does not know")
    eq(HudItem.read(null), null, "nothing stored")
    eq(HudItem.read(""), null, "nothing in it")
    eq(HudItem.ofMode(0), HudItem.USUAL, "the old HUD that was off comes back as the usual one")
    eq(HudItem.ofMode(1), setOf(HudItem.FPS, HudItem.FRAME_TIME, HudItem.GENERATED), "the old compact one")
    check(HudItem.ofMode(2).containsAll(listOf(HudItem.CPU_LOAD, HudItem.GPU_TEMP, HudItem.RAM, HudItem.NET)) && HudItem.CLOCK !in HudItem.ofMode(2), "the old detailed one")
    val gb = 1L shl 30
    eq(HudItem.share(79 * gb / 10, 11 * gb), "72%", "memory in per cent")
    eq(HudItem.share(gb / 1000, 11 * gb), "1%", "never nothing while there is something")
    eq(HudItem.share(12 * gb, 11 * gb), "100%", "nor more than all of it")
    eq(HudItem.share(0, 11 * gb), null, "not read")
    eq(HudItem.share(gb, 0), null, "the phone's memory is not known")
    val usualGame = HudItem.offered(false, false, false)
    eq(HudItem.switched(setOf(HudItem.FPS), HudItem.FPS, false, usualGame), setOf(HudItem.FPS), "the last one stays")
    eq(HudItem.switched(setOf(HudItem.FPS), HudItem.RAM, true, usualGame), setOf(HudItem.FPS, HudItem.RAM), "one more")
    // One set for all games: what this one has nothing of is kept for the others and does not count as the last one here.
    val fromPc = setOf(HudItem.NET, HudItem.FPS)
    eq(HudItem.here(fromPc, usualGame), setOf(HudItem.FPS), "the PC's row is not in a game of the phone")
    eq(HudItem.switched(fromPc, HudItem.FPS, false, usualGame), fromPc, "the last one of this game stays")
    eq(HudItem.switched(fromPc, HudItem.CLOCK, true, usualGame), fromPc + HudItem.CLOCK, "the PC's row stays chosen")
    eq(HudItem.switched(fromPc, HudItem.FPS, false, HudItem.offered(true, false, false)), setOf(HudItem.NET), "the PC's row alone in a game from it")
    eq(HudItem.here(setOf(HudItem.NET), usualGame), setOf(HudItem.FPS), "never an empty card")
    eq(HudItem.switched(setOf(HudItem.NET), HudItem.CLOCK, true, usualGame), setOf(HudItem.NET, HudItem.FPS, HudItem.CLOCK), "what is shown is what is switched")
    eq(HudItem.switched(setOf(HudItem.NET), HudItem.FPS, false, usualGame), setOf(HudItem.NET), "and it cannot be emptied either")
    check(HudItem.NET !in HudItem.offered(false, true, false) && HudItem.FSR4 in HudItem.offered(false, true, false), "no PC, no row of it")
    check(HudItem.NET in HudItem.offered(true, false, false) && HudItem.FSR4 !in HudItem.offered(true, false, false), "no FSR 4 Lite, no row of it")
    check(HudItem.GPU_CLOCK !in usualGame && HudItem.GPU_CLOCK in HudItem.offered(false, false, true), "the GPU's clock only where it can be read")
    check(HudItem.GPU_CLOCK !in HudItem.DETAILED && HudGroup.of(HudItem.GPU_CLOCK) == HudGroup.GPU, "the clock stands with the GPU, for who asks for it")
    val some = setOf(HudItem.CPU_TEMP, HudItem.THREAD, HudItem.FRAME_TIME)
    eq(HudGroup.CPU.shown { it in some }, listOf(HudLabel.CPU to listOf(HudItem.CPU_TEMP), HudLabel.THREAD to listOf(HudItem.THREAD)), "a temperature without the load")
    eq(HudGroup.GPU.shown { it in some }, emptyList(), "nothing of the GPU")
    eq(HudGroup.FRAMES.shown { it in some }, listOf(HudLabel.NONE to listOf(HudItem.FRAME_TIME)), "the frame time alone")
}

/** The GPU's clock (GpuClock.kt), from files as the kernels write them. */
private fun testGpuClock() {
    fun phone(vararg files: Pair<String, String>): File {
        val root = java.nio.file.Files.createTempDirectory("clock").toFile()
        root.deleteOnExit()
        for ((name, text) in files) File(root, name).apply { parentFile.mkdirs(); writeText(text) }
        return root
    }
    val k = "sys/class/kgsl/kgsl-3d0"
    val closed = GpuClock(phone())
    check(!closed.readable && closed.look() == null, "a phone that lets nothing be read")
    check(!closed.offered, "nor an Adreno: not offered")
    val adreno825 = GpuClock(phone("dev/kgsl-3d0" to "", "$k/gpu_model" to "Adreno825\n"))
    check(!adreno825.readable && adreno825.offered, "an Adreno 825 with closed files: the runtime measures it")
    check(GpuClock(phone("dev/kgsl-3d0" to "")).offered, "an Adreno that does not say which: the runtime finds out")
    check(!GpuClock(phone("dev/kgsl-3d0" to "", "$k/gpu_model" to "Adreno740v2\n")).offered, "not measured on others")
    check(!GpuClock(phone("$k/devfreq/max_freq" to "840000000\n", "$k/freq_table_mhz" to "840 550 \n")).readable, "the highest clock is not the clock")
    // Adreno with the kernel's books: the mean while it worked; at the first look and when it did nothing the moment's.
    val books = phone("$k/clock_mhz" to "160\n", "$k/freq_table_mhz" to "1200 826 160 \n", "$k/gpu_clock_stats" to "1000 2000 3000 \n")
    val adreno = GpuClock(books)
    eq(listOf(adreno.readable, adreno.offered, adreno.look()), listOf<Any?>(true, true, 160), "the first look")
    File(books, "$k/gpu_clock_stats").writeText("4000 3000 3000 \n")
    eq(adreno.look(), 1107, "three parts at 1200, one at 826")
    eq(adreno.look(), 160, "it did not work since")
    File(books, "$k/gpu_clock_stats").writeText("10 0 0 \n")
    eq(adreno.look(), 160, "the kernel began to count anew")
    File(books, "$k/gpu_clock_stats").writeText("10 90 \n")
    eq(adreno.look(), 160, "books that do not go with the levels")
    eq(GpuClock(phone("$k/gpuclk" to "680000000\n")).look(), 680, "in Hz")
    eq(GpuClock(phone("$k/gpuclk" to "0\n", "$k/devfreq/cur_freq" to "719000000")).look(), 719, "a sleeping one is passed over")
    val asleep = GpuClock(phone("$k/gpuclk" to "0\n"))
    check(asleep.readable && asleep.look() == null, "asleep: readable, nothing to say")
    eq(GpuClock(phone("sys/kernel/gpu/gpu_clock" to "1095\n")).look(), 1095, "Samsung's")
    val common = GpuClock(phone("sys/class/devfreq/13000000.mali/cur_freq" to "955000000\n", "sys/class/devfreq/10012000.ufs/cur_freq" to "300000000\n"))
    eq(listOf(common.readable, common.look()), listOf<Any?>(true, 955), "a Mali under its own name, not the storage beside it")
    eq(listOf(1_300_000L, 0L, 7L, 99_000_000_000L).map { GpuClock.mhz(it) }, listOf(1300, null, null, null), "kHz, and what is no clock")
    eq(listOf(false, true).map { russian = it; str(R.string.hud_mhz, 826) }, listOf("826\u00A0MHz", "826\u00A0МГц"), "written")
    russian = false
}

/** One HUD for all games (HudSettings.kt). */
private fun testHudSettings() {
    fun folder(vararg games: Pair<String, String>): File {
        val dir = java.nio.file.Files.createTempDirectory("hud").toFile()
        dir.deleteOnExit()
        games.forEachIndexed { i, (id, text) ->
            val f = if (id.isEmpty()) File(dir, "live_settings.properties") else File(dir, "games/$id/live_settings.properties")
            f.parentFile.mkdirs()
            f.writeText(text)
            f.setLastModified(1_700_000_000_000L + i * 60_000L)
        }
        return dir
    }
    val all = HudItem.values().toList()
    val new = HudSettings.load(folder())
    check(new.on && new.line && new.items == HudItem.USUAL && !new.moved, "a fresh installation has the usual HUD")

    // The first start with one HUD: the one arranged last, whatever game was changed since.
    val dir = folder("a" to "hud_on=true\nhud_items=fps,clock\nhud_scale=130\nhud_x=400\nhud_y=20\n",
        "b" to "hud_items=fps,gpu\nhud_opacity=60\nhud_one_line=false\npad_scale=80\n", "c" to "hud_on=true\nhud_items=fps,generated,ms\npad_scale=120\n", "d" to "fps_limit=60\n")
    val taken = HudSettings.load(dir)
    eq(listOf(taken.items, taken.opacity, taken.line, taken.scale), listOf(setOf(HudItem.FPS, HudItem.GPU_LOAD), 60, false, 100), "the HUD arranged last is everybody's")
    check(File(dir, "games/b/live_settings.properties").readText().contains("pad_scale=80"), "a game's own file is left as it is")
    File(dir, "games/a/live_settings.properties").setLastModified(1_800_000_000_000L)
    eq(HudSettings.load(dir).opacity, 60, "taken over once: a game's old value does not come back")

    val old = HudSettings.load(folder("" to "hud_mode=2\nhud_pos=5\n"))
    check(old.items == HudItem.DETAILED && old.x == HudPlace.ofCorner(5).first && old.y == HudPlace.ofCorner(5).second, "the detailed HUD of old builds in its corner")
    check(!HudSettings.load(folder("g" to "hud_mode=0\n")).on, "switched off in old builds")

    // The launcher and the game, each with its own copy.
    val launcher = HudSettings.load(dir)
    val game = HudSettings.load(dir)
    game.x = 700; game.y = 300; game.save(dir)
    launcher.scale = 140; launcher.save(dir)
    val next = HudSettings.load(dir)
    eq(listOf(next.x, next.y, next.scale, next.opacity), listOf(700, 300, 140, 60), "what one changed is not put back by the other")
    val before = File(dir, "hud_settings.properties").readText()
    launcher.save(dir)
    eq(File(dir, "hud_settings.properties").readText(), before, "nothing changed, nothing written")
    game.items = setOf(HudItem.NET); game.save(dir)
    eq(HudSettings.load(dir).items, setOf(HudItem.NET), "chosen in a game from the PC")
    eq(HudSettings.load(dir).look(HudItem.offered(false, false, false)).items, setOf(HudItem.FPS), "a game with nothing of that shows the frame rate")
    val every = HudSettings.load(dir)
    every.on = false; every.items = all.toSet(); every.line = true; every.background = false; every.locked = true; every.pipelines = true
    every.save(dir)
    val back = HudSettings.load(dir)
    check(!back.on && back.items == all.toSet() && back.line && !back.background && back.locked && back.pipelines, "every value is kept")
    File(dir, "hud_settings.properties").writeText("hud_scale=9000\nhud_opacity=abc\nhud_x=-5\nhud_items=what\n")
    val odd = HudSettings.load(dir)
    eq(listOf(odd.scale, odd.opacity, odd.x, odd.items), listOf(HudPlace.SCALE_MAX, HudSettings.OPACITY_USUAL, 0, HudItem.USUAL), "values that make no sense")
    dir.deleteRecursively()
}

/** The HUD's watts (HudPower.kt). */
private fun testHudPower() {
    fun near(got: PowerShown?, kind: PowerKind, watts: Double, what: String) =
        check(got != null && got.kind == kind && kotlin.math.abs(got.watts - watts) < 0.06, "$what: $got, want $kind $watts")
    fun on(raw: Long?, volts: Long = 4000, level: Int = 60, charge: Long = 0, capacity: Double = 0.0) =
        BatteryLook(false, BatteryState.DISCHARGING, level, raw, volts, charge, capacity)
    fun plug(raw: Long?, state: BatteryState = BatteryState.CHARGING, volts: Long = 4000, level: Int = 60, input: Double? = null) =
        BatteryLook(true, state, level, raw, volts, input = input)
    fun PowerMeter.several(b: BatteryLook, n: Int = 4): PowerShown? { var r: PowerShown? = null; repeat(n) { r = look(b) }; return r }

    // On the battery: whatever the unit and the sign.
    for ((raw, what) in listOf(-1_500_000L to "uA, minus", 1_500_000L to "uA, plus", -1500L to "mA, minus", 1500L to "mA, plus"))
        near(PowerMeter().several(on(raw)), PowerKind.USE, 6.0, "on the battery, $what")
    eq(PowerMeter().look(on(-1500)), null, "a small number is not taken for mA at once")
    eq(PowerMeter().several(on(null)), null, "a phone that gives no current")
    near(PowerMeter().several(on(-1_500_000, volts = 0)), PowerKind.USE, 5.8, "no voltage: the usual one")
    near(PowerMeter().several(on(-1_500_000, volts = 4_000_000)), PowerKind.USE, 6.0, "voltage in uV")
    eq(PowerMeter().several(on(-40_000_000)), null, "160 W out of a battery is no reading")
    val mean = PowerMeter()
    for (a in listOf(-9_000_000L, -1_000_000L, -2_000_000L, -3_000_000L)) mean.look(on(a))
    near(mean.look(on(-1_000_000)), PowerKind.USE, 8.0, "the mean of the last three")

    // The plug: what went in is not taken for consumption, and the other way round.
    for (out in listOf(-1L, 1L)) {
        val m = PowerMeter()
        m.several(on(out * 1_500_000))
        eq(m.look(plug(out * 1_500_000)), null, "right after the plug the gauge still has the old current")
        near(m.several(plug(-out * 4_000_000)), PowerKind.CHARGING, 16.0, "charging, sign $out")
        near(m.several(plug(out * 500_000)), PowerKind.HELPING, 2.0, "a weak charger, sign $out, Android says charging")
        near(m.several(plug(1_000, BatteryState.NOT_CHARGING)), PowerKind.BYPASS, 0.0, "bypass, sign $out")
        near(m.several(plug(0, BatteryState.CHARGING)), PowerKind.BYPASS, 0.0, "bypass that Android calls charging, sign $out")
        near(m.several(plug(0, BatteryState.FULL, level = 100)), PowerKind.MAINS, 0.0, "a full battery, sign $out")
        eq(m.look(on(-out * 4_000_000)), null, "right after the plug is pulled")
        near(m.several(on(out * 1_500_000)), PowerKind.USE, 6.0, "and on the battery again, sign $out")
        eq(m.habits.outSign, out.toInt(), "the sign is known")
    }
    val fresh = PowerMeter()
    near(fresh.several(plug(4_000_000)), PowerKind.CHARGING, 16.0, "started on the charger, plus")
    near(PowerMeter().several(plug(-4_000_000)), PowerKind.CHARGING, 16.0, "started on the charger, minus")
    near(PowerMeter().several(plug(3000)), PowerKind.CHARGING, 12.0, "started on the charger, mA")
    near(PowerMeter().several(plug(976, BatteryState.NOT_CHARGING)), PowerKind.BYPASS, 0.0, "started in bypass, uA")
    val swings = PowerMeter(BatteryHabits(false, 1, true))
    for ((raw, kind) in listOf(1548L to PowerKind.HELPING, -910L to PowerKind.HELPING, -580L to PowerKind.HELPING, 1480L to PowerKind.CHARGING, -950L to PowerKind.CHARGING))
        eq(swings.look(plug(raw))?.kind, kind, "a charger that is just enough, $raw mA: never bypass")
    val unsigned = PowerMeter()
    unsigned.several(on(1_500_000))
    near(unsigned.several(plug(4_000_000)), PowerKind.CHARGING, 16.0, "a phone whose current has no sign")

    // The charger's side, where the phone gives it: consumption again.
    near(PowerMeter().several(plug(3_000_000, input = 20.0)), PowerKind.USE, 8.0, "charging: the charger's watts less the battery's")
    near(PowerMeter().several(plug(0, BatteryState.NOT_CHARGING, input = 7.5)), PowerKind.USE, 7.5, "bypass with the charger's watts")
    val weak = PowerMeter()
    weak.several(on(-1_500_000))
    near(weak.several(plug(-500_000, input = 5.0)), PowerKind.USE, 7.0, "a weak charger: both together")
    near(PowerMeter().several(plug(5_000_000, input = 10.0)), PowerKind.CHARGING, 20.0, "a charger's figure that cannot be is passed over")

    // Two batteries.
    eq(PowerMeter.cellsByCharge(50, 1_250_000, 5000.0), 2, "the gauge knows half of the charge")
    eq(PowerMeter.cellsByCharge(50, 2_500_000, 5000.0), 1, "the gauge knows all of it")
    eq(PowerMeter.cellsByCharge(80, 3200, 5000.0), 1, "in mAh, a worn battery")
    eq(PowerMeter.cellsByCharge(80, 2_880_000, 5000.0), 1, "a very worn one is still one")
    eq(listOf(PowerMeter.cellsByCharge(5, 125_000, 5000.0), PowerMeter.cellsByCharge(50, 0, 5000.0), PowerMeter.cellsByCharge(50, 1_250_000, 0.0),
        PowerMeter.cellsByCharge(50, 100_000, 5000.0)), listOf(0, 0, 0, 0), "nothing to tell it by")
    val half = on(-750_000, level = 50, charge = 1_250_000, capacity = 5000.0)
    near(PowerMeter().several(half), PowerKind.USE, 6.0, "two batteries, one reported")
    near(PowerMeter().apply { batteries = 1 }.several(half), PowerKind.USE, 3.0, "the player says one")
    near(PowerMeter().apply { batteries = 2 }.several(on(-750_000)), PowerKind.USE, 6.0, "the player says two")
    near(PowerMeter().apply { batteries = 2 }.several(on(-750_000, volts = 8000)), PowerKind.USE, 6.0, "two in a row with the voltage of both: nothing to double")
    val two = PowerMeter()
    two.several(half)
    near(two.several(plug(2_000_000)), PowerKind.CHARGING, 16.0, "two batteries on the charger")

    for (h in listOf(BatteryHabits(), BatteryHabits(true, -1, true), BatteryHabits(false, 1, false))) eq(BatteryHabits.read(h.write()), h, "kept and read: $h")
    eq(listOf(BatteryHabits.read(null), BatteryHabits.read("x y=z out=9")), listOf(BatteryHabits(), BatteryHabits()), "nothing usable kept")
    near(PowerMeter(BatteryHabits(true, 1, true)).several(plug(-20_000)), PowerKind.BYPASS, 0.0, "a known phone at rest, from the first look")
    eq(listOf(6.44, 0.0, 120.0).map { PowerMeter.figure(it) }, listOf("6.4", "0.0", "120"), "written")
    check(HudItem.POWER !in HudItem.DETAILED && HudGroup.of(HudItem.POWER) == HudGroup.BATTERY, "the watts stand with the battery")
}

private fun testMtlfxUpscaler() {
    eq(MtlfxUpscaler.choices().map { MtlfxUpscaler.label(it) }, listOf("FSR 3.1", "SGSR 2", "FSR 4 Lite", "Off"), "FSR 3.1 first, Off last, no old FSR 4")
    // The stored ids are the runtime's and stay what they were.
    eq(listOf(MtlfxUpscaler.SGSR2, MtlfxUpscaler.FSR3, MtlfxUpscaler.FSR4), listOf(1, 2, 3), "the runtime's ids")
    eq(MtlfxUpscaler.stored(null), MtlfxUpscaler.FSR3, "nothing stored: FSR 3.1")
    eq(MtlfxUpscaler.stored(0), MtlfxUpscaler.FSR3, "the port's own upscaler, no longer offered: FSR 3.1")
    eq(MtlfxUpscaler.stored(1), MtlfxUpscaler.SGSR2, "a stored SGSR 2 stays")
    eq(MtlfxUpscaler.stored(9), MtlfxUpscaler.FSR3, "an unknown id: FSR 3.1")
    eq(MtlfxUpscaler.inUse(MtlfxUpscaler.FSR4), MtlfxUpscaler.FSR3, "an old FSR 4 runs as FSR 3.1")
    eq(MtlfxUpscaler.stored(3), MtlfxUpscaler.FSR3, "a stored old FSR 4: FSR 3.1")
    eq(MtlfxUpscaler.OFF, 7, "the runtime's id of Off")
    eq(listOf(MtlfxUpscaler.FSR4_LITE, MtlfxUpscaler.FSR4_LITE_NPU), listOf(5, 6), "the runtime's ids of FSR 4 Lite")
    eq(listOf(4, 5, 6, 7, 8).map { MtlfxUpscaler.stored(it) }, listOf(2, 5, 6, 7, 2), "FSR 4 Lite and Off stay as stored, the ids around them do not")
    for (saved in -1..9) {
        val runs = MtlfxUpscaler.inUse(MtlfxUpscaler.stored(saved))
        val at = MtlfxUpscaler.choices()[MtlfxUpscaler.indexIn(MtlfxUpscaler.choices(), runs)]
        check(at == runs || (runs == 6 && at == 5), "what runs ($saved) is a choice on screen")
    }
    eq(MtlfxUpscaler.liteLine(1, 5900, 0, "", false), "GPU 5.9 ms", "the Lite on the GPU")
    eq(MtlfxUpscaler.liteLine(1, 5900, 0, "compiling", true), "GPU 5.9 ms, the NPU is being prepared", "the NPU is not ready yet")
    eq(MtlfxUpscaler.liteLine(1, 0, 0, "no skel", true), "GPU, no NPU: no skel", "the NPU cannot")
    eq(MtlfxUpscaler.liteLine(2, 3700, 5400, "ready", true), "GPU 3.7 ms + NPU 5.4 ms", "the Lite on the NPU")
    eq(MtlfxUpscaler.liteLine(4, 0, 0, "no depth", false), "not possible, FSR 3.1 runs: no depth", "the Lite cannot run")
}

private fun testMetalFxRun() {
    val dir = java.io.File(System.getProperty("java.io.tmpdir"), "mlr_metalfx_${System.nanoTime()}")
    check(!MetalFxProbe.hasRun(dir), "a game without a data folder has not run MetalFX")
    MetalFxProbe.noteRun(dir)
    check(MetalFxProbe.hasRun(dir), "the first run is kept")
    MetalFxProbe.noteRun(dir)
    check(MetalFxProbe.hasRun(dir), "a second note changes nothing")
    dir.deleteRecursively()
    // The names in the files are searched across the read buffer's borders.
    val text = ByteArray((4 shl 20) + 64) { 'x'.code.toByte() }
    val name = "MTLFXTemporalScaler".toByteArray()
    System.arraycopy(name, 0, text, (4 shl 20) + 10, name.size)
    eq(MetalFxProbe.search(text.inputStream(), true, true), true to false, "the scaler's name, and no interpolator")
}

private fun testApply() {
    fun apply(id: String, f: OverlayFacts) = OverlayModel.ITEMS.first { it.id == id }.apply(f)
    eq(apply("upscaler", OTHER), OverlayApply.LIVE, "the upscaler switches while the game runs")
    eq(apply("widescreen", OTHER), OverlayApply.LIVE, "full screen switches while the game runs")
    eq(ScreenShape.forFullScreen(true, ScreenShape.RATIO_4_3), ScreenShape.SCREEN, "full screen on")
    eq(ScreenShape.forFullScreen(false, ScreenShape.RATIO_4_3), ScreenShape.RATIO_4_3, "off: the launcher's ratio")
    eq(ScreenShape.forFullScreen(false, ScreenShape.SCREEN), ScreenShape.RATIO_16_9, "off without one: 16:9")
    eq(ScreenShape.fill(ScreenShape.SCREEN, false), ScreenShape.FILL_CROP, "full screen keeps the proportions")
    eq(ScreenShape.fill(ScreenShape.SCREEN, true), ScreenShape.FILL_STRETCH, "or stretches when asked")
    eq(ScreenShape.fill(ScreenShape.RATIO_4_3, true), ScreenShape.FILL_BARS, "another shape has bars")
    eq(ScreenShape.ORDER.first(), ScreenShape.SCREEN, "the launcher's list begins with the screen")
    eq(ScreenShape.ORDER.sorted(), listOf(0, 1, 2, 3, 4), "and has every stored mode once")
    eq(apply("screen_rate", OTHER), OverlayApply.NEXT_START, "the game reads its screen's rate at its start")
    eq(apply("frame_gen", CP2077), OverlayApply.LIVE, "frame generation is live when the run got a Lossless.dll")
    eq(apply("frame_gen", OTHER), OverlayApply.LIVE, "and without one too: the built-in FSR 3.1 engine needs no file")
    eq(apply("frame_gen", OverlayFacts(warmupRun = true)), OverlayApply.NEXT_START, "the warm-up run shows no game")
    eq(OverlayModel.applyLabel(OverlayApply.LIVE), "", "a live setting carries no mark")
    for (a in listOf(OverlayApply.MAYBE_NEXT_START, OverlayApply.NEXT_START)) {
        check(OverlayModel.applyLabel(a).isNotEmpty(), "$a is marked")
        check(OverlayModel.applyLabel(a).contains("restart"), "$a says restart")
    }
    russian = true
    eq(OverlayModel.applyLabel(OverlayApply.NEXT_START), "после перезапуска", "the mark in Russian")
    for (s in OverlaySection.values()) {
        check(OverlayModel.title(s).isNotEmpty() && OverlayModel.railTitle(s).isNotEmpty(), "section $s has its names")
        check(OverlayModel.railTitle(s).length <= 10, "the rail's name of $s is one short word (${OverlayModel.railTitle(s)})")
        check(OverlayModel.title(s) == "HUD" || OverlayModel.title(s).none { it.isLetter() && it.isUpperCase() && it != OverlayModel.title(s).first() },
            "the title of $s is in sentence case")
    }
    russian = false
}

private fun testTexts() {
    eq(OverlayModel.resolutionText(1920, 1080), "1920×1080 (16:9)", "a 16:9 size is named")
    eq(OverlayModel.resolutionText(2400, 1080), "2400×1080 (20.0:9)", "a wide size names its width in ninths")
    eq(OverlayModel.resolutionText(1024, 768), "1024×768 (4:3)", "a 4:3 size is named")
    eq(OverlayModel.resolutionText(0, 0), "—", "no size is a dash")
    eq(OverlayModel.pictureLine(IntArray(7)), null, "nothing is said before the first frame")
    eq(OverlayModel.pictureLine(intArrayOf(0, 1576, 720, 1576, 720, 0, 0)), "Now: frame 1576×720, stretched by the phone.",
        "no upscaler, a game whose scene cannot be told")
    eq(OverlayModel.pictureLine(intArrayOf(1, 1576, 720, 2362, 1080, 1576, 720)), "Now: scene 1576×720, frame 1576×720, FSR 1 → 2362×1080.",
        "FSR 1 runs")
    eq(OverlayModel.pictureLine(intArrayOf(2, 1576, 720, 2362, 1080, 1056, 480)), "Now: scene 1056×480, frame 1576×720, SGSR 1 → 2362×1080. " +
        "The game itself draws the scene smaller: its dynamic resolution or its own upscaler.", "the game's own scaling is named")
    eq(OverlayModel.pictureLine(intArrayOf(0, 1280, 720, 1920, 1080, 0, 0)), "Now: frame 1280×720, plain stretching → 1920×1080.",
        "an enlargement without an upscaler")
    russian = true
    eq(OverlayModel.pictureLine(intArrayOf(0, 1576, 720, 1576, 720, 1576, 720)), "Сейчас: сцена 1576×720, кадр 1576×720, растягивает телефон.",
        "in Russian")
    russian = false
    eq(OverlayModel.sentenceCase("ULTRA"), "Ultra", "a preset stored in capitals reads in sentence case")
    eq(OverlayModel.sentenceCase("ВЫКЛ"), "Выкл", "in Russian too")
    eq(OverlayModel.sentenceCase("FSR 3.1"), "Fsr 3.1", "capitals only: lowered")
    eq(OverlayModel.sentenceCase("Medium"), "Medium", "a label already in sentence case is left alone")
    eq(OverlayModel.sentenceCase(""), "", "an empty label stays empty")
}

private fun testPrefs() {
    // A settings file from before the overlay had settings: the old behaviour (no pause, the right edge).
    val old = OverlayPrefs().apply { read { null } }
    check(!old.pauseOnOpen && !old.stillWhenHidden && !old.leftSide, "without keys: no pause, a hidden game goes on, the panel at the right")
    val p = OverlayPrefs()
    p.pauseOnOpen = true
    p.stillWhenHidden = true
    p.leftSide = true
    val file = HashMap<String, String>()
    p.write { k, v -> file[k] = v }
    eq(file[OverlayPrefs.K_PAUSE], "true", "the pause is written under its key")
    eq(file[OverlayPrefs.K_SIDE], "left", "the side is written under its key")
    eq(file[OverlayPrefs.K_STILL], "true", "standing still is written under its key")
    eq(file.size, 3, "three keys and no more")
    val back = OverlayPrefs().apply { read { file[it] } }
    check(back.pauseOnOpen && back.stillWhenHidden && back.leftSide, "written and read back")
    val odd = OverlayPrefs().apply { read { if (it == OverlayPrefs.K_SIDE) " LEFT " else "yes" } }
    check(!odd.pauseOnOpen && !odd.stillWhenHidden && !odd.leftSide, "values this build does not know read as the defaults")
    check(listOf(OverlayPrefs.K_PAUSE, OverlayPrefs.K_STILL, OverlayPrefs.K_SIDE).all { it.startsWith("overlay_") }, "the keys cannot meet another setting's")
}

private fun testState() {
    val all = OverlayModel.sections(CP2077)
    val few = OverlayModel.sections(OTHER)
    val s = OverlayState()
    eq(s.current(all), OverlaySection.GAME, "a new game starts on the game page")
    eq(s.select(OverlaySection.GAME_GRAPHICS, all), OverlaySection.GAME_GRAPHICS, "a section is chosen")
    eq(s.current(all), OverlaySection.GAME_GRAPHICS, "and remembered")
    eq(s.current(few), OverlaySection.GAME, "a section this run does not have falls back to the first")
    eq(s.select(OverlaySection.GAME_GRAPHICS, few), OverlaySection.GAME, "and cannot be chosen")
    eq(s.select(OverlaySection.CONTROLS, few), OverlaySection.CONTROLS, "another one can")
    eq(s.current(emptyList()), OverlaySection.GAME, "no sections at all: still an answer")
    check("frame_probe" !in s.unfolded, "debug blocks start folded")
    s.fold("frame_probe", true)
    s.fold("upscaler", true)
    check("frame_probe" in s.unfolded && "upscaler" in s.unfolded, "what was unfolded is remembered")
    s.fold("frame_probe", false)
    check("frame_probe" !in s.unfolded && "upscaler" in s.unfolded, "and what was folded again")
}

private fun testConfirm() {
    val c = ConfirmTap(3000L)
    check(!c.armed(0L), "not armed at first")
    check(!c.tap(1000L), "the first tap only arms")
    check(c.armed(2000L), "armed for a while")
    check(c.tap(3999L), "a second tap in time confirms")
    check(!c.armed(4000L), "and disarms")
    check(!c.tap(5000L), "armed again")
    check(!c.armed(8000L), "the arming runs out")
    check(!c.tap(8000L), "a late second tap only arms again")
    check(c.tap(8001L), "and the next one confirms")
    val r = ConfirmTap(3000L)
    check(!r.tap(100L), "armed")
    r.reset()
    check(!r.armed(200L) && !r.tap(300L), "a reset disarms: the next tap only arms")
    // A clock that went backwards (never on elapsedRealtime, but the rule must not confirm by accident).
    check(!c.tap(9000L), "armed")
    check(!c.tap(100L), "a tap from before the arming does not confirm")
}

private fun testGesture() {
    val slop = 24f
    // The sheet at the right edge leaves to the right.
    check(!OverlayGesture.starts(40f, 0f, slop, 1f), "a small move is not a drag yet (a slider gets to take its own)")
    check(OverlayGesture.starts(60f, 10f, slop, 1f), "a clear move towards the edge starts the drag")
    check(!OverlayGesture.starts(-60f, 0f, slop, 1f), "a move away from the edge does not")
    check(!OverlayGesture.starts(60f, 50f, slop, 1f), "a diagonal move is the page's scroll")
    check(OverlayGesture.starts(-60f, 5f, slop, -1f), "a sheet at the left edge leaves to the left")
    check(!OverlayGesture.starts(60f, 5f, slop, -1f), "and not to the right")
    eq(OverlayGesture.offset(120f, 1f, 800f), 120f, "the sheet follows the finger")
    eq(OverlayGesture.offset(-50f, 1f, 800f), 0f, "never inwards of its open place")
    eq(OverlayGesture.offset(2000f, 1f, 800f), 800f, "never past its closed place")
    eq(OverlayGesture.offset(-120f, -1f, 800f), 120f, "the same at the left edge")
    val fling = 2000f
    check(!OverlayGesture.closes(100f, 0f, 800f, fling), "let go near its place: it springs back")
    check(OverlayGesture.closes(300f, 0f, 800f, fling), "let go a third out: it shuts")
    check(OverlayGesture.closes(40f, 2500f, 800f, fling), "a flick towards the edge shuts it from anywhere")
    check(!OverlayGesture.closes(500f, -2500f, 800f, fling), "a flick back keeps it open however far out it was")
    // The sheet leaves the game in view: never the whole screen of a phone held sideways.
    for (w in listOf(640, 720, 800, 854, 915, 1000, 1280)) {
        val sheet = OverlayGesture.sheetWidthDp(w)
        check(sheet <= w * 0.56f, "a $w dp wide screen keeps the game in view (sheet $sheet dp)")
        check(sheet >= 300, "and the sheet is wide enough to use ($sheet dp)")
    }
    eq(OverlayGesture.sheetWidthDp(1280), 704, "a tablet gets a wider sheet, room for two columns")
    check(OverlayGesture.sheetWidthDp(1280) - 96 >= OverlayModel.TWO_COLUMNS_DP, "and its page splits in two")
    check(OverlayGesture.sheetWidthDp(915) < OverlayModel.TWO_COLUMNS_DP, "a phone's page stays one column")
    eq(OverlayGesture.sheetWidthDp(280), 280, "a tiny screen: no wider than the screen")
}

fun main() {
    testCatalogue()
    testApply()
    testChoices()
    testHudPlace()
    testHudItems()
    testGpuClock()
    testHudSettings()
    testHudPower()
    testHudApart()
    testMtlfxUpscaler()
    testMetalFxRun()
    testTexts()
    testPrefs()
    testState()
    testConfirm()
    testGesture()
    println("overlay test: $passed checks passed, $failed failed")
    if (failed > 0) exitProcess(1)
}
