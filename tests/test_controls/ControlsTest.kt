// PC test of the on-screen controls: the layout file (reading version 1, writing version 2, import / export), the
// built-in layouts, the editor's undo and snapping, and what fingers do (ControlsEngine) with a sink that records.
// And what a connected keyboard and mouse do (KeyMouseLogic), and a controller in their place (PadMouseLogic). Compiled
// with ControlModel.kt, ControlsEngine.kt, KeyMouseLogic.kt and PadMouseLogic.kt by run_controls_test.py; no Android
// class is involved.
package com.K1rAQu.Machlator

import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin
import kotlin.random.Random
import kotlin.system.exitProcess

// The launcher's texts come from strings.xml (R.kt and str() of tools/launcher_strings.py); the test reads English.

private var failed = 0
private var passed = 0

private fun check(ok: Boolean, what: String) {
    if (ok) passed++ else {
        failed++
        println("FAIL: $what")
    }
}

private fun <T> eq(got: T, want: T, what: String) = check(got == want, "$what: got $got, want $want")

/** Records what the engine sends and keeps what is held, so a test can ask "is anything still pressed?". */
private class Recorder : ControlSink {
    val keys = HashSet<Int>()
    val mouse = HashSet<Int>()
    val log = ArrayList<String>()
    var moveX = 0f
    var moveY = 0f
    var scroll = 0f
    var pad = floatArrayOf(0f, 0f, 0f, 0f, 0f, 0f, 0f)
    var padSends = 0
    var haptics = 0
    val services = ArrayList<ControlElement.Bind>()
    var cursor: Pair<Float, Float>? = null

    override fun key(code: Int, down: Boolean) {
        check(if (down) keys.add(code) else keys.remove(code), "key ${MacKeys.name(code)} ${if (down) "down twice" else "up without down"}")
        log += "${if (down) "+" else "-"}${MacKeys.name(code)}"
    }

    override fun mouseButton(button: Int, down: Boolean) {
        check(if (down) mouse.add(button) else mouse.remove(button), "mouse $button ${if (down) "down twice" else "up without down"}")
        log += "${if (down) "+" else "-"}M$button"
    }

    override fun mouseMove(dx: Float, dy: Float) {
        moveX += dx
        moveY += dy
    }

    override fun mouseMoveTo(nx: Float, ny: Float) {
        cursor = nx to ny
    }

    /** The mouse mode's own motion, in parts of the picture. */
    var wayX = 0f
    var wayY = 0f

    override fun mousePointer(nx: Float, ny: Float, dnx: Float, dny: Float) {
        cursor = nx to ny
        wayX += dnx
        wayY += dny
    }

    override fun mouseScroll(dx: Float, dy: Float) {
        scroll += dy
    }

    override fun pad(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) {
        pad = floatArrayOf(buttons.toFloat(), lx, ly, rx, ry, lt, rt)
        padSends++
    }

    override fun haptic() {
        haptics++
    }

    override fun service(bind: ControlElement.Bind) {
        services += bind
    }

    val buttons: Int get() = pad[0].toInt()
    val idle: Boolean get() = keys.isEmpty() && mouse.isEmpty() && pad.all { it == 0f }
}

private const val W = 2000f
private const val H = 900f

private fun engineFor(p: ControlProfile, rec: Recorder): ControlsEngine {
    val e = ControlsEngine(rec)
    e.setProfile(p)
    e.layout(W, H, 1f)
    e.menuMode = false
    return e
}

private fun profile(type: ControlProfile.Type, vararg els: ControlElement): ControlProfile =
    ControlProfile("t", "Test", type, ControlTemplates.EMPTY, els.toMutableList())

private fun ControlsEngine.item(id: String): ControlsEngine.Item = items.first { it.el.id == id }

/** Ticks of 8 ms from [from] for [ms] milliseconds; returns the time after the last one. */
private fun ControlsEngine.run(from: Long, ms: Long): Long {
    var t = from
    while (t < from + ms) {
        t += 8
        tick(t)
    }
    return t
}

// A controls.json as builds up to 0.1.19 wrote it (org.json, no "version" key): the built-in gamepad with one face
// button the player recoloured and moved, and a keyboard layout with a tap-on / tap-off run key.
private val V1 = """
{
 "selected": "kbm",
 "profiles": [
  {
   "id": "gamepad", "name": "Gamepad", "type": "GAMEPAD", "template": "gamepad",
   "elements": [
    {"id": "lstick", "kind": "STICK", "bind": "PAD_STICK_LEFT", "codes": [], "ax": 0, "ay": 1, "dx": 24, "dy": -34, "hw": 15, "hh": 15, "label": "", "sub": "", "shape": "CIRCLE", "color": -1446670, "toggle": false, "mode": "BOTH"},
    {"id": "y", "kind": "BUTTON", "bind": "PAD_BUTTON", "codes": [3], "ax": 1, "ay": 1, "dx": -24, "dy": -46.5, "hw": 5.8, "hh": 5.8, "label": "Y", "sub": "", "shape": "CIRCLE", "color": -18355, "toggle": false, "mode": "BOTH"},
    {"id": "a", "kind": "BUTTON", "bind": "PAD_BUTTON", "codes": [0], "ax": 1, "ay": 1, "dx": -40, "dy": -20, "hw": 7, "hh": 7, "label": "Jump", "sub": "", "shape": "ROUNDED", "color": -16711936, "toggle": false, "mode": "BOTH"},
    {"id": "gear", "kind": "BUTTON", "bind": "SETTINGS", "codes": [], "ax": 0.5, "ay": 1, "dx": 0, "dy": -6, "hw": 4.2, "hh": 4.2, "label": "", "sub": "", "shape": "CIRCLE", "color": -1446670, "toggle": false, "mode": "BOTH"},
    {"id": "keyboard", "kind": "BUTTON", "bind": "KEYBOARD", "codes": [], "ax": 0.5, "ay": 1, "dx": 0, "dy": -16, "hw": 3.8, "hh": 3.8, "label": "", "sub": "", "shape": "CIRCLE", "color": -1446670, "toggle": false, "mode": "BOTH"}
   ]
  },
  {
   "id": "kbm", "name": "Клавиатура и мышь \"моя\"", "type": "KBM", "template": "kbm",
   "elements": [
    {"id": "shift", "kind": "BUTTON", "bind": "KEY", "codes": [56], "ax": 0, "ay": 1, "dx": 44, "dy": -52, "hw": 5.5, "hh": 5.5, "label": "Run", "sub": "Shift", "shape": "CIRCLE", "color": -1446670, "toggle": true, "mode": "GAME"},
    {"id": "lmb", "kind": "BUTTON", "bind": "MOUSE_BUTTON", "codes": [0], "ax": 1, "ay": 1, "dx": -20, "dy": -24, "hw": 10, "hh": 10, "label": "Attack", "sub": "LMB", "shape": "CIRCLE", "color": -41620, "toggle": false, "mode": "GAME"},
    {"id": "gear", "kind": "BUTTON", "bind": "SETTINGS", "codes": [], "ax": 0.5, "ay": 0, "dx": 27, "dy": 7, "hw": 4.2, "hh": 4.2, "label": "", "sub": "", "shape": "CIRCLE", "color": -1446670, "toggle": false, "mode": "BOTH"},
    {"id": "future", "kind": "HOLOGRAM", "bind": "TELEPATHY", "codes": [1], "ax": 0.5, "ay": 0.5, "dx": 0, "dy": 0, "hw": 6, "hh": 6, "label": "?", "sub": "", "shape": "STAR", "color": -1, "toggle": false, "mode": "BOTH"}
   ]
  }
 ]
}
"""

private fun testJson() {
    val text = "{\"a\": [1, -2, 3.5, 1e2], \"s\": \"q\\\"\\\\\\n\\u00e9 ё «»\", \"o\": {\"t\": true, \"f\": false, \"n\": null}, \"big\": 4293520626}"
    val o = MiniJson.parseObject(text)
    eq(o.ints("a").toList(), listOf(1, -2, 3, 100), "json numbers")
    eq(o.str("s"), "q\"\\\né ё «»", "json string escapes")
    eq(o.obj("o")?.bool("t"), true, "json nested true")
    eq(o.int("big"), ControlColors.NEUTRAL, "an unsigned colour wraps to the same bits")
    val again = MiniJson.parseObject(MiniJson.write(o, 1))
    eq(MiniJson.write(again, 0), MiniJson.write(o, 0), "json write / parse round trip")
    for (bad in listOf("", "{", "{\"a\":}", "[1,]", "{\"a\":1} x", "nul")) {
        check(runCatching { MiniJson.parse(bad) }.isFailure, "bad json rejected: $bad")
    }
}

private fun testV1() {
    val all = ControlProfiles.parse(V1)
    check(all != null, "version 1 file is read")
    all ?: return
    eq(all.loadedVersion, 1, "version 1 is recognised")
    eq(all.profiles.size, 2, "both layouts kept")
    eq(all.selectedId, "kbm", "the selection is kept")
    val pad = all.profiles[0]
    val kbm = all.profiles[1]
    eq(kbm.name, "Клавиатура и мышь \"моя\"", "the player's layout name is kept")
    // Colours: only what the old template set is brought to the new look.
    eq(pad.elements.first { it.id == "y" }.color, ControlColors.NEUTRAL, "an untouched face button takes the new colour")
    val a = pad.elements.first { it.id == "a" }
    eq(a.color, 0xFF00FF00.toInt(), "the player's own colour is kept")
    eq(a.label, "Jump", "the player's own label is kept")
    eq(a.dx, -40f, "the player's own place is kept")
    eq(a.hw, 7f, "the player's own size is kept")
    eq(a.shape, ControlElement.Shape.ROUNDED, "the player's own shape is kept")
    eq(pad.elements.first { it.id == "lstick" }.dy, -34f, "an old stick stays where it was")
    // The service buttons of an untouched built-in layout move to the top edge.
    val gear = pad.elements.first { it.bind == ControlElement.Bind.SETTINGS }
    eq(gear.ay, 0f, "the gear of the old gamepad layout moves to the top")
    val kb = pad.elements.first { it.bind == ControlElement.Bind.KEYBOARD }
    eq(kb.ay, 0f, "the keyboard button moves to the top")
    check(abs(gear.dx - kb.dx) > gear.hw + kb.hw, "gear and keyboard do not overlap")
    eq(kbm.elements.first { it.id == "gear" }.dy, 7f, "the gear of the old keyboard layout stays")
    // Press modes.
    eq(kbm.elements.first { it.id == "shift" }.press, ControlElement.Press.TOGGLE, "toggle: true becomes the toggle press")
    eq(kbm.elements.first { it.id == "lmb" }.press, ControlElement.Press.HOLD, "toggle: false is hold")
    eq(kbm.elements.first { it.id == "lmb" }.color, ControlColors.ACCENT, "the old red fire button takes the accent")
    // Unknown values of a newer version fall back instead of dropping the control.
    val f = kbm.elements.first { it.id == "future" }
    eq(f.kind, ControlElement.Kind.BUTTON, "an unknown kind reads as a button")
    eq(f.shape, ControlElement.Shape.CIRCLE, "an unknown shape reads as a circle")
    check(kbm.elements.any { it.bind == ControlElement.Bind.KEYBOARD }, "the keyboard button is added to a layout without one")
    // Written as version 2 and read back: the same.
    val text = all.serialize()
    val back = ControlProfiles.parse(text)
    eq(back?.loadedVersion, ControlProfiles.VERSION, "written as the current version")
    eq(back?.serialize(), text, "write / read / write is stable")
    check(MiniJson.parseObject(text).objects("profiles")[1].objects("elements")[0].bool("toggle"), "\"toggle\" is still written for older builds")
}

/** Up to 0.5.57 the keyboard-and-mouse templates kept their buttons to gameplay. */
private fun testV2() {
    fun file(template: String) = """{"version": 2, "selected": "kbm", "profiles": [{"id": "kbm", "name": "K", "type": "KBM", "template": "$template", "elements": [
        {"id": "e", "kind": "BUTTON", "bind": "KEY", "codes": [14], "mode": "GAME", "dx": 5},
        {"id": "rmb", "kind": "BUTTON", "bind": "RIGHT_CLICK_NEXT", "mode": "MENU"},
        {"id": "look", "kind": "TOUCHPAD", "bind": "MOUSE_STICK", "mode": "GAME"},
        {"id": "c2", "kind": "BUTTON", "bind": "KEY", "codes": [15], "mode": "GAME"}]}]}"""
    val all = ControlProfiles.parse(file("shooter_kbm"))
    check(all != null, "version 2 file is read")
    all ?: return
    fun mode(p: ControlProfiles, id: String) = p.profiles[0].elements.first { it.id == id }.mode
    eq(all.loadedVersion, 2, "version 2 is recognised")
    eq(mode(all, "e"), ControlElement.Mode.BOTH, "a template's button is shown in menus from now on")
    eq(all.profiles[0].elements.first { it.id == "e" }.dx, 5f, "and stays where the player put it")
    eq(mode(all, "rmb"), ControlElement.Mode.MENU, "a menu's button stays one")
    eq(mode(all, "look"), ControlElement.Mode.GAME, "the camera area keeps to the game")
    eq(mode(all, "c2"), ControlElement.Mode.GAME, "a control the player added stays as they set it")
    eq(mode(ControlProfiles.parse(file("empty"))!!, "e"), ControlElement.Mode.GAME, "a layout made from nothing is the player's own")
    val now = ControlProfiles.parse(all.serialize())!!
    now.profiles[0].elements.first { it.id == "e" }.mode = ControlElement.Mode.GAME
    eq(mode(ControlProfiles.parse(now.serialize())!!, "e"), ControlElement.Mode.GAME, "\"in the game\" chosen after that is kept")
}

private fun testBroken() {
    check(ControlProfiles.parse("") == null, "an empty file is not a list")
    check(ControlProfiles.parse("{}") == null, "a file without layouts is not a list")
    check(ControlProfiles.parse("{\"profiles\": []}") == null, "no layouts is not a list")
    check(ControlProfiles.parse("not json at all") == null, "garbage is not a list")
    val dup = ControlProfiles.parse("""{"version": 2, "selected": "nope", "profiles": [
        {"id": "x", "name": "A", "type": "GAMEPAD", "template": "", "elements": [
            {"id": "c1", "kind": "BUTTON", "bind": "KEY", "codes": [49]}, {"id": "c1", "kind": "BUTTON", "bind": "KEY", "codes": [14]}, 17, "text"]},
        {"id": "x", "name": "B", "type": "KBM", "template": "", "elements": []}]}""")
    check(dup != null, "a hand-edited file is read")
    dup ?: return
    eq(dup.selectedId, dup.profiles[0].id, "an unknown selection falls to the first layout")
    check(dup.profiles[0].id != dup.profiles[1].id, "two layouts never share an id")
    val ids = dup.profiles[0].elements.map { it.id }
    eq(ids.size, ids.toSet().size, "two controls never share an id")
    eq(dup.profiles[0].elements.count { it.bind == ControlElement.Bind.KEY }, 2, "both keys are kept")
    check(dup.profiles[1].elements.any { it.bind == ControlElement.Bind.SETTINGS }, "an empty layout gets its gear")
}

/** The clear space between two controls in pixels, by their outlines (round, pill, rounded box); below zero they lie on each other. */
private fun gap(a: ControlsEngine.Item, b: ControlsEngine.Item): Float {
    fun corner(i: ControlsEngine.Item): Float {
        val m = min(i.hw, i.hh)
        return when {
            i.isStick || i.el.shape == ControlElement.Shape.CIRCLE || i.el.shape == ControlElement.Shape.PILL -> m
            i.el.shape == ControlElement.Shape.ROUNDED -> m * 0.42f
            else -> m * 0.14f
        }
    }
    fun half(i: ControlsEngine.Item, wide: Boolean): Float {
        val round = i.isStick || i.el.shape == ControlElement.Shape.CIRCLE
        return (if (round) min(i.hw, i.hh) else if (wide) i.hw else i.hh) - corner(i)
    }
    val dx = abs(a.cx - b.cx) - half(a, true) - half(b, true)
    val dy = abs(a.cy - b.cy) - half(a, false) - half(b, false)
    val apart = if (dx < 0f && dy < 0f) max(dx, dy) else hypot(max(dx, 0f), max(dy, 0f))
    return apart - corner(a) - corner(b)
}

/** The console template sits where the game's own layout has it (pixels measured in the owner's 2796 x 1290 screenshot, 2 px allowed). */
private fun testConsoleLayout() {
    val p = ControlProfile("c", "c", ControlProfile.Type.GAMEPAD, ControlTemplates.CONSOLE,
        ControlTemplates.build(ControlTemplates.CONSOLE, ControlProfile.Type.GAMEPAD).toMutableList())
    val e = engineFor(p, Recorder())
    e.layout(2796f, 1290f, 1f)
    val want = mapOf("lt" to (2335f to 405f), "rt" to (2601f to 405f), "lb" to (2314.5f to 642.5f), "rb" to (2625f to 642.5f),
        "options" to (827f to 563f), "menu" to (1997f to 562f), "dpad" to (610f to 1051f), "lstick" to (350f to 660f),
        "rstick" to (2070f to 1099f), "l3" to (1760f to 1020f), "r3" to (1760f to 1180f), "y" to (2518f to 860f),
        "x" to (2379f to 975f), "b" to (2656f to 975f), "a" to (2518f to 1088f))
    for ((id, xy) in want) {
        val it = e.items.first { i -> i.el.id == id }
        check(abs(it.cx - xy.first) <= 2f && abs(it.cy - xy.second) <= 2f, "console $id at ${it.cx}, ${it.cy}, wanted ${xy.first}, ${xy.second}")
        check(it.el.console, "console $id has the console look")
    }
    eq(e.items.first { i -> i.el.id == "lt" }.el.shape, ControlElement.Shape.TRIGGER, "the triggers are domed")
}

private fun testTemplates() {
    for (type in ControlProfile.Type.values()) {
        val offered = ControlTemplates.choices(type, "").map { it.first }
        val own = ControlTemplates.choices(type, GameProfiles.CP2077).map { it.first }
        eq(offered.size, own.size, "a game's own keys stand in place of the general ones")
        for (t in (offered + own).toSet() + ControlTemplates.EMPTY) {
            val p = ControlProfile("p", t, type, t, ControlTemplates.build(t, type).toMutableList())
            val names = p.elements.map { it.id }
            eq(names.size, names.toSet().size, "template $t: unique ids")
            eq(p.elements.count { it.bind == ControlElement.Bind.SETTINGS }, 1, "template $t: one gear")
            eq(p.elements.count { it.bind == ControlElement.Bind.KEYBOARD }, 1, "template $t: one keyboard button")
            val text = MiniJson.write(p.toJson(), 1)
            val back = ControlProfile.fromJson(MiniJson.parseObject(text))
            eq(MiniJson.write(back.toJson(), 1), text, "template $t: write / read round trip")
            // On a phone's screen and on a tablet's nothing hangs off the edge and no two buttons lie on each other.
            for ((w, h) in listOf(W to H, 1600f to 900f, 1395f to 900f)) {
                val e = engineFor(p, Recorder())
                e.layout(w, h, 1f)
                for (it in e.items) {
                    val x = it.el.ax * w + it.el.dx * e.unit
                    val y = it.el.ay * h + it.el.dy * e.unit
                    check(it.el.isZone || (x - it.hw >= -0.5f && x + it.hw <= w + 0.5f && y - it.hh >= -0.5f && y + it.hh <= h + 0.5f),
                        "template $t on ${w.toInt()} x ${h.toInt()}: ${it.el.id} is on screen")
                }
                for (state in listOf("game", "menus", "menus, mouse")) {
                    e.menuMode = state != "game"
                    e.pointerMouse = state == "menus, mouse"
                    val seen = e.items.filter { !it.el.isZone && e.shown(it) }
                    for (i in seen.indices) for (j in i + 1 until seen.size) check(gap(seen[i], seen[j]) >= 0f,
                        "template $t on ${w.toInt()} x ${h.toInt()}, $state: ${seen[i].el.id} and ${seen[j].el.id} do not overlap")
                }
            }
            // What is there in the game is there before it begins: only an area, where the finger is the cursor, is not.
            val e = engineFor(p, Recorder())
            val game = e.items.filter { !it.el.isZone && e.shown(it) }
            e.menuMode = true
            for (it in game) check(e.shown(it), "template $t: ${it.el.id} is on screen in menus too")
        }
        // Two templates in the list are told apart at a glance: less than half of what they show stands in the same place.
        for (list in listOf(offered, own)) for (i in list.indices) for (j in i + 1 until list.size) {
            fun items(t: String) = engineFor(ControlProfile("p", t, type, t, ControlTemplates.build(t, type).toMutableList()), Recorder())
                .items.filter { !it.isService && it.el.bind != ControlElement.Bind.RIGHT_CLICK_NEXT }
            val a = items(list[i])
            val b = items(list[j])
            val same = a.count { x -> b.any { y -> x.el.isZone == y.el.isZone && x.el.kind == y.el.kind && hypot(x.cx - y.cx, x.cy - y.cy) < 4f * 9f && abs(x.hw - y.hw) < 1.5f * 9f } }
            check(same * 2 < max(a.size, b.size), "templates ${list[i]} and ${list[j]} differ ($same of ${max(a.size, b.size)} alike)")
        }
    }
    eq(MiniJson.write(ControlProfile("p", "", ControlProfile.Type.KBM, "", ControlTemplates.build(ControlTemplates.FPS, ControlProfile.Type.KBM).toMutableList()).toJson(), 0),
        MiniJson.write(ControlProfile("p", "", ControlProfile.Type.KBM, "", ControlTemplates.build(ControlTemplates.SHOOTER_KBM, ControlProfile.Type.KBM).toMutableList()).toJson(), 0),
        "a layout made from the former FPS template goes back to the shooter")
    eq(ControlTemplates.kbmTemplateFor("cp2077"), ControlTemplates.KBM_CP2077, "the Cyberpunk profile brings its keys")
    eq(ControlTemplates.kbmTemplateFor(""), ControlTemplates.KBM, "other games get the general keys")
    val shooter = ControlTemplates.build(ControlTemplates.SHOOTER, ControlProfile.Type.GAMEPAD)
    check(shooter.any { it.aim && it.codes.contentEquals(intArrayOf(PadButtons.RT)) }, "the shooter has a fire button that aims")
    check(shooter.any { it.kind == ControlElement.Kind.TOUCHPAD }, "the shooter has a touch camera")
    check(shooter.any { it.press == ControlElement.Press.TOGGLE }, "the shooter has a toggle")
}

private fun testImportExport() {
    val all = ControlProfiles.defaults(ControlTemplates.KBM, touchFirst = false)
    eq(all.selectedId, ControlProfiles.ID_GAMEPAD, "a new game starts on the gamepad")
    val custom = all.add("Mine", ControlProfile.Type.GAMEPAD, ControlTemplates.SHOOTER)
    custom.elements.first { it.id == "fire" }.sens = 150
    val text = all.exportText(custom)
    val other = ControlProfiles.defaults(ControlTemplates.KBM, touchFirst = true)
    eq(other.selectedId, ControlProfiles.ID_KBM, "the old touch choice starts on keyboard and mouse")
    val added = other.importText(text)
    eq(added.size, 1, "one layout imported")
    eq(other.profiles.size, 3, "the import is added, nothing replaced")
    eq(added[0].name, "Mine", "the imported name")
    eq(added[0].elements.first { it.id == "fire" }.sens, 150, "the imported values")
    check(other.profiles.map { it.id }.toSet().size == 3, "the import gets its own id")
    eq(other.importText(text)[0].name, "Mine (2)", "a second import of the same name is told apart")
    eq(other.importText(all.serialize()).size, 3, "a whole controls.json imports every layout")
    eq(other.importText(V1).size, 2, "a version 1 file imports too")
    eq(other.importText("hello").size, 0, "text that is not a layout imports nothing")
    eq(other.importText("{\"profile\": {\"id\": \"x\"}}").size, 0, "a layout without controls is not imported")
    check(!other.remove(ControlProfiles.ID_GAMEPAD), "a built-in layout cannot be removed")
    check(other.remove(added[0].id), "an imported layout can be removed")
    val n = other.profiles.size
    other.select(other.profiles.last().id)
    other.selectNext()
    eq(other.selectedId, other.profiles.first().id, "the next layout after the last is the first")
    eq(other.profiles.size, n, "switching adds nothing")
}

private fun testHistory() {
    val p = profile(ControlProfile.Type.KBM, ControlTemplates.key("k", MacKeys.E, "E", 0.5f, 0.5f, 0f, 0f, 6f))
    val h = EditHistory()
    val el = { p.elements.first { it.id == "k" } }
    check(!h.canUndo && !h.canRedo, "a new history is empty")
    // A drag: many marks with one key are one step.
    var t = 1000L
    for (i in 1..10) {
        h.mark(p.elementsText(), "move:k", t)
        el().dx = i.toFloat()
        t += 16
    }
    t += 5000
    h.mark(p.elementsText(), null, t)
    el().label = "Use"
    eq(el().dx, 10f, "before undo")
    check(p.restoreElements(h.undo(p.elementsText()) ?: ""), "undo of the rename")
    eq(el().label, "E", "the rename is undone")
    eq(el().dx, 10f, "the drag is still there")
    check(p.restoreElements(h.undo(p.elementsText()) ?: ""), "undo of the drag")
    eq(el().dx, 0f, "the whole drag is one step")
    check(h.undo(p.elementsText()) == null, "nothing further to undo")
    check(p.restoreElements(h.redo(p.elementsText()) ?: ""), "redo of the drag")
    eq(el().dx, 10f, "the drag is back")
    check(p.restoreElements(h.redo(p.elementsText()) ?: ""), "redo of the rename")
    eq(el().label, "Use", "the rename is back")
    check(!h.canRedo, "nothing further to redo")
    h.undo(p.elementsText())?.let { p.restoreElements(it) }
    h.mark(p.elementsText(), null, t + 9000)
    el().label = "Other"
    check(!h.canRedo, "a new change drops the redo list")
    check(!p.restoreElements("garbage"), "a broken state is refused")
    eq(el().label, "Other", "and changes nothing")
}

private fun testMath() {
    eq(ControlMath.response(0.05f, 10, 100), 0f, "inside the dead zone")
    check(abs(ControlMath.response(0.55f, 10, 100) - 0.5f) < 1e-4f, "the range starts after the dead zone")
    eq(ControlMath.response(1f, 10, 200), 1f, "full deflection is full with any curve")
    check(abs(ControlMath.response(0.5f, 0, 200) - 0.25f) < 1e-4f, "the precise curve squares")
    eq(ControlMath.sector(0f, -10f, 4), 0, "up is sector 0")
    eq(ControlMath.sector(10f, 0f, 4), 1, "right is sector 1")
    eq(ControlMath.sector(0f, 10f, 4), 2, "down is sector 2")
    eq(ControlMath.sector(-10f, 0f, 4), 3, "left is sector 3")
    eq(ControlMath.sector(-1f, -10f, 4), 0, "just left of up is still sector 0")
    eq(ControlMath.sector(5f, 5f, 8), 3, "eight sectors: down-right")
    // Snapping: a control dragged near the middle, near another control's centre line, else to the grid.
    val u = 9f
    val others = listOf(ControlSnap.Box(300f, 700f, 50f, 50f))
    val mid = ControlSnap.snap(W / 2f + 5f, 400f, 40f, 40f, others, W, H, u, 1f)
    eq(mid.cx, W / 2f, "snaps to the middle of the screen")
    eq(mid.guideX, W / 2f, "and shows the guide there")
    val line = ControlSnap.snap(600f, 704f, 40f, 40f, others, W, H, u, 1f)
    eq(line.cy, 700f, "snaps to another control's centre line")
    val edge = ControlSnap.snap(600f, 700f - 50f + 40f + 4f, 40f, 40f, others, W, H, u, 1f)
    eq(edge.cy, 690f, "snaps top edge to top edge")
    eq(edge.guideY, 650f, "the guide is on that edge")
    val grid = ControlSnap.snap(1203f, 207f, 40f, 40f, emptyList(), W, H, u, 1f)
    check(abs((grid.cx - W / 2f) / u - Math.round((grid.cx - W / 2f) / u)) < 1e-3f, "falls on the grid, counted from the anchor")
    check(grid.guideX.isNaN(), "the grid shows no guide")
    val free = ControlSnap.snap(1203f, 207f, 40f, 40f, emptyList(), W, H, u, 0f)
    eq(free.cx, 1203f, "no grid: stays where the finger put it")
}

/** The editor's helpers: a free place for a new control, several controls moved together, the pictures buttons are picked on. */
private fun testEditorHelpers() {
    fun box(cx: Float, cy: Float, hw: Float, hh: Float) = ControlSnap.Box(cx, cy, hw, hh)
    fun lies(p: Pair<Float, Float>, hw: Float, hh: Float, b: ControlSnap.Box) = abs(p.first - b.cx) < hw + b.hw - 0.01f && abs(p.second - b.cy) < hh + b.hh - 0.01f
    eq(ControlPlace.free(500f, 300f, 40f, 40f, emptyList(), 1000f, 600f, 8f), 500f to 300f, "an empty screen: right where it was asked for")
    eq(ControlPlace.free(5f, 590f, 40f, 40f, emptyList(), 1000f, 600f, 8f), 40f to 560f, "never over the edge")
    val mid = box(500f, 300f, 60f, 60f)
    val near = ControlPlace.free(500f, 300f, 40f, 40f, listOf(mid), 1000f, 600f, 8f)
    check(!lies(near, 40f, 40f, mid), "beside what is there: $near")
    check(abs(near.first - 500f) + abs(near.second - 300f) < 130f, "and close to where it was asked for: $near")
    val most = listOf(box(350f, 300f, 350f, 300f), box(850f, 150f, 150f, 150f))
    val left = ControlPlace.free(100f, 100f, 60f, 60f, most, 1000f, 600f, 8f)
    check(most.none { lies(left, 60f, 60f, it) }, "the only free corner is found: $left")
    val full = listOf(box(500f, 300f, 500f, 300f), box(250f, 300f, 250f, 300f))
    check(ControlPlace.free(100f, 300f, 60f, 60f, full, 1000f, 600f, 8f).first >= 560f, "a full screen: where it covers the least")
    val wide = ControlPlace.free(500f, 300f, 800f, 40f, emptyList(), 1000f, 600f, 8f)
    eq(wide.first, 500f, "wider than the screen: in its middle")

    val two = listOf(box(100f, 100f, 50f, 50f), box(900f, 300f, 50f, 50f))
    eq(ControlPlace.together(two, 20f, -20f, 1000f, 600f), 20f to -20f, "together, with room")
    eq(ControlPlace.together(two, 200f, -200f, 1000f, 600f), 50f to -50f, "together, as far as the first one at the edge")
    eq(ControlPlace.together(two, -200f, 400f, 1000f, 600f), -50f to 250f, "together, the other way")
    eq(ControlPlace.together(listOf(box(20f, 100f, 50f, 50f)), -10f, 0f, 1000f, 600f).first, 0f, "one over the edge already goes no further")

    val all = ControlProfiles.defaults("", true)
    val name = all.selected.name
    eq(all.freeName("Mine"), "Mine", "a free name stays")
    eq(all.freeName(name), "$name 2", "a taken name gets a number")
    all.duplicate(all.selected, "$name 2")
    eq(all.freeName(name), "$name 3", "the next number")

    for ((what, pic) in listOf("keyboard" to PressMaps.keyboard, "gamepad" to PressMaps.gamepad, "mouse" to PressMaps.mouse)) {
        for (s in pic.spots) check(s.x >= -0.01f && s.y >= -0.01f && s.x + s.w <= pic.w + 0.01f && s.y + s.h <= pic.h + 0.01f, "$what: ${s.text} is inside the picture")
        pic.spots.forEachIndexed { i, a ->
            for (b in pic.spots.drop(i + 1)) if (a.round && b.round) check(
                kotlin.math.hypot(a.x + a.w / 2 - b.x - b.w / 2, a.y + a.h / 2 - b.y - b.h / 2) >= (a.w + b.w) / 2, "$what: the round ${a.text} and ${b.text} do not touch")
            else check(minOf(a.x + a.w, b.x + b.w) - maxOf(a.x, b.x) < 0.01f || minOf(a.y + a.h, b.y + b.h) - maxOf(a.y, b.y) < 0.01f,
                "$what: ${a.text} and ${b.text} do not lie on one another")
        }
        eq(pic.spots.map { it.action }.toSet().size, pic.spots.size, "$what: nothing twice")
    }
    eq(PressMaps.keyboard.spots.map { it.action.code }.sorted(), MacKeys.ALL.map { it.first }.sorted(), "every key there is, once")
    eq(PressMaps.gamepad.spots.map { it.action.code }.sorted(), PadButtons.ALL.map { it.first }.sorted(), "every button of the gamepad, once")
}

private fun testLayout() {
    val el = ControlTemplates.key("k", MacKeys.E, "E", 1f, 1f, -20f, -30f, 6f)
    val rec = Recorder()
    val e = engineFor(profile(ControlProfile.Type.KBM, el), rec)
    val it = e.item("k")
    eq(it.cx, W - 20f * 9f, "anchored to the right edge")
    eq(it.cy, H - 30f * 9f, "anchored to the bottom edge")
    it.cx = 200f
    it.cy = 100f
    e.commit(it)
    eq(el.ax, 0f, "moved to the left third: anchored left")
    eq(el.ay, 0f, "moved to the top third: anchored top")
    e.layout(W, H, 1f)
    check(abs(it.cx - 200f) < 1e-2f && abs(it.cy - 100f) < 1e-2f, "commit and layout agree")
    // The overall scale grows a control around its anchor.
    e.layout(W, H, 1.5f)
    check(abs(it.hw - 6f * 9f * 1.5f) < 1e-3f, "scale grows the size")
    check(abs(it.cx - 200f * 1.5f) < 1e-3f, "and the distance from the anchor")
}

private fun testButtons() {
    val rec = Recorder()
    val run = ControlTemplates.key("run", MacKeys.SHIFT, "Run", 0f, 0f, 20f, 20f, 6f, press = ControlElement.Press.TOGGLE)
    val use = ControlTemplates.key("use", MacKeys.E, "Use", 0f, 0f, 40f, 20f, 6f).apply { alt = ControlAction.key(MacKeys.R) }
    val layer = ControlElement("layer", ControlElement.Kind.BUTTON, ControlElement.Bind.LAYER, ax = 0f, ay = 0f, dx = 60f, dy = 20f)
    val turbo = ControlTemplates.mouse("turbo", 0, "T", 0f, 0f, 80f, 20f, 6f, press = ControlElement.Press.TURBO).apply { turboHz = 10 }
    val macro = ControlElement("macro", ControlElement.Kind.BUTTON, ControlElement.Bind.MACRO, ax = 0f, ay = 0f, dx = 100f, dy = 20f).apply {
        steps += ControlAction.key(MacKeys.Q)
        steps += ControlAction.key(MacKeys.W)
        steps += ControlAction.mouse(1)
        stepMs = 40
    }
    val chord = ControlElement("chord", ControlElement.Kind.BUTTON, ControlElement.Bind.MACRO, ax = 0f, ay = 0f, dx = 120f, dy = 20f).apply {
        steps += ControlAction.key(MacKeys.CONTROL)
        steps += ControlAction.key(MacKeys.C)
        chord = true
    }
    val shift2 = ControlTemplates.key("shift2", MacKeys.SHIFT, "Shift", 0f, 0f, 140f, 20f, 6f)
    val e = engineFor(profile(ControlProfile.Type.KBM, run, use, layer, turbo, macro, chord, shift2), rec)
    fun at(id: String) = e.item(id).let { it.cx to it.cy }
    var t = 1000L

    // Hold.
    var (x, y) = at("use")
    e.pointerDown(1, x, y, t)
    check(MacKeys.E in rec.keys, "a held key is down")
    check(rec.haptics == 1, "a press asks for the vibration")
    e.pointerUp(1, x, y, t + 50)
    check(rec.idle, "and up when the finger leaves")

    // Toggle: tap on, tap off; a second control holding the same key does not let it go early.
    at("run").let { x = it.first; y = it.second }
    e.pointerDown(1, x, y, t)
    e.pointerUp(1, x, y, t + 30)
    check(MacKeys.SHIFT in rec.keys, "toggle: stays down after the tap")
    check(e.item("run").latched, "toggle: latched")
    val (sx, sy) = at("shift2")
    e.pointerDown(2, sx, sy, t + 40)
    e.pointerUp(2, sx, sy, t + 60)
    check(MacKeys.SHIFT in rec.keys, "a key two controls hold stays down while one still holds it")
    eq(rec.log.count { it == "+Shift" }, 1, "and is pressed once")
    e.pointerDown(1, x, y, t + 100)
    e.pointerUp(1, x, y, t + 130)
    check(rec.idle, "toggle: the second tap lets go")

    // The shift layer: while it is held, a button with an alternative sends it; it lets go of what it pressed.
    val (lx, ly) = at("layer")
    val (ux, uy) = at("use")
    e.pointerDown(1, lx, ly, t)
    check(e.layerOn, "the layer is on while held")
    e.pointerDown(2, ux, uy, t)
    check(MacKeys.R in rec.keys && MacKeys.E !in rec.keys, "with the layer on the alternative is sent")
    e.pointerUp(1, lx, ly, t + 20)
    check(MacKeys.R in rec.keys, "letting go of the layer first keeps what was pressed")
    e.pointerUp(2, ux, uy, t + 40)
    check(rec.idle, "and the button lets go of the alternative, not of its own key")

    // Turbo: pressed again and again while held.
    rec.log.clear()
    val (tx, ty) = at("turbo")
    t = 5000L
    e.pointerDown(1, tx, ty, t)
    check(0 in rec.mouse, "turbo: down at once")
    t = e.run(t, 500)
    val presses = rec.log.count { it == "+M0" }
    check(presses in 4..6, "turbo at 10 Hz presses about five times in half a second (got $presses)")
    e.pointerUp(1, tx, ty, t)
    check(rec.idle, "turbo: up when released, whatever the phase")

    // A macro in sequence: each step down and up in order, by itself after a tap.
    rec.log.clear()
    val (mx, my) = at("macro")
    t = 9000L
    e.pointerDown(1, mx, my, t)
    e.pointerUp(1, mx, my, t + 10)
    check(e.busy, "a playing macro keeps the engine ticking")
    t = e.run(t + 10, 400)
    eq(rec.log, listOf("+Q", "-Q", "+W", "-W", "+M1", "-M1"), "macro: steps in order")
    check(rec.idle && !e.item("macro").running, "macro: finished and nothing held")
    check(!e.busy, "an idle engine asks for no ticks")

    // A chord: every step together while held.
    val (cx, cy) = at("chord")
    e.pointerDown(1, cx, cy, t)
    check(MacKeys.CONTROL in rec.keys && MacKeys.C in rec.keys, "chord: both keys down")
    e.pointerUp(1, cx, cy, t + 30)
    check(rec.idle, "chord: both up")
}

private fun testShooterKbm() {
    val rec = Recorder()
    val p = ControlProfile("s", "Shooter", ControlProfile.Type.KBM, ControlTemplates.SHOOTER_KBM,
        ControlTemplates.build(ControlTemplates.SHOOTER_KBM, ControlProfile.Type.KBM).toMutableList())
    p.elements += ControlTemplates.radial("weapons", "W", listOf(MacKeys.K1, MacKeys.K2, MacKeys.K3, MacKeys.K4)).apply { ax = 1f; ay = 1f; dx = -9f; dy = -80f }
    val e = engineFor(p, rec)
    val fire = e.item("fire")
    val move = e.item("move")
    var t = 1000L

    // The left thumb walks: the floating stick's centre is where it lands.
    val mx = move.cx - 60f
    val my = move.cy + 40f
    e.pointerDown(1, mx, my, t)
    eq(move.ox, mx, "floating stick: the centre is under the thumb")
    check(rec.keys.isEmpty(), "floating stick: nothing pressed at its centre")
    val r = e.stickRadius(move)
    e.pointerMove(1, mx, my - r * 0.6f, t + 10)
    check(rec.keys == setOf(MacKeys.W), "floating stick: up is W")
    e.pointerMove(1, mx, my - r * 1.0f, t + 20)
    check(rec.keys == setOf(MacKeys.W, MacKeys.SHIFT), "run stick: at the edge it holds Shift")
    e.pointerMove(1, mx, my - r * 0.6f, t + 30)
    check(rec.keys == setOf(MacKeys.W), "run stick: back from the edge it lets Shift go")

    // The right thumb fires and aims with the same finger, while the left one keeps walking.
    e.pointerDown(2, fire.cx, fire.cy, t + 40)
    check(0 in rec.mouse, "fire: the button is held")
    eq(rec.moveX, 0f, "fire: a still finger does not turn the camera")
    e.pointerMove(2, fire.cx + 2f, fire.cy, t + 45)
    eq(rec.moveX, 0f, "fire: a tremor does not turn the camera")
    for (i in 1..20) e.pointerMove(2, fire.cx + i * 10f, fire.cy - i * 5f, t + 50 + i * 8)
    check(rec.moveX > 50f, "fire and aim: dragging right turns right (${rec.moveX})")
    check(rec.moveY < -20f, "fire and aim: dragging up turns up (${rec.moveY})")
    check(0 in rec.mouse, "fire and aim: still firing while aiming, far off the button")
    check(MacKeys.W in rec.keys, "fire and aim: the other thumb still walks")
    e.pointerUp(2, fire.cx + 200f, fire.cy - 100f, t + 300)
    check(0 !in rec.mouse, "fire: released")
    e.pointerUp(1, mx, my - r * 0.6f, t + 320)
    check(rec.idle, "both thumbs up: nothing held")

    // The camera area: a swipe is mouse movement at its own speed; a button standing on it wins the touch.
    val look = e.item("look")
    rec.moveX = 0f
    rec.moveY = 0f
    val lx = look.cx
    val ly = look.cy - look.hh + 30f
    check(e.items.none { it !== look && !it.el.isZone && e.shown(it) && it.hit(lx, ly, 12f) }, "test point is free of buttons")
    e.pointerDown(3, lx, ly, t)
    e.pointerMove(3, lx + 90f, ly, t + 10)
    val base = rec.moveX
    check(abs(base - 90f * 600f / H) < 0.5f, "touch camera: a swipe is look points by the short side ($base)")
    look.el.sens = 200
    look.el.invertY = true
    e.pointerMove(3, lx + 180f, ly + 10f, t + 20)
    check(abs(rec.moveX - base * 3f) < 1f, "touch camera: its own speed")
    check(rec.moveY < 0f, "touch camera: inverted up / down")
    e.pointerUp(3, lx + 180f, ly + 10f, t + 30)
    look.el.sens = 100
    look.el.invertY = false

    // The radial menu: hold, slide to a sector, let go.
    val wheel = e.item("weapons")
    rec.log.clear()
    e.pointerDown(1, wheel.cx, wheel.cy, t)
    e.pointerMove(1, wheel.cx + 150f, wheel.cy, t + 20)
    eq(wheel.sector, 1, "radial: sliding right picks the second sector")
    e.pointerUp(1, wheel.cx + 150f, wheel.cy, t + 40)
    eq(rec.log, listOf("+2"), "radial: its key is tapped")
    t = e.run(t + 40, 200)
    eq(rec.log, listOf("+2", "-2"), "radial: and released by itself")
    e.pointerDown(1, wheel.cx, wheel.cy, t)
    e.pointerUp(1, wheel.cx, wheel.cy, t + 20)
    eq(rec.log.size, 2, "radial: letting go in the middle does nothing")

    // A finger whose "up" never comes (the system took the gesture): what it held is let go.
    e.pointerDown(5, fire.cx, fire.cy, t)
    e.pointerDown(6, mx, my, t)
    e.pointerMove(6, mx + r, my, t + 10)
    check(0 in rec.mouse && MacKeys.D in rec.keys, "two fingers hold fire and D")
    e.syncPointers(intArrayOf(6), t + 20)
    check(0 !in rec.mouse && MacKeys.D in rec.keys, "a lost finger lets go of fire; the other keeps D")
    e.syncPointers(IntArray(0), t + 30)
    check(rec.idle, "all fingers lost: nothing held")
    eq(e.pointerCount, 0, "and none counted")

    // Going to the background with a latch on: reset lets go of everything.
    val aim = e.item("aim")
    e.pointerDown(1, aim.cx, aim.cy, t)
    e.pointerUp(1, aim.cx, aim.cy, t + 20)
    check(1 in rec.mouse && aim.latched, "aim is latched")
    e.pointerDown(2, fire.cx, fire.cy, t + 30)
    e.reset()
    check(rec.idle && !aim.latched, "reset: latches and held buttons are released")

    // Hide: only the service buttons are left, the camera swipe still works; the next tap brings them back.
    val hide = e.item("hide")
    e.pointerDown(1, hide.cx, hide.cy, t)
    e.pointerUp(1, hide.cx, hide.cy, t + 20)
    check(e.hidden, "hide: on")
    check(!e.shown(fire) && e.shown(hide) && e.shown(e.items.first { it.el.bind == ControlElement.Bind.SETTINGS }), "hide: only service buttons are shown")
    e.pointerDown(1, fire.cx, fire.cy, t + 30)
    check(0 !in rec.mouse, "hide: a hidden button takes no touch")
    rec.moveX = 0f
    e.pointerMove(1, fire.cx + 50f, fire.cy, t + 40)
    check(rec.moveX > 0f, "hide: the free screen still turns the camera")
    e.pointerUp(1, fire.cx + 50f, fire.cy, t + 50)
    e.pointerDown(1, hide.cx, hide.cy, t + 60)
    e.pointerUp(1, hide.cx, hide.cy, t + 80)
    check(!e.hidden && e.shown(fire), "hide: off again")

    // The gear is a tap; sliding off it cancels.
    val gear = e.items.first { it.el.bind == ControlElement.Bind.SETTINGS }
    e.pointerDown(1, gear.cx, gear.cy, t)
    e.pointerUp(1, gear.cx, gear.cy, t + 20)
    eq(rec.services, listOf(ControlElement.Bind.SETTINGS), "the gear's tap reaches the activity")
    e.pointerDown(1, gear.cx, gear.cy, t)
    e.pointerMove(1, gear.cx + 300f, gear.cy + 300f, t + 10)
    e.pointerUp(1, gear.cx + 300f, gear.cy + 300f, t + 20)
    eq(rec.services.size, 1, "sliding off the gear cancels the tap")

    // Menus: the finger is the cursor; the buttons stay, the areas of the stick and the camera go.
    e.menuMode = true
    check(e.shown(fire) && !e.shown(move) && !e.shown(look), "menus: the buttons are shown, the areas are not")
    e.pointerDown(1, 500f, 450f, t)
    eq(rec.cursor, 0.25f to 0.5f, "menus: the cursor goes under the finger")
    check(rec.mouse.isEmpty(), "menus: the click waits a moment (a second finger would scroll)")
    t = e.run(t, 100)
    check(0 in rec.mouse, "menus: then the left button goes down")
    e.pointerUp(1, 500f, 450f, t)
    check(rec.idle, "menus: and up with the finger")
    e.pointerDown(1, 500f, 450f, t)
    e.pointerDown(2, 600f, 450f, t + 10)
    e.pointerMove(2, 600f, 450f + 4f * e.unit * 2.5f, t + 20)
    check(rec.scroll == 2f && rec.mouse.isEmpty(), "menus: two fingers scroll and do not click")
    e.pointerUp(2, 600f, 500f, t + 30)
    e.pointerUp(1, 500f, 450f, t + 40)
    check(rec.idle, "menus: nothing held after the scroll")
    // A quick tap: the game sees the cursor there first, then the button down for a moment.
    t += 1000
    rec.log.clear()
    e.pointerDown(1, 700f, 450f, t)
    e.pointerUp(1, 700f, 450f, t + 20)
    check(rec.log.isEmpty() && e.busy, "menus: a quick tap waits its time too")
    t = e.run(t + 20, 70)
    eq(rec.log, listOf("+M0"), "menus: then its button goes down, and stays for a moment")
    t = e.run(t, 60)
    eq(rec.log, listOf("+M0", "-M0"), "menus: one click")
    check(!e.busy, "menus: and nothing is left to do")
    // Two quick taps after one another are two clicks, the first at its own place.
    rec.log.clear()
    e.pointerDown(1, 700f, 450f, t)
    e.pointerUp(1, 700f, 450f, t + 20)
    e.pointerDown(1, 900f, 450f, t + 50)
    eq(rec.log, listOf("+M0", "-M0"), "menus: a second finger ends the first click before the cursor goes on")
    e.pointerUp(1, 900f, 450f, t + 70)
    t = e.run(t + 70, 200)
    eq(rec.log, listOf("+M0", "-M0", "+M0", "-M0"), "menus: two clicks")
    // One that the system takes away is none.
    rec.log.clear()
    e.pointerDown(1, 700f, 450f, t)
    e.syncPointers(intArrayOf(), t + 20)
    t = e.run(t + 20, 200)
    check(rec.log.isEmpty() && rec.idle, "menus: a touch that was taken away is no click")
}

private fun testShooterPad() {
    val rec = Recorder()
    val p = ControlProfile("s", "Shooter", ControlProfile.Type.GAMEPAD, ControlTemplates.SHOOTER,
        ControlTemplates.build(ControlTemplates.SHOOTER, ControlProfile.Type.GAMEPAD).toMutableList())
    val e = engineFor(p, rec)
    val fire = e.item("fire")
    var t = 1000L
    e.pointerDown(1, fire.cx, fire.cy, t)
    eq(rec.pad[6], 1f, "fire: the right trigger is pulled")
    eq(rec.pad[3], 0f, "fire: the camera is still")
    // Dragging right and up at a steady speed: the right stick leans that way.
    for (i in 1..30) {
        t += 8
        e.pointerMove(1, fire.cx + i * 8f, fire.cy - i * 4f, t)
        e.tick(t)
    }
    check(rec.pad[3] > 0.3f, "fire and aim: the right stick leans right (${rec.pad[3]})")
    check(rec.pad[4] > 0.15f, "fire and aim: and up (${rec.pad[4]})")
    eq(rec.pad[6], 1f, "fire and aim: the trigger stays pulled")
    // The finger stops: the stick comes back by itself.
    t = e.run(t, 300)
    eq(rec.pad[3], 0f, "a stopped finger lets the stick go back")
    eq(rec.pad[6], 1f, "the trigger is still pulled")
    e.pointerUp(1, fire.cx + 240f, fire.cy - 120f, t)
    t = e.run(t, 100)
    check(rec.idle, "released: the pad is neutral")
    check(!e.busy, "and the engine is at rest")

    // The floating left stick with the run button at its edge.
    val move = e.item("move")
    val r = e.stickRadius(move)
    e.pointerDown(1, move.cx, move.cy, t)
    e.pointerMove(1, move.cx + r * 0.04f, move.cy, t + 8)
    eq(rec.pad[1], 0f, "the stick's dead zone holds a resting thumb")
    e.pointerMove(1, move.cx + r * 0.5f, move.cy, t + 16)
    check(rec.pad[1] > 0.4f && rec.pad[1] < 0.5f, "past the dead zone the range starts from zero (${rec.pad[1]})")
    e.pointerMove(1, move.cx, move.cy - r * 2f, t + 24)
    check(rec.pad[2] > 0.99f, "pushed past the rim it is full deflection (${rec.pad[2]})")
    check(rec.buttons and (1 shl PadButtons.L3) != 0, "run stick: L3 is held at the edge")
    check(move.oy < move.cy, "the floating centre follows the thumb past the rim")
    e.pointerUp(1, move.cx, move.cy - r * 2f, t + 32)
    check(rec.idle, "stick released: neutral")

    // The toggle on the left trigger, a roll of the thumb across two face buttons.
    val aim = e.item("aim")
    e.pointerDown(1, aim.cx, aim.cy, t)
    e.pointerUp(1, aim.cx, aim.cy, t + 20)
    eq(rec.pad[5], 1f, "toggle: the left trigger stays pulled")
    val jump = e.item("jump")
    val crouch = e.item("crouch")
    e.pointerDown(2, jump.cx, jump.cy, t + 30)
    check(rec.buttons == (1 shl PadButtons.A), "A is down")
    e.pointerMove(2, crouch.cx, crouch.cy, t + 40)
    check(rec.buttons == (1 shl PadButtons.B), "the thumb rolled from A to B")
    e.pointerUp(2, crouch.cx, crouch.cy, t + 50)
    eq(rec.buttons, 0, "buttons up")
    eq(rec.pad[5], 1f, "the latch survives other presses")
    e.pointerDown(1, aim.cx, aim.cy, t + 60)
    e.pointerUp(1, aim.cx, aim.cy, t + 80)
    check(rec.idle, "toggle off: neutral")

    // The d-pad: eight directions.
    val dpad = e.item("dpad")
    e.pointerDown(1, dpad.cx + dpad.hw * 0.7f, dpad.cy - dpad.hw * 0.7f, t)
    eq(rec.buttons, (1 shl PadButtons.UP) or (1 shl PadButtons.RIGHT), "d-pad: a diagonal presses two arms")
    e.pointerUp(1, dpad.cx, dpad.cy, t + 10)
    check(rec.idle, "d-pad released")

    // A real controller took over: the on-screen ones are off, only gear and keyboard are left.
    e.enabled = false
    check(!e.shown(fire) && !e.shown(e.item("hide")) && e.shown(e.items.first { it.el.bind == ControlElement.Bind.KEYBOARD }),
        "controls off: only the gear and the keyboard button are shown")
    e.pointerDown(1, fire.cx, fire.cy, t)
    e.pointerUp(1, fire.cx, fire.cy, t + 10)
    check(rec.idle, "controls off: a touch does nothing")
    e.enabled = true
}

private fun testGyro() {
    val recK = Recorder()
    val k = engineFor(profile(ControlProfile.Type.KBM, ControlTemplates.mouse("aim", 1, "Aim", 0.5f, 0.5f, 0f, 0f, 6f,
        press = ControlElement.Press.TOGGLE).apply { gyro = true }), recK)
    k.gyro(1f, 0.5f, 0.02f)
    eq(recK.moveX, 0f, "gyroscope off: nothing")
    k.gyroMode = ControlsEngine.GYRO_MARKED
    k.gyro(1f, 0.5f, 0.02f)
    eq(recK.moveX, 0f, "marked buttons: nothing until one is on")
    val aim = k.item("aim")
    k.pointerDown(1, aim.cx, aim.cy, 0L)
    k.pointerUp(1, aim.cx, aim.cy, 10L)
    k.gyro(1f, 0.5f, 0.02f)
    check(recK.moveX > 0f && recK.moveY < 0f, "aim latched: turning right and up moves the mouse right and up")
    val x = recK.moveX
    k.gyroInvertX = true
    k.gyroSens = 200
    k.gyro(1f, 0f, 0.02f)
    check(abs(recK.moveX - (x - 2f * x)) < 1e-3f, "gyroscope speed and inversion")
    val up = recK.moveY
    k.gyro(0f, 0.5f, 0.02f)
    val usual = recK.moveY - up
    k.gyroSensY = 150
    k.gyro(0f, 0.5f, 0.02f)
    check(abs(recK.moveY - up - 2.5f * usual) < 1e-3f, "up and down half as fast again")
    k.gyroSensY = 100
    k.menuMode = true
    val before = recK.moveX
    k.gyro(1f, 0f, 0.02f)
    eq(recK.moveX, before, "in menus the gyroscope does not move the cursor")

    val recP = Recorder()
    val g = engineFor(profile(ControlProfile.Type.GAMEPAD, ControlTemplates.pad("a", PadButtons.A, 0.5f, 0.5f, 0f, 0f, 6f)), recP)
    g.gyroMode = ControlsEngine.GYRO_ALWAYS
    g.gyro(1.2f, -0.6f, 0.02f)
    check(abs(recP.pad[3] - 0.5f) < 1e-3f && abs(recP.pad[4] + 0.25f) < 1e-3f, "a gamepad layout gets the right stick")
    g.gyro(0.001f, 0f, 0.02f)
    eq(recP.pad[3], 0f, "sensor noise is not a turn")
    g.gyro(1.2f, 0f, 0.02f)
    g.gyroMode = ControlsEngine.GYRO_OFF
    g.gyro(0f, 0f, 0f)
    check(recP.idle, "gyroscope switched off: the stick is let go")
}

/** The mouse mode (pointerMouse): a finger steers a pointer of the engine's own while the game's cursor is free. */
private fun testPointer() {
    check(ControlMath.pointerGain(0f) < ControlMath.pointerGain(3f), "a quick finger moves the pointer further")

    val p = ControlProfile("p", "RTS", ControlProfile.Type.KBM, ControlTemplates.RTS,
        ControlTemplates.build(ControlTemplates.RTS, ControlProfile.Type.KBM).toMutableList())
    val rec = Recorder()
    val e = engineFor(p, rec)
    var t = 1000L
    val mode = e.items.first { it.el.bind == ControlElement.Bind.POINTER_MODE }
    e.pointerDown(1, mode.cx, mode.cy, t)
    e.pointerUp(1, mode.cx, mode.cy, t + 20)
    eq(rec.services, listOf(ControlElement.Bind.POINTER_MODE), "the touch / mouse button reaches the activity")
    e.menuMode = true
    check(!e.steering && !e.active(mode), "touch mode by default")
    e.pointerMouse = true
    check(e.steering && e.active(mode), "the mouse mode is on and its button shows it")

    // A tap far from the pointer clicks at the pointer, and the finger does not drag the pointer to itself.
    rec.log.clear()
    e.pointerDown(1, 700f, 300f, t)
    check(rec.mouse.isEmpty(), "a touch alone presses nothing")
    e.pointerMove(1, 702f, 301f, t + 20)
    e.pointerUp(1, 702f, 301f, t + 60)
    eq(rec.cursor, 0.5f to 0.5f, "the click lands at the pointer, not under the finger")
    check(0 in rec.mouse, "a tap presses the left button")
    t = e.run(t + 60, 80)
    check(rec.idle, "and lets it go a moment later")
    eq(rec.log, listOf("+M0", "-M0"), "one click")
    t += 1000

    // Steering: the pointer moves with the finger, relative to where it was; lifting is no click.
    rec.log.clear()
    e.pointerDown(1, 700f, 500f, t)
    for (i in 1..20) {
        t += 8
        e.pointerMove(1, 700f + i * 10f, 500f, t)
        e.tick(t)
    }
    check(e.pointerX > 0.55f && abs(e.pointerY - 0.5f) < 1e-4f, "the pointer went right with the finger (${e.pointerX})")
    check(abs(rec.wayX - (e.pointerX - 0.5f)) < 1e-4f && rec.wayY == 0f, "and the game got that way as the mouse's motion (${rec.wayX})")
    eq(rec.cursor, e.pointerX to e.pointerY, "the game has the pointer's place")
    e.pointerUp(1, 900f, 500f, t)
    t = e.run(t, 80)
    check(rec.log.isEmpty(), "steering clicks nothing")
    val at = e.pointerX
    t += 1000

    // The second time the finger comes elsewhere: the pointer stays where it was.
    e.pointerDown(1, 500f, 300f, t)
    eq(e.pointerX, at, "the pointer does not jump to a new touch")
    e.pointerUp(1, 500f, 300f, t + 400)
    t = e.run(t + 400, 80)
    check(rec.log.isEmpty(), "a long touch is no click")
    t += 1000

    // A tap and a touch right after it: the button is held while the finger drags (a selection box).
    e.pointerDown(1, 700f, 500f, t)
    e.pointerUp(1, 700f, 500f, t + 50)
    t = e.run(t + 50, 80)
    e.pointerDown(1, 705f, 505f, t)
    check(0 in rec.mouse, "the touch after a tap holds the left button")
    for (i in 1..10) {
        t += 8
        e.pointerMove(1, 705f + i * 10f, 505f + i * 10f, t)
        e.tick(t)
    }
    check(0 in rec.mouse && e.mouseHeld && e.pointerX > at && e.pointerY > 0.5f, "and drags with it")
    e.pointerUp(1, 805f, 605f, t)
    check(rec.idle, "until the finger leaves")
    eq(rec.log, listOf("+M0", "-M0", "+M0", "-M0"), "a click, then the drag")
    t += 1000

    // Two taps: a double click (two presses).
    rec.log.clear()
    e.pointerDown(1, 700f, 500f, t)
    e.pointerUp(1, 700f, 500f, t + 40)
    t = e.run(t + 40, 60)
    e.pointerDown(1, 700f, 500f, t)
    e.pointerUp(1, 700f, 500f, t + 40)
    t = e.run(t + 40, 60)
    eq(rec.log, listOf("+M0", "-M0", "+M0", "-M0"), "two taps are two clicks")
    check(rec.idle, "a double click leaves nothing held")
    t += 1000

    // A tap with a second finger: the right button.
    rec.log.clear()
    e.pointerDown(1, 700f, 500f, t)
    e.pointerDown(2, 900f, 500f, t + 30)
    e.pointerUp(2, 900f, 500f, t + 90)
    check(1 in rec.mouse && 0 !in rec.mouse, "a second finger's tap is the right button")
    e.pointerUp(1, 700f, 500f, t + 100)
    t = e.run(t + 100, 80)
    eq(rec.log, listOf("+M1", "-M1"), "one right click and no left one")
    t += 1000

    // Two fingers sliding: the wheel, no click.
    rec.log.clear()
    rec.scroll = 0f
    e.pointerDown(1, 700f, 400f, t)
    e.pointerDown(2, 900f, 400f, t + 10)
    val px = e.pointerX
    e.pointerMove(1, 700f, 400f + 4f * e.unit * 2.5f, t + 30)
    e.pointerMove(2, 900f, 400f + 4f * e.unit * 2.5f, t + 30)
    eq(rec.scroll, 2f, "two fingers turn the wheel")
    eq(e.pointerX, px, "and leave the pointer alone")
    e.pointerUp(2, 900f, 490f, t + 60)
    e.pointerUp(1, 700f, 490f, t + 70)
    t = e.run(t + 70, 80)
    check(rec.log.isEmpty() && rec.idle, "the wheel clicks nothing")
    t += 1000

    // The edge of the picture: the pointer stops there (games scroll their map at it), the mouse goes on: a game that
    // turns its camera by the motion keeps turning, whatever edge the pointer is pushed against.
    e.pointerDown(1, 1500f, 200f, t)
    for (i in 1..120) {
        t += 8
        e.pointerMove(1, 1500f - i * 12f, 200f, t)
    }
    for (i in 1..120) {
        t += 8
        e.pointerMove(1, 60f + i * 12f, 200f, t)
        t += 8
        e.pointerMove(1, 60f, 200f, t)
        if (e.pointerX == 0f) break
    }
    e.pointerUp(1, 60f, 200f, t)
    check(e.pointerX in 0f..1f && e.pointerY in 0f..1f, "the pointer never leaves the picture")
    t += 1000
    for ((dx, dy) in listOf(-1f to 0f, 1f to 0f, 0f to -1f, 0f to 1f)) {
        val what = "($dx, $dy)"
        repeat(8) {
            e.pointerDown(1, 1000f, 450f, t)
            for (i in 1..40) {
                t += 8
                e.pointerMove(1, 1000f + dx * i * 10f, 450f + dy * i * 10f, t)
            }
            e.pointerUp(1, 1000f + dx * 400f, 450f + dy * 400f, t)
            t += 1000
        }
        val stuckX = e.pointerX
        val stuckY = e.pointerY
        check(if (dx != 0f) stuckX == (if (dx > 0f) 1f else 0f) else stuckY == (if (dy > 0f) 1f else 0f), "pushed against the edge $what")
        rec.wayX = 0f
        rec.wayY = 0f
        e.pointerDown(1, 1000f, 450f, t)
        for (i in 1..40) {
            t += 8
            e.pointerMove(1, 1000f + dx * i * 10f, 450f + dy * i * 10f, t)
        }
        e.pointerUp(1, 1000f + dx * 400f, 450f + dy * 400f, t)
        t += 1000
        check(e.pointerX == stuckX && e.pointerY == stuckY && rec.cursor == (stuckX to stuckY), "the pointer stays at the edge $what")
        check(rec.wayX * dx + rec.wayY * dy > 0.1f, "and the motion goes on $what (${rec.wayX}, ${rec.wayY})")
    }

    // The game puts its cursor somewhere itself: the pointer goes on from there.
    e.pointerWarped(0.25f, 0.5f)
    e.pointerDown(1, 900f, 450f, t)
    for (i in 1..10) {
        t += 8
        e.pointerMove(1, 900f + i * 5f, 450f, t)
    }
    e.pointerUp(1, 950f, 450f, t)
    check(e.pointerX > 0.25f && e.pointerX < 0.4f && e.pointerY == 0.5f, "the pointer follows the game's own move of the cursor (${e.pointerX})")
    e.pointerWarped(0.5f, 0.5f)
    t += 1000

    // The layout's own left button held by a thumb, the pointer steered by the other finger.
    rec.log.clear()
    val lmb = e.item("lmb")
    e.pointerDown(1, lmb.cx, lmb.cy, t)
    check(0 in rec.mouse, "the on-screen left button presses at the pointer")
    val from = e.pointerX
    e.pointerDown(2, 900f, 400f, t + 10)
    for (i in 1..10) {
        t += 8
        e.pointerMove(2, 900f + i * 10f, 400f, t + 10)
    }
    check(0 in rec.mouse && e.pointerX > from, "another finger steers while it is held")
    e.pointerUp(2, 1000f, 400f, t + 20)
    check(0 in rec.mouse, "lifting the steering finger does not let go of it")
    e.pointerUp(1, lmb.cx, lmb.cy, t + 30)
    t = e.run(t + 30, 80)
    eq(rec.log, listOf("+M0", "-M0"), "held from the thumb's touch to its lift")
    t += 1000

    // The same thumb slides: it drags by itself.
    val was = e.pointerX
    e.pointerDown(1, lmb.cx, lmb.cy, t)
    for (i in 1..10) {
        t += 8
        e.pointerMove(1, lmb.cx - i * 15f, lmb.cy, t)
    }
    check(0 in rec.mouse && e.pointerX < was, "a thumb that slides off the left button drags with it")
    e.pointerUp(1, lmb.cx - 150f, lmb.cy, t)
    check(rec.idle, "and lets go when it is lifted")
    t += 1000

    // The right button turns the camera: the game locks the cursor while it is held, and frees it after.
    rec.log.clear()
    val rmb = e.item("rmbtn")
    e.pointerDown(1, rmb.cx, rmb.cy, t)
    e.pointerDown(2, 900f, 400f, t + 10)
    e.changeMode(false)
    check(1 in rec.mouse && !e.steering, "the game locks the cursor: the right button stays held")
    rec.moveX = 0f
    e.pointerMove(2, 960f, 400f, t + 20)
    check(rec.moveX > 0f, "the steering finger turns the camera now")
    e.pointerUp(1, rmb.cx, rmb.cy, t + 30)
    e.changeMode(true)
    val back = e.pointerX
    e.pointerMove(2, 1000f, 400f, t + 40)
    e.pointerMove(2, 1060f, 400f, t + 50)
    check(e.pointerX > back, "the cursor is free again: the same finger steers the pointer")
    e.pointerUp(2, 1060f, 400f, t + 60)
    t = e.run(t + 60, 80)
    eq(rec.log, listOf("+M1", "-M1"), "one press of the right button through it all")
    check(rec.idle, "nothing is left held")

    // Touch mode again: what was held goes, the cursor is under the finger.
    e.pointerDown(1, lmb.cx, lmb.cy, t)
    e.pointerMouse = false
    check(rec.idle && !e.steering, "switching the mode lets everything go")
    e.syncPointers(IntArray(0), t)
    t += 1000
    e.pointerDown(1, 500f, 450f, t)
    eq(rec.cursor, 0.25f to 0.5f, "touch: the cursor goes under the finger")
    e.pointerUp(1, 500f, 450f, t + 20)
    check(rec.idle, "touch: a tap leaves nothing held")

    // General layouts: the mouse buttons of the game part appear in menus, "right click next" goes.
    val k = ControlProfile("k", "KBM", ControlProfile.Type.KBM, ControlTemplates.KBM,
        ControlTemplates.build(ControlTemplates.KBM, ControlProfile.Type.KBM).toMutableList())
    val recK = Recorder()
    val g = engineFor(k, recK)
    g.menuMode = true
    val left = g.item("lmb")
    val next = g.item("rmb")
    check(g.shown(left) && g.shown(next), "touch: menus show the right-click button beside the mouse buttons")
    g.pointerMouse = true
    check(g.shown(left) && g.shown(g.item("rmbtn")) && !g.shown(next), "mouse: menus show the mouse buttons instead")
    check(g.shown(g.item("space")) && g.shown(g.item("move")), "mouse: the keys and the stick are there in menus too")
    // The aim button is tap-on / tap-off in the game; under the pointer it is a plain right button.
    val aim = g.item("rmbtn")
    g.pointerDown(1, aim.cx, aim.cy, t)
    g.pointerUp(1, aim.cx, aim.cy, t + 30)
    t = g.run(t + 30, 80)
    check(recK.idle, "mouse: a tap on the aim button is a right click, it does not latch")
    // Run, tapped on in the game, is not held in its menus; tapped on in a menu it outlives a moment of a locked cursor.
    val run = g.item("shift")
    fun tap() { g.pointerDown(1, run.cx, run.cy, t); g.pointerUp(1, run.cx, run.cy, t + 30); t = g.run(t + 30, 80) }
    g.changeMode(false)
    tap()
    check(MacKeys.SHIFT in recK.keys, "mouse: run is on in the game")
    g.changeMode(true)
    check(recK.idle && !run.latched, "mouse: and off in its menus")
    tap()
    g.changeMode(false)
    g.changeMode(true)
    check(MacKeys.SHIFT in recK.keys, "mouse: a key tapped on in a menu stays")
    tap()
    check(recK.idle, "mouse: until it is tapped off")

    // Bars beside the picture: the pointer's place on the screen follows the picture's.
    g.toGame = { x, y -> ((x - 200f) / 1600f) to (y / H) }
    val (vx, vy) = g.pointerOnView()
    check(abs(vx - (200f + g.pointerX * 1600f)) < 0.5f && abs(vy - g.pointerY * H) < 0.5f, "the pointer is drawn over the picture (got $vx, $vy)")
}

/** Records what a connected keyboard and mouse send. */
private class KeyMouseRecorder : KeyMouseSink {
    val log = ArrayList<String>()
    val keys = HashSet<Int>()
    val mouse = HashSet<Int>()
    var moveX = 0f
    var moveY = 0f
    var wayX = 0f
    var wayY = 0f
    var at = 0.5f to 0.5f
    var scrollX = 0f
    var scrollY = 0f

    override fun key(code: Int, down: Boolean, character: Int, repeat: Boolean) {
        check(if (repeat) code in keys else if (down) keys.add(code) else keys.remove(code), "key ${MacKeys.name(code)}: an event out of order")
        log += (if (repeat) "=" else if (down) "+" else "-") + MacKeys.name(code) + (if (character > 0) "'${character.toChar()}'" else "")
    }

    override fun mouseButton(button: Int, down: Boolean) {
        check(if (down) mouse.add(button) else mouse.remove(button), "mouse $button: an event out of order")
        log += "${if (down) "+" else "-"}M$button"
    }

    override fun mouseMove(dx: Float, dy: Float) {
        check(dx == dx.toInt().toFloat() && dy == dy.toInt().toFloat(), "the camera gets whole points (got $dx, $dy)")
        moveX += dx
        moveY += dy
    }

    override fun mousePointer(nx: Float, ny: Float, dnx: Float, dny: Float) {
        at = nx to ny
        wayX += dnx
        wayY += dny
    }

    override fun mouseScroll(dx: Float, dy: Float) {
        scrollX += dx
        scrollY += dy
    }
}

/** The kernel's code of a key against the Mac key of the same name: the names of MacKeys say what the code is. */
private fun testHardwareKeys() {
    val want = mapOf(1 to "Esc", 16 to "Q", 17 to "W", 18 to "E", 30 to "A", 31 to "S", 32 to "D", 44 to "Z", 50 to "M",
        2 to "1", 11 to "0", 57 to "Space", 59 to "F1", 68 to "F10", 87 to "F11", 88 to "F12")
    for ((scan, name) in want) eq(MacKeys.name(HardwareKeys.macKey(scan)), name, "kernel key $scan")
    eq(HardwareKeys.macKey(42), 56, "left Shift")
    eq(HardwareKeys.macKey(54), 60, "right Shift")
    eq(HardwareKeys.macKey(29), 59, "left Ctrl is Control")
    eq(HardwareKeys.macKey(97), 62, "right Ctrl")
    eq(HardwareKeys.macKey(56), 58, "left Alt is Option")
    eq(HardwareKeys.macKey(100), 61, "right Alt")
    eq(HardwareKeys.macKey(125), 55, "the Windows key is Command")
    eq(listOf(103, 105, 106, 108).map { HardwareKeys.macKey(it) }, listOf(0x7E, 0x7B, 0x7C, 0x7D), "arrows: up, left, right, down")
    eq(HardwareKeys.macKey(183), 0x69, "F13")
    // What stays Android's: Mute, the volume, Power, Print Screen, Back, Home, the media keys, a code there is no key for.
    for (scan in listOf(0, 99, 113, 114, 115, 116, 158, 163, 164, 165, 172, 191, 240, 700, -1))
        eq(HardwareKeys.macKey(scan), HardwareKeys.NONE, "kernel key $scan is not the game's")
    // No place on the keyboard is another one's key: two keys with one code would let go of each other. Scroll Lock and
    // Pause are F14 and F15 to a Mac; a keyboard that has all four is rare enough.
    val codes = (0..255).map { HardwareKeys.macKey(it) }.filter { it != HardwareKeys.NONE }
    val twice = codes.groupBy { it }.filter { it.value.size > 1 }.keys
    eq(twice, setOf(HardwareKeys.macKey(184), HardwareKeys.macKey(185)), "every other key has a code of its own")
    check(codes.all { it in 0..127 }, "the codes are a Mac's")
}

private fun testKeyboard() {
    val rec = KeyMouseRecorder()
    val k = KeyboardLogic(rec)
    val w = HardwareKeys.macKey(17)
    val shift = HardwareKeys.macKey(42)
    val enter = HardwareKeys.macKey(28)
    k.down(shift, 0)
    k.down(shift, 0)
    k.down(w, 'W'.code)
    k.down(w, 'W'.code)
    check(k.up(w), "the game had the key")
    check(k.up(shift), "and Shift")
    eq(rec.log, listOf("+${MacKeys.name(56)}", "+W'W'", "=W'W'", "-W'W'", "-${MacKeys.name(56)}"), "a held key repeats, Shift does not")
    check(!k.up(w), "an \"up\" the game has no \"down\" for is not its own")
    rec.log.clear()
    // Enter types a line feed in Android and a carriage return on a Mac: the runtime's own character stays.
    k.down(enter, '\n'.code)
    k.up(enter)
    eq(rec.log, listOf("+${MacKeys.name(0x24)}", "-${MacKeys.name(0x24)}"), "Enter carries no character of Android's")
    rec.log.clear()
    k.down(w, 0x446)  // the same key in a Russian layout
    eq(rec.log, listOf("+W'\u0446'"), "the key of the place, the character of the layout")
    // A dead key (an accent waiting for its letter) has its top bit set.
    k.down(shift, 0x80000000.toInt() or 0x301)
    k.releaseAll()
    check(rec.keys.isEmpty(), "nothing stays held")
    k.releaseAll()
    check(!k.up(w), "released keys are not let go of twice")
}

private fun testMouse() {
    val rec = KeyMouseRecorder()
    val m = MouseLogic(rec)
    m.aspect = 2f
    // The free cursor.
    m.move(216f, -108f)
    check(abs(m.x - 0.6f) < 1e-4f && abs(m.y - 0.4f) < 1e-4f, "steps move the pointer, the same length both ways (got ${m.x}, ${m.y})")
    m.move(100000f, 0f)
    check(m.x == 1f && rec.at.first == 1f, "the pointer stops at the edge")
    check(rec.wayX > 40f, "and the mouse goes on")
    m.move(-216f, 0f)
    check(abs(m.x - 0.9f) < 1e-4f, "it comes back from the edge at once")
    m.warped(0.25f, 0.75f)
    m.speed = 50
    m.move(216f, 0f)
    check(abs(m.x - 0.3f) < 1e-4f && m.y == 0.75f, "from where the game put it, at half the speed (got ${m.x})")
    // The locked cursor: whole points, and the halves are kept for the next time.
    m.locked = true
    repeat(5) { m.move(1f, -3f) }
    check(rec.moveX == 2f && rec.moveY == -7f, "the camera at 50 % (got ${rec.moveX}, ${rec.moveY})")
    check(abs(m.x - 0.3f) < 1e-4f, "the pointer stays where it was")
    m.locked = false
    m.locked = true
    m.move(1f, 0f)
    check(rec.moveX == 2f, "what was left over does not outlive the lock")
    // Buttons: Android's bits 1, 2, 4, 8, 16 are left, right, middle, back, forward.
    m.setButtons(1)
    m.setButtons(1)
    m.setButtons(3)
    m.setButtons(2)
    m.setButtons(8 or 16)
    m.setButtons(4)
    m.releaseAll()
    eq(rec.log, listOf("+M0", "+M1", "-M0", "-M1", "+M3", "+M4", "+M2", "-M3", "-M4", "-M2"), "buttons")
    m.wheel(0f, 1f)
    m.wheel(1f, 0f)
    check(rec.scrollY == 1f && rec.scrollX == -1f, "the wheel: up is +, to the right is -")

    // A phone that does not hand the mouse over: places instead of steps.
    val r2 = KeyMouseRecorder()
    val n = MouseLogic(r2)
    n.moveTo(0.75f, 0.5f)
    check(r2.at == (0.75f to 0.5f) && r2.wayX == 0.25f, "the cursor goes where the system's pointer is")
}

private fun testPadSources() {
    val none: (Int) -> Boolean = { false }
    val volume: (Int) -> Boolean = { it == 32 }  // AXIS_GENERIC_1: ABS_VOLUME
    val media = 0x101 or 0x201 or 0x1000010      // KEYBOARD | DPAD | JOYSTICK
    check(!PadSources.isPad(media, volume), "a keyboard's media keys with a volume axis (issue 273)")
    check(!PadSources.isPad(media, none), "a joystick without an axis")
    check(!PadSources.isPad(0x101 or 0x201, none), "a keyboard")
    check(!PadSources.isPad(0x2002) { it == 0 || it == 1 }, "a mouse, which has the axes X and Y")
    check(PadSources.isPad(0x101 or 0x401, none), "a gamepad's buttons without a stick")
    check(PadSources.isPad(0x101 or 0x401 or 0x1000010) { it in listOf(0, 1, 11, 14, 15, 16, 17, 18) }, "a gamepad")
    check(PadSources.isPad(0x1000010) { it == 0 || it == 1 }, "a joystick")
    check(PadSources.isPad(0x1000010) { it == 0 || it == 22 || it == 23 }, "a steering wheel")
    check(PadSources.isPad(0x1000010) { it == 15 || it == 16 }, "a pad with a hat only")
}

private fun testPointerSources() {
    val keyboard = 0x101
    val joystick = 0x1000010
    val gamepad = 0x401
    val touchscreen = 0x1002
    val stylus = 0x4002
    check(PointerSources.isPointer(0x2002) && PointerSources.isPointer(0x2002 or keyboard), "a mouse as Android's pointer")
    check(PointerSources.isPointer(0x20004) && PointerSources.isPointer(0x20004 or keyboard), "the same mouse while the window holds it")
    check(PointerSources.isPointer(0x100008) && PointerSources.isPointer(0x2002 or 0x100008), "a touchpad")
    for (s in listOf(0, keyboard, joystick, gamepad, gamepad or joystick, touchscreen, touchscreen or stylus, 0x10004)) {
        check(!PointerSources.isPointer(s), "0x${s.toString(16)} is not a mouse")
    }
}

private fun testTouchpad() {
    val rec = KeyMouseRecorder()
    val m = MouseLogic(rec)
    val p = TouchpadLogic(m)
    // A tap.
    p.fingers(1, 0.5f, 0.3f, 1000)
    p.move(0.505f, 0.3f)
    p.fingers(0, 0.505f, 0.3f, 1100)
    eq(rec.log, listOf("+M0", "-M0"), "a tap is a click")
    rec.log.clear()
    // A tap with two fingers, which never land or leave together.
    p.fingers(1, 0.5f, 0.3f, 2000)
    p.fingers(2, 0.6f, 0.3f, 2020)
    p.fingers(1, 0.7f, 0.3f, 2100)
    p.fingers(0, 0.7f, 0.3f, 2110)
    eq(rec.log, listOf("+M1", "-M1"), "two fingers: the right button")
    rec.log.clear()
    // One finger moves; a long or far touch is no click.
    val x = m.x
    p.fingers(1, 0.2f, 0.3f, 3000)
    p.move(0.4f, 0.3f)
    p.fingers(0, 0.4f, 0.3f, 3100)
    check(m.x > x + 0.1f && rec.log.isEmpty(), "a swipe moves the pointer and does not click")
    p.fingers(1, 0.2f, 0.3f, 4000)
    p.fingers(0, 0.2f, 0.3f, 4600)
    check(rec.log.isEmpty(), "a resting finger does not click")
    // Two fingers turn the wheel and leave the pointer alone.
    val before = m.x to m.y
    p.fingers(1, 0.4f, 0.2f, 5000)
    p.fingers(2, 0.5f, 0.2f, 5010)
    p.move(0.5f, 0.3f)
    p.move(0.5f, 0.41f)
    check(rec.scrollY == 5f && rec.scrollX == 0f, "two fingers down: the wheel up (got ${rec.scrollY})")
    check(before == (m.x to m.y), "the pointer stays")
    p.fingers(0, 0.5f, 0.41f, 5400)
    check(rec.log.isEmpty(), "and nothing is clicked")
    // The pad pressed down: a drag, and the right button with two fingers, until the pad comes up.
    p.fingers(1, 0.2f, 0.2f, 6000)
    p.press(1)
    p.move(0.3f, 0.2f)
    p.press(0)
    p.fingers(0, 0.3f, 0.2f, 6100)
    eq(rec.log, listOf("+M0", "-M0"), "a pressed pad is one click, not a tap as well")
    rec.log.clear()
    p.fingers(1, 0.2f, 0.2f, 7000)
    p.fingers(2, 0.3f, 0.2f, 7010)
    p.press(1)
    p.fingers(1, 0.2f, 0.2f, 7100)
    p.press(1)
    p.press(0)
    p.fingers(0, 0.2f, 0.2f, 7150)
    eq(rec.log, listOf("+M1", "-M1"), "pressed with two fingers: the right button until it is up")
    p.fingers(1, 0.2f, 0.2f, 8000)
    p.press(1)
    p.cancel()
    check(rec.mouse.isEmpty(), "a touch taken away leaves nothing held")
}

/** Records what a controller sends as a mouse and keys; a key down twice or up without down is an error. */
private class PadRecorder : PadMouseSink {
    val keys = HashSet<Int>()
    var bits = 0
    val log = ArrayList<String>()
    var moveX = 0f
    var moveY = 0f
    var at: Pair<Float, Float>? = null
    var wheel = 0f

    override fun key(code: Int, down: Boolean) {
        check(if (down) keys.add(code) else keys.remove(code), "pad key ${MacKeys.name(code)} ${if (down) "down twice" else "up without down"}")
        log += "${if (down) "+" else "-"}${MacKeys.name(code)}"
    }

    override fun buttons(bits: Int) {
        check(bits != this.bits, "the pad's mouse buttons are sent on a change only")
        this.bits = bits
        log += "B$bits"
    }

    override fun move(dx: Float, dy: Float) {
        moveX += dx
        moveY += dy
    }

    override fun point(nx: Float, ny: Float) {
        at = nx to ny
        log += "P"
    }

    override fun wheel(steps: Float) {
        wheel += steps
    }
}

private fun bit(button: Int) = 1 shl button

private fun testPadRouter() {
    val log = ArrayList<String>()
    var reads = false
    fun out(name: String) = PadOutput { b, lx, _, _, _, _, rt -> log += "$name $b $lx $rt" }
    val changes = ArrayList<Boolean>()
    val r = PadRouter(out("game"), out("mouse"), { changes += it }) { reads }
    r.state(1, 0.5f, 0f, 0f, 0f, 0f, 1f)
    eq(log, listOf("game 0 0.0 0.0", "mouse 1 0.5 1.0"), "a game that reads no controllers: a mouse and keys")
    check(r.isMouse, "and the router says so")
    log.clear()
    reads = true
    r.state(1, 0.5f, 0f, 0f, 0f, 0f, 0f)
    eq(log, listOf("mouse 0 0.0 0.0", "game 1 0.5 0.0"), "the game begins to read controllers: the mouse side lets go first")
    log.clear()
    r.mode = PadMode.MOUSE
    eq(log, listOf("game 0 0.0 0.0"), "chosen in the settings: the game's controller rests at once")
    r.state(2, 0f, 0f, 0f, 0f, 0f, 0f)
    eq(log.last(), "mouse 2 0.0 0.0", "and the mouse side plays, whatever the game reads")
    r.mode = PadMode.GAMEPAD
    reads = false
    r.state(2, 0f, 0f, 0f, 0f, 0f, 0f)
    check(!r.isMouse && log.last() == "game 2 0.0 0.0", "a controller by choice stays one")
    eq(changes, listOf(true, false, true, false), "every change is told once (the arrow on the screen goes with it)")
    for (mode in PadMode.values()) eq(PadMode.named(mode.name), mode, "the mode $mode is read back")
    eq(PadMode.named("what"), PadMode.AUTO, "an unknown mode: by itself")
    eq(PadMode.named(null), PadMode.AUTO, "no saved mode: by itself")
}

private fun testGyroStick() {
    var last = listOf<Float>()
    var sent = 0
    var plays = true
    val g = GyroStick({ b, lx, ly, rx, ry, lt, rt -> sent++; last = listOf(b.toFloat(), lx, ly, rx, ry, lt, rt) }) { plays }
    g.state(5, 0.1f, 0.2f, 0.3f, 0.4f, 0f, 1f)
    eq(last, listOf(5f, 0.1f, 0.2f, 0.3f, 0.4f, 0f, 1f), "gyroscope off: the controller goes through as it is")
    g.turn(1.2f, 1.2f)
    eq(sent, 1, "and its turns send nothing")
    g.mode = ControlsEngine.GYRO_ALWAYS
    g.turn(1.2f, -0.6f)
    check(abs(last[3] - 0.8f) < 1e-4f && abs(last[4] - 0.15f) < 1e-4f, "always: half the full rate to the right is half a stick more: $last")
    eq(last[0], 5f, "the buttons stay as they are")
    g.turn(9f, 9f)
    eq(last.subList(3, 5), listOf(1f, 1f), "no more than a whole stick")
    g.turn(0.005f, -0.005f)
    eq(last.subList(3, 5), listOf(0.3f, 0.4f), "a controller at rest: its noise moves nothing")
    val before = sent
    g.turn(0.004f, 0.003f)
    eq(sent, before, "and sends nothing")
    g.sens = 50
    g.invertX = true
    g.turn(1.2f, 0f)
    check(abs(last[3] - 0.05f) < 1e-4f, "half the speed, turned round: $last")
    g.sensY = 200
    g.turn(1.2f, 0.6f)
    check(abs(last[3] - 0.05f) < 1e-4f && abs(last[4] - 0.65f) < 1e-4f, "up and down twice as fast as to the sides: $last")
    g.sensY = 100
    g.invertX = false
    g.sens = 100
    g.mode = ControlsEngine.GYRO_MARKED
    g.state(0, 0f, 0f, 0f, 0f, 0f, 0f)
    eq(last.subList(3, 5), listOf(0f, 0f), "with marked buttons: the trigger is up, the turn is gone")
    g.turn(1.2f, 0f)
    eq(last[3], 0f, "and none comes")
    g.state(0, 0f, 0f, 0f, 0f, 0.6f, 0f)
    g.turn(1.2f, 0f)
    check(abs(last[3] - 0.5f) < 1e-4f, "while the left trigger is held it aims")
    plays = false
    g.turn(1.3f, 0f)
    eq(last[3], 0f, "the panel is open: it lets go")
    // A DualSense: x right, y up, z towards the player. Turned to the right it turns about -y.
    eq(GyroStick.turnOf(0x054c, 0.5f, -0.7f, 0.1f), 0.7f to 0.5f, "turned right and its far side up")
    // SDL for Nintendo's: x = -y / 3, y = z / 3.
    eq(GyroStick.turnOf(0x057e, 0.1f, -0.6f, -0.3f), 0.1f to 0.2f, "the same turn of a Switch Pro controller")
}

/** A controller that says it turns while it lies on a table. */
private fun testGyroRest() {
    val dt = 0.01f
    val dice = Random(165)
    fun noise(most: Float) = (dice.nextFloat() * 2 - 1) * most
    val r = GyroRest()
    var found = 0
    fun lie(yaw: Float, pitch: Float, seconds: Float, noise: Float) {
        for (i in 0 until (seconds / dt).toInt()) if (r.reading(yaw + noise(noise), pitch + noise(noise), dt)) found++
    }
    lie(0.08f, 0.05f, 0.5f, 0.02f)
    check(!r.known && r.yaw == 0f, "half a second is not enough")
    lie(0.08f, 0.05f, 1.5f, 0.02f)
    check(r.known && found == 1 && abs(r.yaw - 0.08f) < 0.006f && abs(r.pitch - 0.05f) < 0.006f, "its error is found: ${r.yaw} ${r.pitch}")
    lie(0.2f, 0.05f, 1.2f, 0.01f)
    check(found == 1 && r.yaw in 0.09f..0.12f, "a slow even turn taken for rest changes little: ${r.yaw}")
    lie(0.08f, 0.05f, 8f, 0.02f)
    check(abs(r.yaw - 0.08f) < 0.01f, "and it comes back: ${r.yaw}")

    // In the hands: a sway of two degrees a second, twice a second, with a tremble on top.
    val h = GyroRest()
    var t = 0f
    repeat(3000) {
        t += dt
        h.reading(0.08f + 0.035f * sin(12.6f * t) + noise(0.01f), 0.05f + 0.02f * sin(8f * t) + noise(0.01f), dt)
    }
    check(!h.known, "held in the hands it is not still")
    repeat(3000) {
        t += dt
        h.reading(0.6f * t % 2f, 0f, dt)
    }
    check(!h.known, "nor while it turns faster and faster")
    repeat(3000) { h.reading(0.9f, 0f, dt) }
    check(!h.known, "a fast even turn is a turn")
    // Android hands a still one's readings on seldom, or all the same.
    val quiet = GyroRest()
    repeat(20) { quiet.reading(0.03f, -0.02f, 0.1f) }
    check(quiet.known && abs(quiet.yaw - 0.03f) < 1e-4f && abs(quiet.pitch + 0.02f) < 1e-4f, "ten readings a second are enough")
}

private fun testPadMap() {
    eq(PadScheme.forGame("com.GGG.PathOfExile"), PadScheme.WALK, "Path of Exile walks after the cursor")
    eq(PadScheme.forGame("com.example.game"), PadScheme.WASD, "other games start with W A S D")
    eq(PadScheme.named("MAP", PadScheme.WASD), PadScheme.MAP, "a saved scheme")
    eq(PadScheme.named("x", PadScheme.WALK), PadScheme.WALK, "an unknown one: the game's own")
    val m = PadMouseMap(PadScheme.WASD)
    for (s in PadScheme.values()) {
        m.scheme = s
        check(m.buttonOf(ControlAction.mouse(0)) != null, "$s can click")
        check(m.buttonOf(ControlAction.mouse(1)) != null, "$s can click with the right button")
        check(m.buttonOf(ControlAction.key(MacKeys.ESCAPE)) != null, "$s has Esc")
        for ((b, name) in PadButtons.ALL) check(m.action(b) != null, "$s: $name does something")
        check(!m.isChanged && m.text().isEmpty(), "$s begins unchanged")
    }
    m.scheme = PadScheme.WASD
    m.set(PadButtons.A, ControlAction.key(MacKeys.I))
    m.set(PadButtons.B, null)
    m.set(PadButtons.LB, ControlAction(ControlAction.Type.WHEEL_UP))
    m.set(PadButtons.RB, ControlAction(ControlAction.Type.WHEEL_DOWN))
    m.set(PadButtons.Y, ControlAction.mouse(2))
    check(m.isChanged && m.action(PadButtons.B) == null, "a button can do nothing")
    m.scheme = PadScheme.MAP
    check(!m.isChanged, "the changes belong to their scheme")
    m.set(PadButtons.A, ControlAction.mouse(1))
    val read = PadMouseMap(PadScheme.MAP)
    for (s in PadScheme.values()) read.read(m.text(s), s)
    for (s in PadScheme.values()) {
        m.scheme = s
        read.scheme = s
        for ((b, name) in PadButtons.ALL) eq(read.action(b), m.action(b), "$s: $name is read back")
    }
    m.scheme = PadScheme.WASD
    m.set(PadButtons.A, ControlAction.key(MacKeys.SPACE))
    check("${PadButtons.A}=" !in m.text().split(' ').map { it.substringBefore('=') + "=" }, "set back to the scheme's own: no change is kept")
    m.read("0=K999 77=K1 1=M9 zzz 5")
    check(!m.isChanged, "what cannot be read is left out")
    m.read(null)
    check(!m.isChanged, "no text: no changes")
    m.set(PadButtons.A, null)
    m.reset()
    check(!m.isChanged && m.action(PadButtons.A) == ControlAction.key(MacKeys.SPACE), "as they were")
}

private fun testPadKeys() {
    val rec = PadRecorder()
    val p = PadMouseLogic(rec)
    p.state(bit(PadButtons.A), 0f, 0f, 0f, 0f, 0f, 0f)
    p.state(bit(PadButtons.A), 0f, 0f, 0f, 0f, 0f, 0f)
    eq(rec.log, listOf("+" + MacKeys.name(MacKeys.SPACE)), "held is sent once")
    p.releaseAll()
    check(rec.keys.isEmpty() && rec.bits == 0, "and let go")
    // The left stick as W A S D: eight directions, with a dead zone that does not flutter.
    fun stick(x: Float, y: Float): Set<Int> {
        p.state(0, x, y, 0f, 0f, 0f, 0f)
        return rec.keys.toSet()
    }
    eq(stick(0f, 1f), setOf(MacKeys.W), "up = W")
    eq(stick(0.7f, 0.7f), setOf(MacKeys.W, MacKeys.D), "up and right = W and D")
    eq(stick(1f, 0.1f), setOf(MacKeys.D), "right = D")
    eq(stick(-0.7f, -0.7f), setOf(MacKeys.A, MacKeys.S), "down and left")
    eq(stick(-0.3f, 0f), setOf(MacKeys.A), "a little back from the edge still holds")
    eq(stick(-0.2f, 0f), emptySet(), "near the middle it lets go")
    eq(stick(-0.3f, 0f), emptySet(), "and does not take it again so near")
    // The triggers are the mouse buttons, at a pressure of their own.
    p.state(0, 0f, 0f, 0f, 0f, 0f, 0.3f)
    eq(rec.bits, 0, "a light touch of the trigger is no click")
    p.state(0, 0f, 0f, 0f, 0f, 0f, 0.5f)
    eq(rec.bits, 1, "RT = the left button")
    p.state(0, 0f, 0f, 0f, 0f, 0.5f, 0.3f)
    eq(rec.bits, 3, "LT = the right one, RT still held")
    p.releaseAll()
    eq(rec.bits, 0, "both up")
    // Two controls with the same key.
    val map = PadMouseMap()
    map.set(PadButtons.A, ControlAction.key(MacKeys.W))
    p.map = map
    rec.log.clear()
    p.state(bit(PadButtons.A), 0f, 1f, 0f, 0f, 0f, 0f)
    p.state(0, 0f, 1f, 0f, 0f, 0f, 0f)
    eq(rec.log, listOf("+" + MacKeys.name(MacKeys.W)), "the button's W does not end the stick's")
    // Another scheme while the stick is held.
    map.scheme = PadScheme.MAP
    p.map = map
    eq(rec.keys.toSet(), setOf(MacKeys.UP), "the scheme changes under a held stick: W up, the arrow down")
    p.releaseAll()
    check(rec.keys.isEmpty(), "nothing stays held")
}

private fun testPadPointer() {
    val rec = PadRecorder()
    val p = PadMouseLogic(rec)
    check(!p.moves, "at rest nothing has to go on")
    p.state(0, 0f, 0f, 0.05f, 0f, 0f, 0f)
    check(!p.moves, "a stick that does not quite stand in the middle is at rest")
    p.state(0, 0f, 0f, 1f, 0f, 0f, 0f)
    check(p.moves, "a tilted stick goes on")
    repeat(60) { p.tick(1f / 60f) }
    check(abs(rec.moveX - 1500f) < 1f && rec.moveY == 0f, "a second at the edge: 1500 steps to the right (${rec.moveX}, ${rec.moveY})")
    rec.moveX = 0f
    p.state(0, 0f, 0f, 0f, 1f, 0f, 0f)
    repeat(120) { p.tick(1f / 120f) }
    check(abs(rec.moveY + 1500f) < 1f, "up is up, and the same at 120 pictures a second (${rec.moveY})")
    rec.moveY = 0f
    p.speed = 50
    p.state(0, 0f, 0f, 0f, -1f, 0f, 0f)
    repeat(60) { p.tick(1f / 60f) }
    check(abs(rec.moveY - 750f) < 1f, "half the speed (${rec.moveY})")
    rec.moveY = 0f
    p.speed = 100
    p.state(0, 0f, 0f, 0f, -0.5f, 0f, 0f)
    repeat(60) { p.tick(1f / 60f) }
    check(rec.moveY in 100f..600f, "half a tilt is much slower than half the speed, for aiming (${rec.moveY})")
    p.releaseAll()
    check(!p.moves, "let go: nothing goes on")
    // The wheel: one step at the press, then more while it is held.
    val map = PadMouseMap(PadScheme.MAP)
    p.map = map
    p.state(bit(PadButtons.RB), 0f, 0f, 0f, 0f, 0f, 0f)
    eq(rec.wheel, 1f, "RB turns the wheel up at once")
    repeat(60) { p.tick(1f / 60f) }
    check(rec.wheel in 8f..11f, "and goes on while it is held (${rec.wheel})")
    p.state(bit(PadButtons.LB), 0f, 0f, 0f, 0f, 0f, 0f)
    rec.wheel = 0f
    p.tick(0.12f)
    eq(rec.wheel, -1f, "LB turns it down")
    p.releaseAll()
    check(!p.moves, "the wheel stops with the button")
}

private fun testPadWalk() {
    val rec = PadRecorder()
    val p = PadMouseLogic(rec)
    p.map = PadMouseMap(PadScheme.WALK)
    p.aspect = 2f
    p.state(0, 1f, 0f, 0f, 0f, 0f, 0f)
    eq(rec.log, listOf("P", "B1"), "the cursor goes to that side first, then the button goes down")
    val (x, y) = rec.at!!
    check(x > 0.5f && abs(y - 0.5f) < 0.001f, "to the right of the figure ($x, $y)")
    val far = (x - 0.5f) * 2f
    p.state(0, 0f, 1f, 0f, 0f, 0f, 0f)
    check(abs(rec.at!!.first - 0.5f) < 0.001f && abs(0.5f - rec.at!!.second - far) < 0.001f, "the same distance upwards, whatever the picture's shape")
    p.state(0, 0f, 0.5f, 0f, 0f, 0f, 0f)
    check(0.5f - rec.at!!.second in 0.1f..far - 0.05f, "a smaller tilt: nearer to the figure")
    p.state(0, 0f, 0.5f, 1f, 0f, 0f, 0f)
    p.tick(0.1f)
    eq(rec.moveX, 0f, "the right stick leaves the cursor alone while the figure walks")
    p.state(bit(PadButtons.A), 0f, 1f, 0f, 0f, 0f, 0f)
    p.state(0, 0f, 1f, 0f, 0f, 0f, 0f)
    eq(rec.bits, 1, "A (a click) pressed on the way does not stop the walk")
    p.state(0, 0f, 0f, 1f, 0f, 0f, 0f)
    eq(rec.bits, 0, "the stick let go: the figure stops")
    p.tick(0.1f)
    check(rec.moveX > 0f, "and the right stick has the cursor again")
    // The game locks its cursor: there is nothing to point with, the stick is W A S D.
    p.state(0, 0f, 1f, 0f, 0f, 0f, 0f)
    p.locked = true
    check(rec.bits == 0 && rec.keys == setOf(MacKeys.W), "locked under a held stick: the button up, W down")
    p.locked = false
    check(rec.bits == 1 && rec.keys.isEmpty(), "and back")
    p.releaseAll()
    check(rec.bits == 0 && rec.keys.isEmpty(), "nothing stays held")
}

/** A mouse and a controller in its place share the buttons of one mouse. */
private fun testPadWithMouse() {
    val rec = KeyMouseRecorder()
    val m = MouseLogic(rec)
    m.setButtons(1)
    m.setPadButtons(1)
    m.setButtons(0)
    eq(rec.log, listOf("+M0"), "the controller still holds the button")
    m.setPadButtons(0)
    eq(rec.log, listOf("+M0", "-M0"), "both have let go")
    m.setPadButtons(2)
    m.setButtons(1)
    m.releaseAll()
    check(rec.mouse.isEmpty(), "everything let go")
    m.setButtons(1)
    check(rec.mouse == setOf(0), "the controller's button does not come back with the mouse's")
    m.releaseAll()
}

/** A console game's letters: what is written changes with the game, what is stored and sent does not. */
private fun testNintendoSigns() {
    val layout = ControlTemplates.build(ControlTemplates.GAMEPAD, ControlProfile.Type.GAMEPAD)
    fun button(code: Int) = layout.first { it.bind == ControlElement.Bind.PAD_BUTTON && it.codes[0] == code }
    val codes = listOf(PadButtons.A, PadButtons.B, PadButtons.X, PadButtons.Y, PadButtons.LB, PadButtons.RB, PadButtons.LT, PadButtons.RT, PadButtons.MENU, PadButtons.L3)
    check(codes.map { button(it).shownLabel } == listOf("A", "B", "X", "Y", "LB", "RB", "LT", "RT", "≡", "L3"), "signs of a usual pad")
    val stored = layout.map { it.label to it.codes.toList() }
    PadButtons.nintendo = true
    try {
        check(codes.map { button(it).shownLabel } == listOf("B", "A", "Y", "X", "L", "R", "ZL", "ZR", "+", "L3"), "signs of a Nintendo pad on the same places")
        check(button(PadButtons.A).ay == button(PadButtons.B).ay && button(PadButtons.A).dy > button(PadButtons.B).dy, "its B is the lower one")
        check(layout.map { it.label to it.codes.toList() } == stored, "the layout is as it was")
        check(ControlAction.pad(PadButtons.RT).name == "ZR" && PressMaps.gamepad.spots.first { it.action.code == PadButtons.B }.text == "A", "in the editor too")
        val fire = ControlTemplates.pad("f", PadButtons.RT, 0f, 0f, 0f, 0f, 5f, label = "Fire")
        check(fire.shownLabel == "Fire" && fire.shownSub == "ZR", "a name of the player's stays, its button is the pad's")
        val a = button(PadButtons.A).copy()
        a.rename("Jump"); check(a.label == "Jump" && a.shownLabel == "Jump", "renamed")
        a.rename("B"); check(a.label == "A" && a.shownLabel == "B", "and back to the button's own")
    } finally { PadButtons.nintendo = false }
    check(button(PadButtons.A).shownLabel == "A", "another game has the usual ones again")
}

/** The number that tells ControlsView to draw again: it follows all that is drawn, and a swipe of the camera is not. */
private fun testLook() {
    val rec = Recorder()
    val e = engineFor(profile(ControlProfile.Type.GAMEPAD, *ControlTemplates.build(ControlTemplates.SHOOTER, ControlProfile.Type.GAMEPAD).toTypedArray()), rec)
    val seen = HashSet<Long>()
    var last = e.look()
    fun changed(what: String) { val n = e.look(); check(n != last, "$what is drawn"); last = n; seen += n }
    fun same(what: String) = check(e.look() == last, "$what draws nothing")
    same("nothing")
    var t = 1000L
    val pad = e.items.first { it.isTouchpad }
    // A place of the camera's area where nothing else stands.
    var px = 0f
    var py = 0f
    for (i in 1..19) for (j in 1..19) {
        val x = pad.cx - pad.hw + pad.hw * i / 10f
        val y = pad.cy - pad.hh + pad.hh * j / 10f
        if (px == 0f && !e.standsAt(x, y) && e.items.none { it.isStick && it.hit(x, y, 0f) }) { px = x; py = y }
    }
    e.pointerDown(1, px, py, t); changed("a finger on the camera's area")
    for (i in 1..20) { t += 4; e.pointerMove(1, px + i * 3f, py, t); same("step $i of a swipe") }
    e.pointerUp(1, px + 60f, py, t); changed("the finger gone")
    val stick = e.items.first { it.isStick && !it.isDpad }
    e.pointerDown(2, stick.cx, stick.cy, t); changed("a finger on a stick")
    e.pointerMove(2, stick.cx + 9f, stick.cy, t + 4); changed("the stick's knob")
    e.pointerMove(2, stick.cx + 9f, stick.cy - 4f, t + 8); changed("the knob again")
    e.pointerUp(2, stick.cx, stick.cy, t + 12); changed("the stick let go")
    val button = e.items.first { !it.isStick && !it.isTouchpad && !it.isService && it.el.bind == ControlElement.Bind.PAD_BUTTON }
    e.pointerDown(3, button.cx, button.cy, t + 20); changed("a button")
    e.pointerUp(3, button.cx, button.cy, t + 40)
    e.enabled = false; changed("the controls out of sight")
}

/** A held stick clear of the other controls is drawn apart (ControlsView.stickViews); one that touches another is not. */
private fun testApart() {
    for (template in listOf(ControlTemplates.GAMEPAD, ControlTemplates.SHOOTER, ControlTemplates.MINIMAL)) {
        val e = engineFor(profile(ControlProfile.Type.GAMEPAD, *ControlTemplates.build(template, ControlProfile.Type.GAMEPAD).toTypedArray()), Recorder())
        val stick = e.items.first { it.el.bind == ControlElement.Bind.PAD_STICK_LEFT }
        check(!e.liesClear(stick), "$template: a stick nobody holds is drawn with the others")
        var clear = 0
        var all = 0
        for (i in -9..9) for (j in -9..9) {
            val x = stick.cx + stick.hw * i / 10f
            val y = stick.cy + stick.hh * j / 10f
            if (e.standsAt(x, y) && stick.isFloating) continue
            e.pointerDown(1, x, y, 1000L)
            if (stick.pointer == 1) {
                all++
                if (e.liesClear(stick)) clear++
            }
            e.pointerUp(1, x, y, 1010L)
        }
        val r = e.stickReach(stick)
        println("stick apart, $template: at $clear of $all places; ${(4 * r * r / (W * H) * 1000).toInt() / 10f} % of the screen, ${e.items.count { e.shown(it) }} controls")
        check(clear * 2 > all, "$template: the left stick mostly lies clear ($clear of $all)")
    }
    // A button beside a fixed stick: its picture may meet the knob's halo.
    val near = ControlTemplates.mouse("near", 0, "N", 0.5f, 0.5f, 0f, 0f, 6f)
    val pad = ControlElement("s", ControlElement.Kind.STICK, ControlElement.Bind.PAD_STICK_LEFT, ax = 0.5f, ay = 0.5f, dx = 22f, dy = 0f, hw = 12f, hh = 12f)
    val e = engineFor(profile(ControlProfile.Type.GAMEPAD, near, pad), Recorder())
    val s = e.item("s")
    e.pointerDown(1, s.cx, s.cy, 1000L)
    check(!e.liesClear(s), "a button close to the stick keeps it with the others")
    e.pointerUp(1, s.cx, s.cy, 1010L)
    s.el.dx = 40f
    e.place(s)
    e.pointerDown(1, s.cx, s.cy, 1020L)
    check(e.liesClear(s), "farther away it is clear of it")
    s.apart = true
    val was = e.look()
    e.pointerMove(1, s.cx + s.hw * 0.5f, s.cy, 1028L)
    check(s.nx > 0f && e.look() == was, "apart: its knob draws nothing with the others")
    s.apart = false
    check(e.look() != was, "back with the others it is drawn there")
}

/**
 * Ticks only when time passing does something ([ControlsEngine.busy]): the same fingers on two engines, one ticked for as
 * long as any finger is down (what ControlsView did up to 0.5.89), must send the game the same.
 */
private fun testTicks() {
    var all = 0
    var asked = 0
    for (seed in 1..240) {
        val rnd = kotlin.random.Random(seed)
        val type = if (seed % 2 == 0) ControlProfile.Type.GAMEPAD else ControlProfile.Type.KBM
        val template = if (type == ControlProfile.Type.GAMEPAD) listOf(ControlTemplates.GAMEPAD, ControlTemplates.SHOOTER, ControlTemplates.MINIMAL)
            else listOf(ControlTemplates.KBM, ControlTemplates.SHOOTER_KBM, ControlTemplates.MINIMAL_KBM)
        fun engine(rec: Recorder): ControlsEngine {
            val els = ControlTemplates.build(template[seed / 2 % 3], type).map { it.copy() }.toMutableList()
            els += ControlTemplates.mouse("t", 0, "T", 0.5f, 0.5f, -30f, 0f, 6f, press = ControlElement.Press.TURBO)
            els += ControlElement("m", ControlElement.Kind.BUTTON, ControlElement.Bind.MACRO, ax = 0.5f, ay = 0.5f, dx = -15f, dy = 0f).apply {
                steps += ControlAction.key(MacKeys.Q)
                steps += ControlAction.pad(PadButtons.A)
                stepMs = 30
            }
            els += ControlElement("ms", ControlElement.Kind.STICK, ControlElement.Bind.MOUSE_STICK, ax = 0.5f, ay = 0.5f, dx = 0f, dy = 20f, hw = 8f, hh = 8f)
            els += ControlTemplates.radial("w", "W", listOf(MacKeys.K1, MacKeys.K2)).apply { ax = 0.5f; ay = 0.5f; dx = 15f; dy = 0f }
            return engineFor(profile(type, *els.toTypedArray()), rec).apply {
                menuMode = seed % 5 == 0
                pointerMouse = seed % 3 == 0
                menuMode = seed % 5 == 0
            }
        }
        val was = Recorder()
        val now = Recorder()
        val a = engine(was)
        val b = engine(now)
        val down = HashMap<Int, Pair<Float, Float>>()
        var t = 1000L
        // As ControlsView's ticker: asked for after a tick or a touch, it comes 8 ms later, whatever the fingers do meanwhile.
        var dueA = false
        var dueB = false
        repeat(300) {
            t += 8
            if (dueA) { a.tick(t); all++ }
            if (dueB) { b.tick(t); asked++ }
            fun wants(e: ControlsEngine, always: Boolean) = e.busy || always && e.pointerCount > 0
            dueA = wants(a, true)
            dueB = wants(b, false)
            if (rnd.nextInt(12) == 0) for (id in 0..2) {
                val p = down[id]
                if (p == null && rnd.nextBoolean()) {
                    val on = a.items.random(rnd)
                    val at = if (rnd.nextInt(5) == 0) rnd.nextFloat() * W to rnd.nextFloat() * H else on.cx to on.cy
                    down[id] = at
                    for (e in listOf(a, b)) e.pointerDown(id, at.first, at.second, t)
                } else if (p != null && rnd.nextInt(3) == 0) {
                    down -= id
                    for (e in listOf(a, b)) e.pointerUp(id, p.first, p.second, t)
                }
            }
            if (rnd.nextInt(3) != 0) for ((id, p) in down.toList()) {
                val to = p.first + (rnd.nextFloat() - 0.45f) * 30f to p.second + (rnd.nextFloat() - 0.5f) * 30f
                down[id] = to
                for (e in listOf(a, b)) e.pointerMove(id, to.first, to.second, t)
            }
            dueA = dueA || wants(a, true)
            dueB = dueB || wants(b, false)
            if (was.log != now.log || !was.pad.contentEquals(now.pad) || was.padSends != now.padSends || was.moveX != now.moveX ||
                was.moveY != now.moveY || was.wayX != now.wayX || was.wayY != now.wayY || was.scroll != now.scroll || a.look() != b.look()) {
                check(false, "ticks only when asked for: another result (seed $seed, step $it)")
                return
            }
        }
    }
    check(asked < all * 3 / 4, "and fewer of them ($asked of $all)")
    println("ticks: $asked asked for, $all while a finger is down")

    // What a finger mostly does asks for none.
    val rec = Recorder()
    val e = engineFor(profile(ControlProfile.Type.GAMEPAD, *ControlTemplates.build(ControlTemplates.GAMEPAD, ControlProfile.Type.GAMEPAD).toTypedArray()), rec)
    val stick = e.items.first { it.el.bind == ControlElement.Bind.PAD_STICK_LEFT }
    e.pointerDown(1, stick.cx, stick.cy, 1000L)
    e.pointerMove(1, stick.cx + stick.hw, stick.cy, 1008L)
    check(!e.busy && rec.pad[1] > 0.9f, "a held stick asks for no ticks")
}

/** A stylus's side buttons as a mouse's (MotionEvent's bits: 1 the tip, 2 secondary, 32 and 64 the stylus's two). */
fun testStylus() {
    check(MouseLogic.stylusButtons(0) == 0, "a stylus in the air presses nothing")
    check(MouseLogic.stylusButtons(1) == 0, "the tip is no side button")
    check(MouseLogic.stylusButtons(32) == 2, "the first side button is the right one")
    check(MouseLogic.stylusButtons(2) == 2, "the first side button of a tablet that calls it secondary")
    check(MouseLogic.stylusButtons(32 or 2) == 2, "both names of one button are one button")
    check(MouseLogic.stylusButtons(64) == 4, "the second side button is the middle one")
    check(MouseLogic.stylusButtons(32 or 64) == 6, "two side buttons are two buttons")
}

fun main() {
    testLook()
    testApart()
    testTicks()
    testPadRouter()
    testGyroStick()
    testGyroRest()
    testPadMap()
    testPadKeys()
    testPadPointer()
    testPadWalk()
    testPadWithMouse()
    testJson()
    testV1()
    testV2()
    testBroken()
    testTemplates()
    testConsoleLayout()
    testImportExport()
    testHistory()
    testMath()
    testEditorHelpers()
    testLayout()
    testButtons()
    testShooterKbm()
    testShooterPad()
    testGyro()
    testPointer()
    testHardwareKeys()
    testKeyboard()
    testMouse()
    testPointerSources()
    testPadSources()
    testStylus()
    testTouchpad()
    testNintendoSigns()
    println("controls test: $passed checks passed, $failed failed")
    if (failed > 0) exitProcess(1)
}
