package com.K1rAQu.Machlator

import kotlin.math.abs

// The on-screen controls as data: what a layout file holds, how it is read (old versions included) and written, and
// the built-in layouts. Nothing here uses an Android class, so the PC test (tests/test_controls) runs this file as it
// is; the only outside names are str() and R.string (strings.xml; the test compiles them from
// tools/launcher_strings.py).

/** A JSON object in the order its keys were written. */
class JsonObj(val map: LinkedHashMap<String, Any?> = LinkedHashMap()) {
    fun put(key: String, value: Any?): JsonObj {
        map[key] = value
        return this
    }

    fun has(key: String): Boolean = map.containsKey(key)
    fun str(key: String, fallback: String = ""): String = (map[key] as? String) ?: fallback
    fun int(key: String, fallback: Int = 0): Int = (map[key] as? Number)?.let { MiniJson.toInt(it) } ?: fallback
    fun float(key: String, fallback: Float = 0f): Float =
        (map[key] as? Number)?.toFloat()?.takeIf { !it.isNaN() && !it.isInfinite() } ?: fallback
    fun bool(key: String, fallback: Boolean = false): Boolean = (map[key] as? Boolean) ?: fallback
    fun obj(key: String): JsonObj? = map[key] as? JsonObj
    fun list(key: String): List<Any?> = (map[key] as? List<*>) ?: emptyList<Any?>()
    fun objects(key: String): List<JsonObj> = list(key).filterIsInstance<JsonObj>()
    fun ints(key: String): IntArray = list(key).filterIsInstance<Number>().map { MiniJson.toInt(it) }.toIntArray()
}

/** A small JSON reader and writer (objects are [JsonObj], arrays are lists, numbers are Long or Double). */
object MiniJson {
    class ParseError(message: String) : Exception(message)

    /** A number as an Int; a colour written unsigned (0xFFE9ECF2 as 4293848306) wraps to the same bits. */
    fun toInt(n: Number): Int = if (n is Double || n is Float) n.toDouble().toLong().toInt() else n.toLong().toInt()

    fun parse(text: String): Any? {
        val p = Parser(text)
        val v = p.value(0)
        p.skipSpace()
        if (p.pos < text.length) throw ParseError("text after the value at ${p.pos}")
        return v
    }

    fun parseObject(text: String): JsonObj = parse(text) as? JsonObj ?: throw ParseError("not an object")

    private class Parser(val s: String) {
        var pos = 0

        fun skipSpace() {
            while (pos < s.length && (s[pos] == ' ' || s[pos] == '\n' || s[pos] == '\r' || s[pos] == '\t')) pos++
        }

        fun value(depth: Int): Any? {
            if (depth > 64) throw ParseError("nested too deep")
            skipSpace()
            if (pos >= s.length) throw ParseError("unexpected end")
            return when (val c = s[pos]) {
                '{' -> obj(depth)
                '[' -> arr(depth)
                '"' -> string()
                't' -> word("true", true)
                'f' -> word("false", false)
                'n' -> word("null", null)
                else -> if (c == '-' || c in '0'..'9') number() else throw ParseError("unexpected '$c' at $pos")
            }
        }

        private fun word(w: String, v: Any?): Any? {
            if (!s.startsWith(w, pos)) throw ParseError("unexpected text at $pos")
            pos += w.length
            return v
        }

        private fun number(): Any {
            val start = pos
            if (s[pos] == '-') pos++
            while (pos < s.length && (s[pos] in '0'..'9' || s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E' || s[pos] == '+' || s[pos] == '-')) pos++
            val t = s.substring(start, pos)
            return t.toLongOrNull() ?: t.toDoubleOrNull() ?: throw ParseError("bad number '$t' at $start")
        }

        private fun string(): String {
            pos++  // the opening quote
            val sb = StringBuilder()
            while (true) {
                if (pos >= s.length) throw ParseError("string without an end")
                val c = s[pos++]
                when (c) {
                    '"' -> return sb.toString()
                    '\\' -> {
                        if (pos >= s.length) throw ParseError("string without an end")
                        when (val e = s[pos++]) {
                            'n' -> sb.append('\n')
                            't' -> sb.append('\t')
                            'r' -> sb.append('\r')
                            'b' -> sb.append('\b')
                            'f' -> sb.append('\u000C')
                            'u' -> {
                                if (pos + 4 > s.length) throw ParseError("short \\u escape")
                                sb.append((s.substring(pos, pos + 4).toIntOrNull(16) ?: throw ParseError("bad \\u escape")).toChar())
                                pos += 4
                            }
                            else -> sb.append(e)  // \" \\ \/
                        }
                    }
                    else -> sb.append(c)
                }
            }
        }

        private fun obj(depth: Int): JsonObj {
            pos++
            val o = JsonObj()
            skipSpace()
            if (pos < s.length && s[pos] == '}') {
                pos++
                return o
            }
            while (true) {
                skipSpace()
                if (pos >= s.length || s[pos] != '"') throw ParseError("a key expected at $pos")
                val key = string()
                skipSpace()
                if (pos >= s.length || s[pos] != ':') throw ParseError("':' expected at $pos")
                pos++
                o.map[key] = value(depth + 1)
                skipSpace()
                if (pos >= s.length) throw ParseError("object without an end")
                when (s[pos++]) {
                    ',' -> {}
                    '}' -> return o
                    else -> throw ParseError("',' or '}' expected at ${pos - 1}")
                }
            }
        }

        private fun arr(depth: Int): List<Any?> {
            pos++
            val list = ArrayList<Any?>()
            skipSpace()
            if (pos < s.length && s[pos] == ']') {
                pos++
                return list
            }
            while (true) {
                list += value(depth + 1)
                skipSpace()
                if (pos >= s.length) throw ParseError("array without an end")
                when (s[pos++]) {
                    ',' -> {}
                    ']' -> return list
                    else -> throw ParseError("',' or ']' expected at ${pos - 1}")
                }
            }
        }
    }

    fun write(value: Any?, indent: Int = 1): String = StringBuilder().also { put(it, value, indent, 0) }.toString()

    private fun number(d: Double): String {
        if (d.isNaN() || d.isInfinite()) return "0"
        val r = Math.rint(d)
        if (r == d && abs(d) < 1e15) return r.toLong().toString()
        return (Math.round(d * 10000.0) / 10000.0).toString()
    }

    private fun quote(sb: StringBuilder, s: String) {
        sb.append('"')
        for (c in s) {
            when {
                c == '"' -> sb.append("\\\"")
                c == '\\' -> sb.append("\\\\")
                c == '\n' -> sb.append("\\n")
                c == '\r' -> sb.append("\\r")
                c == '\t' -> sb.append("\\t")
                c < ' ' -> sb.append(String.format("\\u%04x", c.code))
                else -> sb.append(c)
            }
        }
        sb.append('"')
    }

    private fun put(sb: StringBuilder, v: Any?, indent: Int, level: Int) {
        fun newline(l: Int) {
            if (indent > 0) {
                sb.append('\n')
                repeat(l * indent) { sb.append(' ') }
            }
        }
        when (v) {
            null -> sb.append("null")
            is Boolean -> sb.append(v.toString())
            is Float -> sb.append(number(v.toDouble()))
            is Double -> sb.append(number(v))
            is Number -> sb.append(v.toLong().toString())
            is String -> quote(sb, v)
            is IntArray -> put(sb, v.toList(), indent, level)
            is JsonObj -> {
                if (v.map.isEmpty()) {
                    sb.append("{}")
                    return
                }
                sb.append('{')
                var first = true
                for ((k, x) in v.map) {
                    if (!first) sb.append(',')
                    first = false
                    newline(level + 1)
                    quote(sb, k)
                    sb.append(if (indent > 0) ": " else ":")
                    put(sb, x, indent, level + 1)
                }
                newline(level)
                sb.append('}')
            }
            is List<*> -> {
                // A list of plain values stays on one line (key codes); a list of objects gets a line per object.
                val plain = v.none { it is JsonObj || it is List<*> }
                sb.append('[')
                v.forEachIndexed { i, x ->
                    if (i > 0) sb.append(',')
                    if (!plain) newline(level + 1)
                    put(sb, x, indent, level + 1)
                }
                if (!plain && v.isNotEmpty()) newline(level)
                sb.append(']')
            }
            else -> quote(sb, v.toString())
        }
    }
}

internal inline fun <reified T : Enum<T>> enumOr(name: String, fallback: T): T =
    enumValues<T>().firstOrNull { it.name == name } ?: fallback

/** macOS virtual key codes (Carbon kVK_*): what a game's view reads as -[NSEvent keyCode]. */
object MacKeys {
    const val A = 0
    const val S = 1
    const val D = 2
    const val F = 3
    const val G = 5
    const val X = 7
    const val C = 8
    const val V = 9
    const val Q = 12
    const val W = 13
    const val E = 14
    const val R = 15
    const val T = 17
    const val K1 = 18
    const val K2 = 19
    const val K3 = 20
    const val K4 = 21
    const val K5 = 23
    const val ENTER = 36
    const val BACKSPACE = 51
    const val I = 34
    const val M = 46
    const val TAB = 48
    const val SPACE = 49
    const val ESCAPE = 53
    const val SHIFT = 56
    const val CONTROL = 59
    const val LEFT = 123
    const val RIGHT = 124
    const val DOWN = 125
    const val UP = 126

    /** Every key a control can be bound to: code and the name shown on the button and in the picker. */
    val ALL: List<Pair<Int, String>> = listOf(
        0 to "A", 11 to "B", 8 to "C", 2 to "D", 14 to "E", 3 to "F", 5 to "G", 4 to "H", 34 to "I", 38 to "J",
        40 to "K", 37 to "L", 46 to "M", 45 to "N", 31 to "O", 35 to "P", 12 to "Q", 15 to "R", 1 to "S", 17 to "T",
        32 to "U", 9 to "V", 13 to "W", 7 to "X", 16 to "Y", 6 to "Z",
        18 to "1", 19 to "2", 20 to "3", 21 to "4", 23 to "5", 22 to "6", 26 to "7", 28 to "8", 25 to "9", 29 to "0",
        49 to "Space", 36 to "Enter", 53 to "Esc", 48 to "Tab", 51 to "Backspace", 117 to "Delete",
        56 to "Shift", 59 to "Ctrl", 58 to "Alt", 55 to "Cmd", 60 to "Right Shift", 62 to "Right Ctrl", 61 to "Right Alt",
        57 to "Caps Lock",
        126 to "↑", 125 to "↓", 123 to "←", 124 to "→",
        122 to "F1", 120 to "F2", 99 to "F3", 118 to "F4", 96 to "F5", 97 to "F6", 98 to "F7", 100 to "F8",
        101 to "F9", 109 to "F10", 103 to "F11", 111 to "F12",
        115 to "Home", 119 to "End", 116 to "Page Up", 121 to "Page Down",
        27 to "-", 24 to "=", 33 to "[", 30 to "]", 41 to ";", 39 to "'", 43 to ",", 47 to ".", 44 to "/", 42 to "\\",
        50 to "`",
    )

    fun name(code: Int): String = ALL.firstOrNull { it.first == code }?.second ?: "key $code"
}

/**
 * Buttons of the virtual controller. Bit numbers must match VirtualGamepadButton in
 * runtime/frameworks/frameworks_core.hpp; the two triggers are analog axes, not bits.
 */
object PadButtons {
    const val A = 0
    const val B = 1
    const val X = 2
    const val Y = 3
    const val LB = 4
    const val RB = 5
    const val L3 = 6
    const val R3 = 7
    const val UP = 8
    const val DOWN = 9
    const val LEFT = 10
    const val RIGHT = 11
    const val MENU = 12
    const val OPTIONS = 13
    const val LT = 100
    const val RT = 101

    val ALL: List<Pair<Int, String>> = listOf(
        A to "A", B to "B", X to "X", Y to "Y", LB to "LB", RB to "RB", LT to "LT", RT to "RT", L3 to "L3", R3 to "R3",
        UP to "▲", DOWN to "▼", LEFT to "◀", RIGHT to "▶", MENU to "≡", OPTIONS to "⧉",
    )

    /** What a button is called in the layouts' files, whatever the game. */
    fun name(code: Int): String = ALL.firstOrNull { it.first == code }?.second ?: "?"

    /**
     * The game is a console's, whose pad has other letters on the same places (owner, 2026-12-22: "A and B change places"
     * in Mario Kart 8). Such a game takes the buttons by their place: the lower one is its B. So only what is written on them
     * changes ([sign]), not what they send, and a layout made before is right as well.
     */
    @Volatile var nintendo = false

    private val NINTENDO = mapOf(A to "B", B to "A", X to "Y", Y to "X", LB to "L", RB to "R", LT to "ZL", RT to "ZR", MENU to "+", OPTIONS to "−")

    /** What is written on a button. */
    fun sign(code: Int): String = (if (nintendo) NINTENDO[code] else null) ?: name(code)
}

/** The keyboard, the gamepad and the mouse as pictures to press on: where each of their buttons lies. */
object PressMaps {
    class Spot(val action: ControlAction, private val name: String, val x: Float, val y: Float, val w: Float, val h: Float, val round: Boolean = false) {
        val text: String get() = if (action.type == ControlAction.Type.PAD) PadButtons.sign(action.code) else name
    }
    class Picture(val w: Float, val h: Float, val spots: List<Spot>)

    private val SHORT = mapOf(60 to "Shift", 62 to "Ctrl", 61 to "Alt", 57 to "Caps", 116 to "PgUp", 121 to "PgDn", 117 to "Del")

    /** A full keyboard, its rows as they lie on a desk. A key is one unit wide. */
    val keyboard: Picture by lazy {
        val spots = ArrayList<Spot>()
        fun row(y: Float, h: Float, vararg keys: Pair<Int, Float>, from: Float = 0f) {
            var x = from
            for ((code, w) in keys) {
                spots += Spot(ControlAction.key(code), SHORT[code] ?: MacKeys.name(code), x, y, w, h)
                x += w
            }
        }
        fun keys(codes: String): Array<Pair<Int, Float>> =
            codes.map { c -> MacKeys.ALL.first { it.second == c.toString() }.first to 1f }.toTypedArray()
        row(0f, 0.8f, MacKeys.ESCAPE to 1.5f, *listOf(122, 120, 99, 118, 96, 97, 98, 100, 101, 109, 103, 111).map { it to 1f }.toTypedArray(), 117 to 1.5f)
        row(0.95f, 1f, *keys("`1234567890-="), MacKeys.BACKSPACE to 2f)
        row(1.95f, 1f, MacKeys.TAB to 1.5f, *keys("QWERTYUIOP[]"), 42 to 1.5f)
        row(2.95f, 1f, 57 to 1.75f, *keys("ASDFGHJKL;'"), MacKeys.ENTER to 2.25f)
        row(3.95f, 1f, MacKeys.SHIFT to 2.25f, *keys("ZXCVBNM,./"), 60 to 2.75f)
        row(4.95f, 1f, MacKeys.CONTROL to 1.5f, 58 to 1.25f, 55 to 1.25f, MacKeys.SPACE to 8.25f, 61 to 1.25f, 62 to 1.5f)
        row(0.95f, 1f, 115 to 1.5f, 116 to 1.5f, from = 15.4f)
        row(1.95f, 1f, 119 to 1.5f, 121 to 1.5f, from = 15.4f)
        row(3.95f, 1f, MacKeys.UP to 1f, from = 16.4f)
        row(4.95f, 1f, MacKeys.LEFT to 1f, MacKeys.DOWN to 1f, MacKeys.RIGHT to 1f, from = 15.4f)
        Picture(18.4f, 5.95f, spots)
    }

    /** A controller seen from the front, its shoulders above it. */
    val gamepad: Picture by lazy {
        fun spot(code: Int, cx: Float, cy: Float, w: Float, h: Float = w, round: Boolean = false) =
            Spot(ControlAction.pad(code), PadButtons.name(code), cx - w / 2f, cy - h / 2f, w, h, round)
        Picture(100f, 58f, listOf(
            spot(PadButtons.LT, 20f, 4.5f, 18f, 8f), spot(PadButtons.LB, 20f, 13.5f, 18f, 7f),
            spot(PadButtons.RT, 80f, 4.5f, 18f, 8f), spot(PadButtons.RB, 80f, 13.5f, 18f, 7f),
            spot(PadButtons.L3, 21f, 31f, 13f, round = true), spot(PadButtons.R3, 63f, 46f, 13f, round = true),
            spot(PadButtons.UP, 37f, 38.5f, 7.4f), spot(PadButtons.DOWN, 37f, 53.3f, 7.4f),
            spot(PadButtons.LEFT, 29.6f, 45.9f, 7.4f), spot(PadButtons.RIGHT, 44.4f, 45.9f, 7.4f),
            spot(PadButtons.Y, 80f, 23.2f, 8.4f, round = true), spot(PadButtons.A, 80f, 38.8f, 8.4f, round = true),
            spot(PadButtons.X, 72.2f, 31f, 8.4f, round = true), spot(PadButtons.B, 87.8f, 31f, 8.4f, round = true),
            spot(PadButtons.OPTIONS, 44f, 26f, 9f, 6f), spot(PadButtons.MENU, 56f, 26f, 9f, 6f),
        ))
    }

    /** A mouse from above: its two buttons and the wheel, which turns both ways and is pressed. */
    val mouse: Picture by lazy {
        Picture(100f, 58f, listOf(
            Spot(ControlAction.mouse(0), ControlTemplates.mouseButtonName(0), 27f, 2f, 16.5f, 30f),
            Spot(ControlAction(ControlAction.Type.WHEEL_UP), "▲", 44.5f, 2f, 11f, 9f),
            Spot(ControlAction.mouse(2), ControlTemplates.mouseButtonName(2), 44.5f, 12f, 11f, 10f),
            Spot(ControlAction(ControlAction.Type.WHEEL_DOWN), "▼", 44.5f, 23f, 11f, 9f),
            Spot(ControlAction.mouse(1), ControlTemplates.mouseButtonName(1), 56.5f, 2f, 16.5f, 30f),
        ))
    }
}

/**
 * One thing a control can send: a key, a mouse button, a controller button, a wheel notch. A button's main binding is
 * its [ControlElement.bind] and codes; this form is for everything a control sends besides it: the alternative of the
 * shift layer, the steps of a macro, the sectors of a radial menu, the button a stick holds at its edge.
 */
class ControlAction(var type: Type = Type.KEY, var code: Int = 0, var label: String = "") {
    enum class Type { KEY, MOUSE, PAD, WHEEL_UP, WHEEL_DOWN }

    fun copy(): ControlAction = ControlAction(type, code, label)

    /** The name of what is sent: "Shift", "LMB", "RT". */
    val autoName: String
        get() = when (type) {
            Type.KEY -> MacKeys.name(code)
            Type.MOUSE -> ControlTemplates.mouseButtonName(code)
            Type.PAD -> PadButtons.sign(code)
            Type.WHEEL_UP -> str(R.string.wheel)
            Type.WHEEL_DOWN -> str(R.string.wheel_2)
        }

    /** What the player named it, or [autoName]. */
    val name: String get() = label.ifEmpty { autoName }

    fun toJson(): JsonObj = JsonObj().put("t", type.name).put("c", code).also { if (label.isNotEmpty()) it.put("label", label) }

    override fun equals(other: Any?): Boolean = other is ControlAction && other.type == type && other.code == code
    override fun hashCode(): Int = type.ordinal * 1000 + code

    companion object {
        fun fromJson(o: JsonObj): ControlAction = ControlAction(enumOr(o.str("t"), Type.KEY), o.int("c"), o.str("label"))
        fun key(code: Int, label: String = "") = ControlAction(Type.KEY, code, label)
        fun mouse(button: Int, label: String = "") = ControlAction(Type.MOUSE, button, label)
        fun pad(code: Int, label: String = "") = ControlAction(Type.PAD, code, label)
    }
}

/**
 * One control on the screen: what it is, what it sends, where it sits and how it looks. Everything a player can
 * change in the editor is here, so a layout is data: a game can keep its own shapes and colours.
 *
 * Place: the centre is ([ax] x view width + [dx] units, [ay] x view height + [dy] units), a unit being 1 % of the
 * view's shorter side (times the player's overall scale); [hw] / [hh] are the half sizes in units. So a control stays
 * at the same distance from its edge or from the middle on every screen.
 */
class ControlElement(
    var id: String,
    var kind: Kind,
    var bind: Bind,
    /** Key code, mouse button (0 left, 1 right, 2 middle), PadButtons code; for a stick of keys: up, down, left, right. */
    var codes: IntArray = intArrayOf(),
    var ax: Float = 0.5f,
    var ay: Float = 0.5f,
    var dx: Float = 0f,
    var dy: Float = 0f,
    var hw: Float = 6f,
    var hh: Float = 6f,
    var label: String = "",
    var sub: String = "",
    var shape: Shape = Shape.CIRCLE,
    var color: Int = ControlColors.NEUTRAL,
    /** How a button holds its binding: while touched, tap on / tap off (sprint, aim), or pressed again and again. */
    var press: Press = Press.HOLD,
    /** Keyboard-and-mouse layouts: shown while the game holds the cursor (gameplay), in menus, or always. */
    var mode: Mode = Mode.BOTH,
) {
    /**
     * BUTTON, STICK and DPAD since the first layouts; TOUCHPAD is an area whose swipes turn the camera; WHEEL is a
     * button that opens a ring of choices while it is held (slide to one, let go).
     */
    enum class Kind { BUTTON, STICK, DPAD, TOUCHPAD, WHEEL }

    enum class Bind {
        PAD_BUTTON, PAD_STICK_LEFT, PAD_STICK_RIGHT,   // the virtual controller
        PAD_DPAD,                                      // its d-pad as one cross (Kind.DPAD; a cross of four keys is KEYS_STICK)
        KEY, MOUSE_BUTTON, WHEEL_UP, WHEEL_DOWN,       // keyboard and mouse buttons
        KEYS_STICK, MOUSE_STICK,                       // a stick that presses four keys / moves the mouse (a touchpad: mouse movement)
        RIGHT_CLICK_NEXT,                              // menus: the next tap is a right click
        SETTINGS,                                      // the gear: opens the in-game panel (always present)
        KEYBOARD,                                      // opens the Android keyboard for the game's text fields (always present)
        LAYER,                                         // the shift layer: while on, buttons send their alternative binding
        MACRO,                                         // several bindings: one after another, or all together (a chord)
        RADIAL,                                        // Kind.WHEEL: the ring's sectors are the element's steps
        HIDE_CONTROLS,                                 // hides every control but the service buttons, and shows them again
        SWITCH_LAYOUT,                                 // the next layout of the game
        POINTER_MODE,                                  // a free cursor: under the finger (touch), or a pointer the finger steers (mouse)
    }

    /** [label] and [sub] as they are shown: a pad button without a name of the player's has the sign of the game's pad. */
    val shownLabel: String get() = signed(label)
    val shownSub: String get() = signed(sub)
    private fun signed(text: String): String {
        val code = codes.firstOrNull() ?: return text
        return if (bind == Bind.PAD_BUTTON && text == PadButtons.name(code)) PadButtons.sign(code) else text
    }

    /** The other way: [shown] typed as the name of this control. */
    fun rename(shown: String) {
        val code = codes.firstOrNull()
        label = if (bind == Bind.PAD_BUTTON && code != null && shown == PadButtons.sign(code)) PadButtons.name(code) else shown
    }

    /** TRIGGER: a tab with a domed top and small lower corners (LT / RT of the console layout; not offered in the editor). */
    enum class Shape { CIRCLE, ROUNDED, SQUARE, PILL, TRIGGER }

    enum class Mode { GAME, MENU, BOTH }

    enum class Press { HOLD, TOGGLE, TURBO }

    /** Where the camera movement of a finger goes: by the binding (a controller button: the right stick; else the mouse). */
    enum class Look { AUTO, MOUSE, STICK_RIGHT, STICK_LEFT }

    /** Presses per second of a turbo button. */
    var turboHz = 10
    /** The control's own opacity, percent of the layout's. */
    var alpha = 100
    /** A button: while it is held, moving the finger turns the camera (fire and aim with one thumb). */
    var aim = false
    var aimTo = Look.AUTO
    /** Camera speed of this control (aim button, touchpad, mouse stick), percent of the look sensitivity. */
    var sens = 100
    var invertX = false
    var invertY = false
    /** A button: gyroscope aiming works while it is held or latched (LiveSettings.gyroMode "with marked buttons"). */
    var gyro = false
    /** What the button sends instead while the shift layer is on. */
    var alt: ControlAction? = null
    /** The steps of a macro; the sectors of a radial menu. */
    val steps = ArrayList<ControlAction>()
    /** A macro in sequence: how long each step is held and the pause after it, ms. A radial menu: the length of its tap. */
    var stepMs = 60
    /** A macro: every step is held together while the button is (Ctrl+C) instead of one after another. */
    var chord = false
    /**
     * The console look (the CONSOLE template): outline-only controls with a brighter rim, a small knob and a run arc on a stick
     * that has an [edge], a d-pad without arrows, and icons for the view / menu / L3 / R3 buttons when their label is empty.
     */
    var console = false
    /** A stick: its centre is where the finger lands inside the element's box. */
    var floating = false
    /** A stick: dead zone, percent of the range, and the response exponent x100 (100 = linear, 200 = precise near the centre). */
    var dead = 0
    var curve = 100
    /** A stick: held while it is pushed to [edgeAt] percent of its range or further (run). */
    var edge: ControlAction? = null
    var edgeAt = 92

    val toggle: Boolean get() = press == Press.TOGGLE

    /** A service button: the gear, the keyboard, hide, the next layout, touch / mouse. Tapped, never held; drawn small and quiet. */
    val isService: Boolean
        get() = bind == Bind.SETTINGS || bind == Bind.KEYBOARD || bind == Bind.HIDE_CONTROLS || bind == Bind.SWITCH_LAYOUT ||
            bind == Bind.POINTER_MODE

    /** The two buttons every layout keeps (ControlProfile.ensureGear). */
    val isFixed: Boolean get() = bind == Bind.SETTINGS || bind == Bind.KEYBOARD

    /** An area rather than a thing: a touchpad or the zone of a floating stick. May be as large as the screen. */
    val isZone: Boolean get() = kind == Kind.TOUCHPAD || (kind == Kind.STICK && floating)

    fun copy(): ControlElement = fromJson(toJson())

    fun toJson(): JsonObj {
        val o = JsonObj()
            .put("id", id).put("kind", kind.name).put("bind", bind.name).put("codes", codes.toList())
            .put("ax", ax).put("ay", ay).put("dx", dx).put("dy", dy)
            .put("hw", hw).put("hh", hh).put("label", label).put("sub", sub)
            .put("shape", shape.name).put("color", color)
            // "toggle" is what version 1 read; an older build still gets the tap-on / tap-off buttons right.
            .put("toggle", press == Press.TOGGLE).put("mode", mode.name).put("press", press.name)
        if (press == Press.TURBO || turboHz != 10) o.put("turboHz", turboHz)
        if (alpha != 100) o.put("alpha", alpha)
        if (aim) o.put("aim", true)
        if (aimTo != Look.AUTO) o.put("aimTo", aimTo.name)
        if (sens != 100) o.put("sens", sens)
        if (invertX) o.put("invertX", true)
        if (invertY) o.put("invertY", true)
        if (gyro) o.put("gyro", true)
        alt?.let { o.put("alt", it.toJson()) }
        if (steps.isNotEmpty()) o.put("steps", steps.map { it.toJson() })
        if (stepMs != 60) o.put("stepMs", stepMs)
        if (chord) o.put("chord", true)
        if (floating) o.put("floating", true)
        if (console) o.put("console", true)
        if (dead != 0) o.put("dead", dead)
        if (curve != 100) o.put("curve", curve)
        edge?.let { o.put("edge", it.toJson()) }
        if (edgeAt != 92) o.put("edgeAt", edgeAt)
        return o
    }

    companion object {
        const val MIN_HALF = 2f
        /** Buttons, sticks, d-pads. */
        const val MAX_HALF = 40f
        /** Touchpads and floating-stick zones: up to the whole screen of a 21:9 phone. */
        const val MAX_ZONE_HALF = 130f

        fun fromJson(o: JsonObj): ControlElement {
            val e = ControlElement(
                id = o.str("id", "c"),
                kind = enumOr(o.str("kind"), Kind.BUTTON),
                bind = enumOr(o.str("bind"), Bind.KEY),
                codes = o.ints("codes"),
                ax = o.float("ax", 0.5f).coerceIn(0f, 1f),
                ay = o.float("ay", 0.5f).coerceIn(0f, 1f),
                dx = o.float("dx", 0f),
                dy = o.float("dy", 0f),
                hw = o.float("hw", 6f).coerceIn(MIN_HALF, MAX_ZONE_HALF),
                hh = o.float("hh", 6f).coerceIn(MIN_HALF, MAX_ZONE_HALF),
                label = o.str("label"),
                sub = o.str("sub"),
                shape = enumOr(o.str("shape"), Shape.CIRCLE),
                color = o.int("color", ControlColors.NEUTRAL),
                // Version 1 knew only "toggle".
                press = if (o.has("press")) enumOr(o.str("press"), Press.HOLD) else if (o.bool("toggle")) Press.TOGGLE else Press.HOLD,
                mode = enumOr(o.str("mode"), Mode.BOTH),
            )
            e.turboHz = o.int("turboHz", 10).coerceIn(2, 30)
            e.alpha = o.int("alpha", 100).coerceIn(10, 100)
            e.aim = o.bool("aim")
            e.aimTo = enumOr(o.str("aimTo"), Look.AUTO)
            e.sens = o.int("sens", 100).coerceIn(10, 400)
            e.invertX = o.bool("invertX")
            e.invertY = o.bool("invertY")
            e.gyro = o.bool("gyro")
            e.alt = o.obj("alt")?.let { ControlAction.fromJson(it) }
            for (s in o.objects("steps")) if (e.steps.size < 16) e.steps += ControlAction.fromJson(s)
            e.stepMs = o.int("stepMs", 60).coerceIn(20, 1000)
            e.chord = o.bool("chord")
            e.floating = o.bool("floating")
            e.console = o.bool("console")
            e.dead = o.int("dead", 0).coerceIn(0, 50)
            e.curve = o.int("curve", 100).coerceIn(50, 300)
            e.edge = o.obj("edge")?.let { ControlAction.fromJson(it) }
            e.edgeAt = o.int("edgeAt", 92).coerceIn(50, 100)
            if (!e.isZone) {
                e.hw = e.hw.coerceAtMost(MAX_HALF)
                e.hh = e.hh.coerceAtMost(MAX_HALF)
            }
            return e
        }
    }
}

/** The colours a control can take. The values of the app's palette (Ui) are repeated here: this file has no Android. */
object ControlColors {
    const val NEUTRAL = 0xFFE9ECF2.toInt()
    /** = Ui.ACCENT: what a neutral control lights up with, and the one colour the built-in layouts use for the main action. */
    const val ACCENT = 0xFF7B6CFF.toInt()
    const val BLUE = 0xFF4CC9F0.toInt()
    const val GREEN = 0xFF3DD68C.toInt()
    const val AMBER = 0xFFFFB84D.toInt()
    const val RED = 0xFFFF5D6C.toInt()
    const val PINK = 0xFFFF7AC6.toInt()
    val PALETTE: List<Pair<Int, String>>
        get() = listOf(
            NEUTRAL to str(R.string.white),
            ACCENT to str(R.string.violet),
            BLUE to str(R.string.blue),
            GREEN to str(R.string.green),
            AMBER to str(R.string.amber),
            RED to str(R.string.red),
            PINK to str(R.string.pink),
        )
}

/** A named layout of controls: a virtual controller, or keyboard and mouse. */
class ControlProfile(
    var id: String,
    var name: String,
    val type: Type,
    /** The built-in layout this one started from ("" for one made from nothing): what "reset" goes back to. */
    val template: String,
    val elements: MutableList<ControlElement>,
) {
    enum class Type { GAMEPAD, KBM }

    init {
        ensureGear(this)
    }

    fun toJson(): JsonObj = JsonObj().put("id", id).put("name", name).put("type", type.name)
        .put("template", template).put("elements", elements.map { it.toJson() })

    /** The controls alone, as text: what the editor's undo keeps. */
    fun elementsText(): String = MiniJson.write(elements.map { it.toJson() }, 0)

    /** Puts back controls saved by [elementsText]. False (nothing changed) when the text is not a list of controls. */
    fun restoreElements(text: String): Boolean {
        val list = try {
            (MiniJson.parse(text) as? List<*>)?.filterIsInstance<JsonObj>()?.map { ControlElement.fromJson(it) }
        } catch (_: Exception) {
            null
        } ?: return false
        elements.clear()
        elements += list
        ensureGear(this)
        return true
    }

    /** An id no control of this layout has yet. */
    fun newElementId(): String {
        val ids = elements.map { it.id }.toSet()
        var n = 1
        while ("c$n" in ids) n++
        return "c$n"
    }

    companion object {
        fun fromJson(o: JsonObj, version: Int = ControlProfiles.VERSION): ControlProfile {
            val type = if (o.str("type") == Type.KBM.name) Type.KBM else Type.GAMEPAD
            val template = o.str("template")
            val seen = HashSet<String>()
            val list = ArrayList<ControlElement>()
            for (j in o.objects("elements")) {
                val e = try { ControlElement.fromJson(j) } catch (_: Exception) { continue }
                if (version < 2) ControlMigration.fromV1(e, type, template)
                if (version < 3) ControlMigration.fromV2(e, type, template)
                // Ids are what the editor's undo and selection go by: two controls never share one.
                if (!seen.add(e.id)) {
                    var n = 2
                    while (!seen.add("${e.id}_$n")) n++
                    e.id = "${e.id}_$n"
                }
                list += e
            }
            return ControlProfile(o.str("id", "layout"), o.str("name"), type, template, list)
        }

        /**
         * Every layout keeps the gear (without it the in-game panel and the editor could not be opened again) and the
         * keyboard button (text fields: names, chat, console), added to layouts saved before it existed.
         */
        fun ensureGear(p: ControlProfile) {
            if (p.elements.none { it.bind == ControlElement.Bind.SETTINGS }) p.elements += ControlTemplates.gear(p.type)
            if (p.elements.none { it.bind == ControlElement.Bind.KEYBOARD }) p.elements += ControlTemplates.keyboardButton(p.type)
        }
    }
}

/**
 * What changed between versions of controls.json, applied when an older file is read. Nothing a player made is
 * dropped: bindings, places and sizes stay as they are. Only values that are exactly what the old built-in layouts
 * set are moved to what the new ones set, so a layout nobody edited takes the new look.
 */
object ControlMigration {
    /**
     * Version 1 (up to 0.1.19): no "version" key; "toggle" was the only press mode (read in ControlElement.fromJson).
     * Its built-in layouts coloured the face buttons like an Xbox pad and the fire button red, and kept the gear and
     * the keyboard button at the bottom centre, over the picture.
     */
    fun fromV1(e: ControlElement, type: ControlProfile.Type, template: String) {
        val builtIn = template == ControlTemplates.GAMEPAD || template == ControlTemplates.KBM || template == ControlTemplates.KBM_CP2077
        if (!builtIn) return
        if (template == ControlTemplates.GAMEPAD && e.bind == ControlElement.Bind.PAD_BUTTON) {
            val old = when (e.id) {
                "y" -> ControlColors.AMBER
                "a" -> ControlColors.GREEN
                "x" -> ControlColors.BLUE
                "b" -> ControlColors.RED
                else -> 0
            }
            if (old != 0 && e.color == old) e.color = ControlColors.NEUTRAL
        }
        if (template != ControlTemplates.GAMEPAD) {
            if ((e.id == "lmb" || e.id == "fire") && e.color == ControlColors.RED) e.color = ControlColors.ACCENT
            if ((e.id == "rmbtn" || e.id == "aim") && e.color == ControlColors.BLUE) e.color = ControlColors.NEUTRAL
            if (e.id == "use" && e.color == ControlColors.ACCENT) e.color = ControlColors.NEUTRAL
        }
        fun at(ax: Float, ay: Float, dx: Float, dy: Float) =
            e.ax == ax && e.ay == ay && abs(e.dx - dx) < 0.01f && abs(e.dy - dy) < 0.01f
        if (e.bind == ControlElement.Bind.SETTINGS && template == ControlTemplates.GAMEPAD && at(0.5f, 1f, 0f, -6f)) {
            ControlTemplates.gear(type).let { n -> e.ax = n.ax; e.ay = n.ay; e.dx = n.dx; e.dy = n.dy; e.hw = n.hw; e.hh = n.hh }
        }
        if (e.bind == ControlElement.Bind.KEYBOARD && at(0.5f, 1f, 0f, -16f)) {
            ControlTemplates.keyboardButton(type).let { n -> e.ax = n.ax; e.ay = n.ay; e.dx = n.dx; e.dy = n.dy; e.hw = n.hw; e.hh = n.hh }
        }
    }

    /**
     * Version 2 (up to 0.5.57): the templates for keyboard and mouse kept their buttons to gameplay, so nothing was on screen
     * until the game itself began (owner, 2026-12-22). A control the player added has an id of its own ("c1"): it stays as it is.
     */
    fun fromV2(e: ControlElement, type: ControlProfile.Type, template: String) {
        if (type != ControlProfile.Type.KBM || template.isEmpty() || template == ControlTemplates.EMPTY) return
        if (e.mode == ControlElement.Mode.GAME && !e.isZone && !OWN_ID.matches(e.id)) e.mode = ControlElement.Mode.BOTH
    }

    private val OWN_ID = Regex("c\\d+(_\\d+)?")
}

/**
 * The control layouts of one game (files/games/<id>/controls.json): the list and which one is on screen. Reading and
 * writing the file is ControlStore's (ControlProfiles.kt); this is the list itself and its text form.
 */
class ControlProfiles(val profiles: MutableList<ControlProfile>, var selectedId: String) {
    /** The version of the text this list was read from ([VERSION] for a list made here). */
    var loadedVersion = VERSION

    val selected: ControlProfile get() = profiles.firstOrNull { it.id == selectedId } ?: profiles.first()

    fun select(id: String) {
        if (profiles.any { it.id == id }) selectedId = id
    }

    /** The layout after the one on screen (the "next layout" button); the same one when it is alone. */
    fun selectNext(): ControlProfile {
        val i = profiles.indexOf(selected)
        selectedId = profiles[(i + 1) % profiles.size].id
        return selected
    }

    private fun newId(): String {
        var n = 1
        while (profiles.any { it.id == "custom$n" }) n++
        return "custom$n"
    }

    /** A new layout from a built-in template; its id is unique among the game's layouts. */
    fun add(name: String, type: ControlProfile.Type, template: String): ControlProfile {
        val p = ControlProfile(newId(), name, type, template, ControlTemplates.build(template, type).toMutableList())
        profiles += p
        return p
    }

    /** A new layout with the same controls as [src] (and the same template to reset to). */
    fun duplicate(src: ControlProfile, name: String): ControlProfile {
        val p = ControlProfile(newId(), name, src.type, src.template, src.elements.map { it.copy() }.toMutableList())
        profiles += p
        return p
    }

    /** Removes a layout the player made; the two built-in ones stay (they can only be reset). */
    fun remove(id: String): Boolean {
        val p = profiles.firstOrNull { it.id == id } ?: return false
        if (isBuiltIn(p)) return false
        profiles.remove(p)
        if (selectedId == id) selectedId = profiles.first().id
        return true
    }

    /**
     * Version 4 (owner, 2026-12-23): the built-in Gamepad layout becomes the console pad, so no one has to make a new layout to get
     * it. What the player had there is kept by ControlProfiles.save as controls.v<N>.json; other layouts are not touched.
     */
    fun adoptConsole() {
        val i = profiles.indexOfFirst { it.id == ID_GAMEPAD && it.type == ControlProfile.Type.GAMEPAD }
        if (i < 0 || profiles[i].template == ControlTemplates.CONSOLE) return
        val old = profiles[i]
        profiles[i] = ControlProfile(old.id, old.name, old.type, ControlTemplates.CONSOLE,
            ControlTemplates.build(ControlTemplates.CONSOLE, old.type).toMutableList()).also { ControlProfile.ensureGear(it) }
    }

    fun isBuiltIn(p: ControlProfile): Boolean = p.id == ID_GAMEPAD || p.id == ID_KBM

    /** [name], with a number behind it when another layout is called so already. */
    fun freeName(name: String): String {
        if (profiles.none { it.name == name }) return name
        var n = 2
        while (profiles.any { it.name == "$name $n" }) n++
        return "$name $n"
    }

    /** Back to the template the layout started from: every move, size, binding and look the player changed is dropped. */
    fun reset(p: ControlProfile) {
        p.elements.clear()
        p.elements += ControlTemplates.build(p.template, p.type)
        ControlProfile.ensureGear(p)
    }

    fun toJson(): JsonObj = JsonObj().put("version", VERSION).put("selected", selectedId).put("profiles", profiles.map { it.toJson() })

    fun serialize(): String = MiniJson.write(toJson(), 1)

    /** One layout as a text another player (or another game) can import. */
    fun exportText(p: ControlProfile): String =
        MiniJson.write(JsonObj().put("machlator_layout", VERSION).put("profile", p.toJson()), 1)

    /**
     * Adds the layouts of [text]: one exported layout, or a whole controls.json (every layout of it). Each gets a new
     * id, and a name that says where it came from when the name is taken. Returns what was added; empty when the text
     * holds no layout.
     */
    fun importText(text: String): List<ControlProfile> {
        val o = try { MiniJson.parseObject(text.trim().removePrefix("﻿")) } catch (_: Exception) { return emptyList() }
        val sources = ArrayList<Pair<JsonObj, Int>>()
        o.obj("profile")?.let { sources += it to o.int("machlator_layout", 1) }
        for (p in o.objects("profiles")) sources += p to o.int("version", 1)
        if (sources.isEmpty() && o.has("elements")) sources += o to o.int("version", 1)
        val added = ArrayList<ControlProfile>()
        for ((j, version) in sources) {
            // A layout without a single control is not one (every layout read gets its gear, so the text is asked).
            if (j.objects("elements").isEmpty()) continue
            val read = try { ControlProfile.fromJson(j, version) } catch (_: Exception) { continue }
            var name = read.name.ifEmpty { str(R.string.imported) }
            if (profiles.any { it.name == name }) {
                var n = 2
                while (profiles.any { it.name == "$name ($n)" }) n++
                name = "$name ($n)"
            }
            val p = ControlProfile(newId(), name, read.type, read.template, read.elements)
            profiles += p
            added += p
        }
        return added
    }

    companion object {
        /**
         * 1: up to 0.1.19 (no "version" key). 2: press modes, aim, touchpads, radial menus, per-control options. 3: the buttons of
         * the built-in keyboard-and-mouse layouts are shown in menus too. 4: the built-in Gamepad layout is the console pad.
         */
        const val VERSION = 4
        const val ID_GAMEPAD = "gamepad"
        const val ID_KBM = "kbm"

        /** The list a controls.json holds, older versions brought up to this one; null when it is not readable or empty. */
        fun parse(text: String): ControlProfiles? {
            val o = try { MiniJson.parseObject(text.trim().removePrefix("﻿")) } catch (_: Exception) { return null }
            val version = o.int("version", 1)
            val list = o.objects("profiles").mapNotNull { runCatching { ControlProfile.fromJson(it, version) }.getOrNull() }.toMutableList()
            if (list.isEmpty()) return null
            // Two layouts never share an id (a hand-edited file): the later one gets a new one.
            val seen = HashSet<String>()
            for (p in list) {
                if (!seen.add(p.id)) {
                    var n = 1
                    while (!seen.add("custom$n")) n++
                    p.id = "custom$n"
                }
            }
            val sel = o.str("selected")
            return ControlProfiles(list, if (list.any { it.id == sel }) sel else list.first().id).also { it.loadedVersion = version }
        }

        /** The two layouts a game starts with: "Gamepad", and "Keyboard and mouse" from [kbmTemplate]. */
        fun defaults(kbmTemplate: String, touchFirst: Boolean): ControlProfiles {
            val list = mutableListOf(
                ControlProfile(ID_GAMEPAD, str(R.string.gamepad), ControlProfile.Type.GAMEPAD, ControlTemplates.CONSOLE,
                    ControlTemplates.build(ControlTemplates.CONSOLE, ControlProfile.Type.GAMEPAD).toMutableList()),
                ControlProfile(ID_KBM, str(R.string.keyboard_and_mouse), ControlProfile.Type.KBM, kbmTemplate,
                    ControlTemplates.build(kbmTemplate, ControlProfile.Type.KBM).toMutableList()),
            )
            return ControlProfiles(list, if (touchFirst) ID_KBM else ID_GAMEPAD)
        }
    }
}

/** The editor's undo and redo: states of a layout's controls ([ControlProfile.elementsText]) before each change. */
class EditHistory(private val limit: Int = 80) {
    private val undo = ArrayList<String>()
    private val redo = ArrayList<String>()
    private var lastKey: String? = null
    private var lastAt = 0L

    val canUndo: Boolean get() = undo.isNotEmpty()
    val canRedo: Boolean get() = redo.isNotEmpty()

    /**
     * Called before a change with the state it is about to replace. Changes that share a [key] and follow one another
     * within a moment (a drag, a slider, typing a name) are one step.
     */
    fun mark(state: String, key: String?, nowMs: Long) {
        if (key != null && key == lastKey && nowMs - lastAt < 1200L) {
            lastAt = nowMs
            return
        }
        lastKey = key
        lastAt = nowMs
        if (undo.lastOrNull() != state) {
            undo += state
            if (undo.size > limit) undo.removeAt(0)
        }
        redo.clear()
    }

    /** The state before the last change, or null; [current] becomes what redo returns to. */
    fun undo(current: String): String? {
        lastKey = null
        while (undo.isNotEmpty()) {
            val s = undo.removeAt(undo.size - 1)
            if (s != current) {
                redo += current
                return s
            }
        }
        return null
    }

    fun redo(current: String): String? {
        lastKey = null
        if (redo.isEmpty()) return null
        val s = redo.removeAt(redo.size - 1)
        if (undo.lastOrNull() != current) undo += current
        return s
    }

    fun clear() {
        undo.clear()
        redo.clear()
        lastKey = null
    }
}

/** The built-in layouts and the ready-made pieces the editor's "Add" offers. */
object ControlTemplates {
    const val GAMEPAD = "gamepad"
    const val KBM = "kbm"
    const val KBM_CP2077 = "kbm_cp2077"
    const val SHOOTER = "shooter"
    /** The pad of Resident Evil Village on iPhone: round buttons, domed triggers, outline look. */
    const val CONSOLE = "console"
    const val SHOOTER_KBM = "shooter_kbm"
    const val MINIMAL = "minimal"
    const val MINIMAL_KBM = "minimal_kbm"
    const val RTS = "rts"
    /** Up to 0.5.57: the shooter with every button shown in menus too, as all of them are now. */
    const val FPS = "fps"
    const val EMPTY = "empty"

    private val B = ControlElement.Kind.BUTTON
    private val S = ControlElement.Kind.STICK
    private val GAME = ControlElement.Mode.GAME
    private val PILL = ControlElement.Shape.PILL
    private val ROUNDED = ControlElement.Shape.ROUNDED
    private val TOGGLE = ControlElement.Press.TOGGLE
    private val GP = ControlProfile.Type.GAMEPAD
    private val KM = ControlProfile.Type.KBM

    /** The keyboard-and-mouse template a game profile brings, or the general one. */
    fun kbmTemplateFor(profileId: String): String = if (GameProfiles.hasOwnKeyboardLayout(profileId)) KBM_CP2077 else KBM

    /**
     * What a new layout of [type] can start from: template id and its name, in the order they are offered. Each looks and plays
     * unlike the others (the test compares them); a game with keys of its own gets them in place of the general ones.
     */
    fun choices(type: ControlProfile.Type, profileId: String): List<Pair<String, String>> = if (type == GP) listOf(
        CONSOLE to str(R.string.console_pad_outline_look),
        GAMEPAD to str(R.string.gamepad_sticks_d_pad_all_buttons),
        SHOOTER to str(R.string.shooter_two_fire_buttons),
        MINIMAL to str(R.string.minimal_stick_camera_six_buttons),
    ) else listOf(
        if (GameProfiles.hasOwnKeyboardLayout(profileId)) KBM_CP2077 to "Cyberpunk 2077" else KBM to str(R.string.keyboard_and_mouse_wasd_common_keys),
        SHOOTER_KBM to str(R.string.shooter_two_fire_buttons_weapons),
        RTS to str(R.string.strategy_map_zoom_number_keys),
        MINIMAL_KBM to str(R.string.minimal_wasd_mouse_four_keys),
    )

    fun build(template: String, type: ControlProfile.Type): List<ControlElement> = when (template) {
        GAMEPAD -> gamepad()
        CONSOLE -> console()
        KBM -> kbm()
        KBM_CP2077 -> kbmCp2077()
        SHOOTER -> shooter()
        SHOOTER_KBM, FPS -> shooterKbm()
        MINIMAL -> minimal()
        MINIMAL_KBM -> minimalKbm()
        RTS -> rts()
        else -> if (type == GP && template != EMPTY) gamepad() else listOf(keyboardButton(type), gear(type))
    }

    // ---- service buttons: small, at the top edge, out of the picture's way ----

    private fun service(id: String, bind: ControlElement.Bind, dx: Float, dy: Float): ControlElement =
        ControlElement(id, B, bind, ax = 0.5f, ay = 0f, dx = dx, dy = dy, hw = 3.4f, hh = 3.4f)

    /** The gear: top centre (to the right of the row of keys in a keyboard-and-mouse layout). */
    fun gear(type: ControlProfile.Type): ControlElement =
        if (type == KM) service("gear", ControlElement.Bind.SETTINGS, 27f, 6.5f) else service("gear", ControlElement.Bind.SETTINGS, 9f, 5.5f)

    fun keyboardButton(type: ControlProfile.Type): ControlElement =
        if (type == KM) service("keyboard", ControlElement.Bind.KEYBOARD, 36f, 6.5f) else service("keyboard", ControlElement.Bind.KEYBOARD, 0f, 5.5f)

    fun hideButton(type: ControlProfile.Type): ControlElement =
        if (type == KM) service("hide", ControlElement.Bind.HIDE_CONTROLS, 45f, 6.5f) else service("hide", ControlElement.Bind.HIDE_CONTROLS, -9f, 5.5f)

    fun switchButton(): ControlElement = service("switch", ControlElement.Bind.SWITCH_LAYOUT, -18f, 5.5f)

    /** Touch / mouse: what a finger does while the game's cursor is free (LiveSettings.pointerMouse). */
    fun pointerButton(): ControlElement = service("pointer", ControlElement.Bind.POINTER_MODE, 54f, 6.5f)

    private fun services(type: ControlProfile.Type): List<ControlElement> = listOf(hideButton(type), keyboardButton(type), gear(type))

    // ---- pieces ----

    fun pad(id: String, code: Int, ax: Float, ay: Float, dx: Float, dy: Float, hw: Float, hh: Float = hw,
            shape: ControlElement.Shape = ControlElement.Shape.CIRCLE, color: Int = ControlColors.NEUTRAL,
            label: String = PadButtons.name(code), press: ControlElement.Press = ControlElement.Press.HOLD): ControlElement =
        ControlElement(id, B, ControlElement.Bind.PAD_BUTTON, intArrayOf(code), ax, ay, dx, dy, hw, hh, label,
            if (label != PadButtons.name(code)) PadButtons.name(code) else "", shape, color, press)

    fun key(id: String, code: Int, label: String, ax: Float, ay: Float, dx: Float, dy: Float, hw: Float, hh: Float = hw,
            shape: ControlElement.Shape = ControlElement.Shape.CIRCLE, color: Int = ControlColors.NEUTRAL,
            press: ControlElement.Press = ControlElement.Press.HOLD): ControlElement =
        ControlElement(id, B, ControlElement.Bind.KEY, intArrayOf(code), ax, ay, dx, dy, hw, hh, label, MacKeys.name(code),
            shape, color, press)

    fun mouse(id: String, button: Int, label: String, ax: Float, ay: Float, dx: Float, dy: Float, hw: Float,
              color: Int = ControlColors.NEUTRAL, press: ControlElement.Press = ControlElement.Press.HOLD): ControlElement =
        ControlElement(id, B, ControlElement.Bind.MOUSE_BUTTON, intArrayOf(button), ax, ay, dx, dy, hw, hw, label,
            mouseButtonName(button), ControlElement.Shape.CIRCLE, color, press)

    /** What a control is called when the player gave it no name of their own: the key, the button, the stick. */
    fun autoLabel(bind: ControlElement.Bind, codes: IntArray): String = when (bind) {
        ControlElement.Bind.KEY -> MacKeys.name(codes.firstOrNull() ?: -1)
        ControlElement.Bind.MOUSE_BUTTON -> mouseButtonName(codes.firstOrNull() ?: 0)
        ControlElement.Bind.WHEEL_UP -> str(R.string.wheel)
        ControlElement.Bind.WHEEL_DOWN -> str(R.string.wheel_2)
        ControlElement.Bind.PAD_BUTTON -> PadButtons.name(codes.firstOrNull() ?: -1)
        ControlElement.Bind.RIGHT_CLICK_NEXT -> str(R.string.right_click)
        ControlElement.Bind.KEYS_STICK -> when {
            codes.contentEquals(intArrayOf(MacKeys.W, MacKeys.S, MacKeys.A, MacKeys.D)) -> "WASD"
            codes.contentEquals(intArrayOf(MacKeys.UP, MacKeys.DOWN, MacKeys.LEFT, MacKeys.RIGHT)) -> "↑↓←→"
            else -> codes.take(4).joinToString(" ") { MacKeys.name(it) }
        }
        ControlElement.Bind.MOUSE_STICK -> str(R.string.mouse)
        ControlElement.Bind.PAD_DPAD -> ""
        ControlElement.Bind.PAD_STICK_LEFT -> "L"
        ControlElement.Bind.PAD_STICK_RIGHT -> "R"
        ControlElement.Bind.LAYER -> str(R.string.shift)
        ControlElement.Bind.MACRO -> str(R.string.macro)
        ControlElement.Bind.RADIAL -> str(R.string.wheel_3)
        ControlElement.Bind.SETTINGS, ControlElement.Bind.KEYBOARD, ControlElement.Bind.HIDE_CONTROLS,
        ControlElement.Bind.SWITCH_LAYOUT, ControlElement.Bind.POINTER_MODE -> ""
    }

    fun mouseButtonName(button: Int): String = when (button) {
        0 -> str(R.string.lmb)
        1 -> str(R.string.rmb)
        else -> str(R.string.mmb)
    }

    /** A d-pad: one cross that presses the controller's d-pad ([ControlElement.Bind.PAD_DPAD]) or four keys. */
    fun dpad(id: String, bind: ControlElement.Bind, codes: IntArray): ControlElement =
        ControlElement(id, ControlElement.Kind.DPAD, bind, codes, hw = 10f, hh = 10f)

    fun wasdStick(id: String = "move"): ControlElement = ControlElement(id, S, ControlElement.Bind.KEYS_STICK,
        intArrayOf(MacKeys.W, MacKeys.S, MacKeys.A, MacKeys.D), 0f, 1f, 22f, -30f, 14f, 14f, "WASD")

    fun arrowsStick(id: String): ControlElement = ControlElement(id, S, ControlElement.Bind.KEYS_STICK,
        intArrayOf(MacKeys.UP, MacKeys.DOWN, MacKeys.LEFT, MacKeys.RIGHT), 0f, 1f, 22f, -30f, 14f, 14f, "↑↓←→")

    fun mouseStick(id: String): ControlElement = ControlElement(id, S, ControlElement.Bind.MOUSE_STICK, ax = 1f, ay = 1f,
        dx = -30f, dy = -30f, hw = 13f, hh = 13f, label = str(R.string.mouse))

    /**
     * A stick whose centre is where the thumb lands in the lower left of the screen. An area, like the camera: in menus, where
     * a finger is the cursor, it would take the touches, so areas alone keep to gameplay; buttons are always there.
     */
    fun floatingStick(id: String, bind: ControlElement.Bind, codes: IntArray, label: String, edge: ControlAction?): ControlElement =
        ControlElement(id, S, bind, codes, 0f, 1f, 36f, -34f, 36f, 34f, label, mode = GAME).apply {
            floating = true
            dead = 8
            this.edge = edge
        }

    /** The touch camera: swipes inside it turn the camera (the mouse, or a stick of the controller). */
    fun touchpad(id: String, bind: ControlElement.Bind): ControlElement =
        ControlElement(id, ControlElement.Kind.TOUCHPAD, bind, ax = 1f, ay = 0.5f, dx = -52f, dy = 2f, hw = 52f, hh = 40f,
            label = str(R.string.camera), shape = ROUNDED, mode = GAME)

    /** A radial menu of keys: hold, slide to a sector, let go. */
    fun radial(id: String, label: String, keys: List<Int>): ControlElement =
        ControlElement(id, ControlElement.Kind.WHEEL, ControlElement.Bind.RADIAL, hw = 5.5f, hh = 5.5f, label = label).apply {
            for (k in keys) steps += ControlAction.key(k)
        }

    private fun rightClickNext(): ControlElement = ControlElement("rmb", B, ControlElement.Bind.RIGHT_CLICK_NEXT, ax = 1f, ay = 0f,
        dx = -10f, dy = 17f, hw = 6.5f, hh = 3.6f, label = str(R.string.right_click), shape = PILL,
        mode = ControlElement.Mode.MENU)

    // ---- layouts ----

    /** An Xbox-layout controller: left stick and d-pad, face buttons and right stick, shoulders above. */
    private fun gamepad(): List<ControlElement> = listOf(
        ControlElement("lstick", S, ControlElement.Bind.PAD_STICK_LEFT, ax = 0f, ay = 1f, dx = 24f, dy = -33f, hw = 14f, hh = 14f),
        ControlElement("rstick", S, ControlElement.Bind.PAD_STICK_RIGHT, ax = 1f, ay = 1f, dx = -59f, dy = -18f, hw = 12.5f, hh = 12.5f),
        dpad("dpad", ControlElement.Bind.PAD_DPAD, intArrayOf()).apply { ax = 0f; ay = 1f; dx = 53f; dy = -15f },
        pad("y", PadButtons.Y, 1f, 1f, -24f, -46.5f, 5.6f),
        pad("a", PadButtons.A, 1f, 1f, -24f, -25.5f, 5.6f),
        pad("x", PadButtons.X, 1f, 1f, -34.5f, -36f, 5.6f),
        pad("b", PadButtons.B, 1f, 1f, -13.5f, -36f, 5.6f),
        pad("l3", PadButtons.L3, 0f, 1f, 44f, -51f, 4f),
        pad("r3", PadButtons.R3, 1f, 1f, -59f, -39f, 4f),
        pad("lt", PadButtons.LT, 0f, 0f, 11f, 38f, 7.2f, 4.4f, ROUNDED),
        pad("lb", PadButtons.LB, 0f, 0f, 28f, 38f, 7.2f, 4.4f, ROUNDED),
        pad("rb", PadButtons.RB, 1f, 0f, -28f, 38f, 7.2f, 4.4f, ROUNDED),
        pad("rt", PadButtons.RT, 1f, 0f, -11f, 38f, 7.2f, 4.4f, ROUNDED),
        pad("options", PadButtons.OPTIONS, 0.5f, 1f, -9f, -5.5f, 4.8f, 3.2f, PILL),
        pad("menu", PadButtons.MENU, 0.5f, 1f, 7f, -5.5f, 4.8f, 3.2f, PILL),
    ) + services(GP)

    /**
     * The game's own pad layout as the owner's screenshot of it shows (2026-12-23, RE8 on iPhone, 2796 x 1290 px), measured in
     * pixels and turned into units (1 unit = 12.9 px there). Every control hangs on the edge it is nearest to, so a screen of
     * another shape keeps the distances to its edges.
     * shortcut: the L3 / R3 pair hangs on the right edge 80 units in, so a screen narrower than about 1.55 : 1 would put it on the
     * view button's side of the d-pad; give them their own anchors then.
     */
    private fun console(): List<ControlElement> {
        fun ControlElement.look(): ControlElement = apply { console = true }
        fun icon(id: String, code: Int, ax: Float, ay: Float, dx: Float, dy: Float): ControlElement =
            pad(id, code, ax, ay, dx, dy, 5.43f, label = "").apply { sub = ""; console = true }
        return listOf(
            ControlElement("lstick", S, ControlElement.Bind.PAD_STICK_LEFT, ax = 0f, ay = 0f, dx = 27.1f, dy = 51.2f, hw = 18.8f, hh = 18.8f,
                label = "L").apply { edge = ControlAction.pad(PadButtons.L3); console = true },
            ControlElement("rstick", S, ControlElement.Bind.PAD_STICK_RIGHT, ax = 1f, ay = 1f, dx = -56.3f, dy = -14.8f, hw = 12.4f, hh = 12.4f,
                label = "R").look(),
            dpad("dpad", ControlElement.Bind.PAD_DPAD, intArrayOf()).apply { ax = 0f; ay = 1f; dx = 47.3f; dy = -18.5f; hw = 11.8f; hh = 11.8f; console = true },
            pad("y", PadButtons.Y, 1f, 1f, -21.6f, -33.3f, 5.43f).look(),
            pad("a", PadButtons.A, 1f, 1f, -21.6f, -15.7f, 5.43f).look(),
            pad("x", PadButtons.X, 1f, 1f, -32.3f, -24.4f, 5.43f).look(),
            pad("b", PadButtons.B, 1f, 1f, -10.9f, -24.4f, 5.43f).look(),
            icon("l3", PadButtons.L3, 1f, 1f, -80.3f, -20.9f),
            icon("r3", PadButtons.R3, 1f, 1f, -80.3f, -8.5f),
            pad("lt", PadButtons.LT, 1f, 0f, -35.7f, 31.4f, 8.95f, 8.95f, ControlElement.Shape.TRIGGER).look(),
            pad("rt", PadButtons.RT, 1f, 0f, -15.1f, 31.4f, 8.95f, 8.95f, ControlElement.Shape.TRIGGER).look(),
            pad("lb", PadButtons.LB, 1f, 0f, -37.3f, 49.8f, 7f, 5f, ROUNDED).look(),
            pad("rb", PadButtons.RB, 1f, 0f, -13.3f, 49.8f, 7f, 5f, ROUNDED).look(),
            icon("options", PadButtons.OPTIONS, 0f, 0f, 64.1f, 43.6f),
            icon("menu", PadButtons.MENU, 1f, 0f, -61.9f, 43.6f),
        ) + services(GP)
    }

    /** The second fire button of the shooters: the left forefinger shoots while the right thumb looks. */
    private fun ControlElement.secondFire(): ControlElement = apply { id = "fire2"; ax = 0f; ay = 0f; dx = 14f; dy = 42f; hw = 7.5f; hh = 7.5f }

    /**
     * A shooter on the controller: the left thumb moves (a floating stick; pushed to the edge it holds L3 to run), the
     * right thumb looks by swiping anywhere on the right, and the fire button keeps turning the camera while it is
     * held, so shooting and aiming take one thumb; a second one is under the left forefinger.
     */
    private fun shooter(): List<ControlElement> = listOf(
        floatingStick("move", ControlElement.Bind.PAD_STICK_LEFT, intArrayOf(), "", ControlAction.pad(PadButtons.L3)),
        touchpad("look", ControlElement.Bind.PAD_STICK_RIGHT),
        pad("fire", PadButtons.RT, 1f, 1f, -21f, -27f, 9f, color = ControlColors.ACCENT, label = str(R.string.fire)).apply { aim = true },
        pad("fire2", PadButtons.RT, 0f, 0f, 0f, 0f, 1f, color = ControlColors.ACCENT, label = str(R.string.fire)).secondFire(),
        pad("aim", PadButtons.LT, 1f, 1f, -42f, -14f, 6.5f, label = str(R.string.aim), press = TOGGLE).apply { gyro = true },
        pad("jump", PadButtons.A, 1f, 1f, -9f, -47f, 5.6f),
        pad("crouch", PadButtons.B, 1f, 1f, -27f, -47f, 5.2f),
        pad("reload", PadButtons.X, 1f, 1f, -44f, -33f, 5.2f),
        pad("swap", PadButtons.Y, 1f, 1f, -60f, -12f, 5.2f),
        pad("melee", PadButtons.R3, 1f, 1f, -9f, -65f, 4.4f),
        pad("lb", PadButtons.LB, 0f, 0f, 12f, 22f, 7.2f, 4.4f, ROUNDED),
        pad("rb", PadButtons.RB, 1f, 0f, -12f, 22f, 7.2f, 4.4f, ROUNDED),
        dpad("dpad", ControlElement.Bind.PAD_DPAD, intArrayOf()).apply { ax = 0.5f; ay = 1f; dx = -10f; dy = -11f; hw = 8f; hh = 8f },
        pad("options", PadButtons.OPTIONS, 0.5f, 0f, -19f, 5.5f, 4.8f, 3.2f, PILL),
        pad("menu", PadButtons.MENU, 0.5f, 0f, 19f, 5.5f, 4.8f, 3.2f, PILL),
    ) + services(GP)

    /** The least that plays a third-person game on the controller: a stick that stays in its place, few and large buttons. */
    private fun minimal(): List<ControlElement> = listOf(
        ControlElement("move", S, ControlElement.Bind.PAD_STICK_LEFT, ax = 0f, ay = 1f, dx = 25f, dy = -31f, hw = 16f, hh = 16f),
        touchpad("look", ControlElement.Bind.PAD_STICK_RIGHT),
        pad("a", PadButtons.A, 1f, 1f, -17f, -20f, 8.5f, color = ControlColors.ACCENT),
        pad("b", PadButtons.B, 1f, 1f, -10f, -41f, 6.5f),
        pad("x", PadButtons.X, 1f, 1f, -38f, -13f, 6.5f),
        pad("y", PadButtons.Y, 1f, 1f, -31f, -35f, 6.5f),
        pad("rt", PadButtons.RT, 1f, 0f, -13f, 34f, 9f, 5.4f, ROUNDED),
        pad("lt", PadButtons.LT, 0f, 0f, 13f, 34f, 9f, 5.4f, ROUNDED),
        pad("menu", PadButtons.MENU, 0.5f, 1f, 0f, -5.5f, 4.8f, 3.2f, PILL),
    ) + services(GP)

    /**
     * Keyboard and mouse for any game: the stick is WASD, a swipe on the free part of the screen moves the mouse (look),
     * the usual first- and third-person keys around the right thumb; in menus a finger is the cursor.
     */
    private fun kbm(): List<ControlElement> = listOf(
        wasdStick(),
        key("shift", MacKeys.SHIFT, str(R.string.run), 0f, 1f, 44f, -51f, 5.4f, press = TOGGLE),
        mouse("lmb", 0, str(R.string.attack), 1f, 1f, -20f, -24f, 9.5f, ControlColors.ACCENT),
        mouse("rmbtn", 1, str(R.string.aim), 1f, 1f, -42f, -14f, 6.8f, press = TOGGLE),
        key("space", MacKeys.SPACE, str(R.string.jump), 1f, 1f, -10f, -46f, 5.8f),
        key("ctrl", MacKeys.CONTROL, str(R.string.crouch), 1f, 1f, -30f, -44f, 5.8f),
        key("e", MacKeys.E, str(R.string.use), 1f, 1f, -50f, -32f, 5.4f),
        key("r", MacKeys.R, "R", 1f, 1f, -66f, -12f, 5.4f),
        key("q", MacKeys.Q, "Q", 0.5f, 1f, -22f, -6f, 6f, 3.6f, PILL),
        key("f", MacKeys.F, "F", 0.5f, 1f, -8f, -6f, 6f, 3.6f, PILL),
        key("tab", MacKeys.TAB, "Tab", 0.5f, 0f, -18f, 6.5f, 6f, 3.6f, PILL),
        key("m", MacKeys.M, "M", 0.5f, 0f, -3f, 6.5f, 6f, 3.6f, PILL),
        key("i", MacKeys.I, "I", 0.5f, 0f, 12f, 6.5f, 6f, 3.6f, PILL),
        key("esc", MacKeys.ESCAPE, "Esc", 1f, 0f, -10f, 6.5f, 6f, 3.6f, PILL),
        rightClickNext(),
    ) + services(KM)

    /**
     * A strategy game (Civilization VI, RTS): the finger is the cursor (a tap clicks) or steers a mouse pointer (the button
     * under Esc switches), the arrows pan the map, the wheel zooms, and the keys such games use most sit along the edges:
     * number keys and Tab at the top, Shift / Ctrl / Space / Enter / Backspace at the bottom.
     */
    private fun rts(): List<ControlElement> = listOf(
        arrowsStick("pan").apply { label = str(R.string.map) },
        // The right hand is a mouse: its two buttons side by side, the wheel above them.
        mouse("lmb", 0, str(R.string.lmb), 1f, 1f, -32f, -17f, 9.4f, ControlColors.ACCENT).apply { shape = ROUNDED; hh = 11f },
        mouse("rmbtn", 1, str(R.string.rmb), 1f, 1f, -11.5f, -17f, 9.4f).apply { shape = ROUNDED; hh = 11f },
        ControlElement("wheel_down", B, ControlElement.Bind.WHEEL_DOWN, ax = 1f, ay = 1f, dx = -32f, dy = -34.5f, hw = 9.4f,
            hh = 4.8f, label = str(R.string.zoom_2), shape = ROUNDED),
        ControlElement("wheel_up", B, ControlElement.Bind.WHEEL_UP, ax = 1f, ay = 1f, dx = -11.5f, dy = -34.5f, hw = 9.4f,
            hh = 4.8f, label = str(R.string.zoom), shape = ROUNDED),
        key("k1", MacKeys.K1, "1", 0.5f, 0f, -63f, 6.5f, 6f, 3.6f, PILL),
        key("k2", MacKeys.K2, "2", 0.5f, 0f, -49f, 6.5f, 6f, 3.6f, PILL),
        key("k3", MacKeys.K3, "3", 0.5f, 0f, -35f, 6.5f, 6f, 3.6f, PILL),
        key("k4", MacKeys.K4, "4", 0.5f, 0f, -21f, 6.5f, 6f, 3.6f, PILL),
        key("k5", MacKeys.K5, "5", 0.5f, 0f, -7f, 6.5f, 6f, 3.6f, PILL),
        key("tab", MacKeys.TAB, "Tab", 0.5f, 0f, 9f, 6.5f, 6f, 3.6f, PILL),
        key("shift", MacKeys.SHIFT, "Shift", 0.5f, 1f, -35f, -6f, 6f, 3.6f, PILL),
        key("ctrl", MacKeys.CONTROL, "Ctrl", 0.5f, 1f, -21f, -6f, 6f, 3.6f, PILL),
        key("space", MacKeys.SPACE, "Space", 0.5f, 1f, -7f, -6f, 6f, 3.6f, PILL),
        key("enter", MacKeys.ENTER, "Enter", 0.5f, 1f, 7f, -6f, 6f, 3.6f, PILL, color = ControlColors.ACCENT),
        key("backspace", MacKeys.BACKSPACE, "⌫", 0.5f, 1f, 21f, -6f, 6f, 3.6f, PILL),
        key("esc", MacKeys.ESCAPE, "Esc", 1f, 0f, -10f, 6.5f, 6f, 3.6f, PILL),
        pointerButton().apply { ax = 1f; dx = -10f; dy = 16f },
    ) + services(KM)

    /**
     * A shooter on keyboard and mouse: WASD on a floating stick that holds Shift at its edge, the camera on the right
     * half, a fire button that aims while it is held and a second one on the left, a tap-on aim button (the gyroscope works
     * with it when that is switched on), and the weapons 1-4 in a row at the bottom.
     */
    private fun shooterKbm(): List<ControlElement> = listOf(
        floatingStick("move", ControlElement.Bind.KEYS_STICK, intArrayOf(MacKeys.W, MacKeys.S, MacKeys.A, MacKeys.D), "WASD",
            ControlAction.key(MacKeys.SHIFT)),
        touchpad("look", ControlElement.Bind.MOUSE_STICK),
        mouse("fire", 0, str(R.string.fire), 1f, 1f, -21f, -27f, 9f, ControlColors.ACCENT).apply { aim = true },
        mouse("fire2", 0, str(R.string.fire), 0f, 0f, 0f, 0f, 1f, ControlColors.ACCENT).secondFire(),
        mouse("aim", 1, str(R.string.aim), 1f, 1f, -42f, -14f, 6.5f, press = TOGGLE).apply { gyro = true },
        key("jump", MacKeys.SPACE, str(R.string.jump), 1f, 1f, -9f, -47f, 5.6f),
        key("crouch", MacKeys.CONTROL, str(R.string.crouch), 1f, 1f, -27f, -47f, 5.2f, press = TOGGLE),
        key("reload", MacKeys.R, str(R.string.reload), 1f, 1f, -44f, -33f, 5.2f),
        key("use", MacKeys.E, str(R.string.use), 1f, 1f, -60f, -12f, 5.2f),
        key("grenade", MacKeys.G, str(R.string.grenade), 1f, 1f, -9f, -65f, 4.8f),
        key("k1", MacKeys.K1, "1", 0.5f, 1f, -22f, -6f, 3.8f, shape = ROUNDED),
        key("k2", MacKeys.K2, "2", 0.5f, 1f, -13.5f, -6f, 3.8f, shape = ROUNDED),
        key("k3", MacKeys.K3, "3", 0.5f, 1f, -5f, -6f, 3.8f, shape = ROUNDED),
        key("k4", MacKeys.K4, "4", 0.5f, 1f, 3.5f, -6f, 3.8f, shape = ROUNDED),
        key("tab", MacKeys.TAB, "Tab", 0.5f, 0f, -30f, 6.5f, 6f, 3.6f, PILL),
        key("m", MacKeys.M, "M", 0.5f, 0f, -16f, 6.5f, 6f, 3.6f, PILL),
        key("q", MacKeys.Q, "Q", 0.5f, 0f, -2f, 6.5f, 6f, 3.6f, PILL),
        key("f", MacKeys.F, "F", 0.5f, 0f, 12f, 6.5f, 6f, 3.6f, PILL),
        key("esc", MacKeys.ESCAPE, "Esc", 1f, 0f, -10f, 6.5f, 6f, 3.6f, PILL),
        rightClickNext(),
    ) + services(KM)

    /** A stick, two mouse buttons and two keys, all of them large. A swipe on the free part of the screen looks around. */
    private fun minimalKbm(): List<ControlElement> = listOf(
        wasdStick().apply { dx = 25f; dy = -31f; hw = 16f; hh = 16f },
        mouse("lmb", 0, str(R.string.lmb), 1f, 1f, -17f, -20f, 8.5f, ControlColors.ACCENT).apply { aim = true },
        mouse("rmbtn", 1, str(R.string.rmb), 1f, 1f, -38f, -13f, 6.5f),
        key("space", MacKeys.SPACE, str(R.string.jump), 1f, 1f, -10f, -41f, 6.5f),
        key("e", MacKeys.E, str(R.string.use), 1f, 1f, -31f, -35f, 6.5f),
        key("esc", MacKeys.ESCAPE, "Esc", 1f, 0f, -10f, 6.5f, 6f, 3.6f, PILL),
        rightClickNext(),
    ) + services(KM)

    /** Cyberpunk 2077's keys (its default keyboard bindings), the layout of the earlier touch scheme. */
    private fun kbmCp2077(): List<ControlElement> = listOf(
        wasdStick(),
        key("sprint", MacKeys.SHIFT, str(R.string.sprint), 0f, 1f, 44f, -51f, 5.4f, press = TOGGLE),
        mouse("fire", 0, str(R.string.fire), 1f, 1f, -20f, -24f, 9.5f, ControlColors.ACCENT),
        mouse("aim", 1, str(R.string.aim), 1f, 1f, -42f, -14f, 6.8f, press = TOGGLE),
        key("jump", MacKeys.SPACE, str(R.string.jump), 1f, 1f, -10f, -46f, 5.8f),
        key("crouch", MacKeys.C, str(R.string.crouch), 1f, 1f, -30f, -44f, 5.8f),
        key("reload", MacKeys.R, str(R.string.reload), 1f, 1f, -50f, -32f, 5.4f),
        key("use", MacKeys.F, str(R.string.action), 1f, 1f, -66f, -12f, 7.5f, 4.4f, PILL),
        key("scan", MacKeys.TAB, str(R.string.scanner), 0.5f, 1f, -22f, -6f, 6f, 3.6f, PILL),
        ControlElement("weapon", B, ControlElement.Bind.WHEEL_DOWN, ax = 0.5f, ay = 1f, dx = -8f, dy = -6f, hw = 6f, hh = 3.6f,
            label = str(R.string.weapon), sub = str(R.string.wheel_3), shape = PILL),
        key("heal", MacKeys.X, str(R.string.heal), 0.5f, 1f, -22f, -15f, 6f, 3.6f, PILL),
        key("gadget", MacKeys.Q, str(R.string.grenade), 0.5f, 1f, -8f, -15f, 6f, 3.6f, PILL),
        key("map", MacKeys.M, str(R.string.map), 0.5f, 0f, -33f, 6.5f, 6f, 3.6f, PILL),
        key("inv", MacKeys.I, str(R.string.items), 0.5f, 0f, -18f, 6.5f, 6f, 3.6f, PILL),
        key("phone", MacKeys.T, str(R.string.phone), 0.5f, 0f, -3f, 6.5f, 6f, 3.6f, PILL),
        key("car", MacKeys.V, str(R.string.car), 0.5f, 0f, 12f, 6.5f, 6f, 3.6f, PILL),
        key("esc", MacKeys.ESCAPE, str(R.string.menu), 1f, 0f, -10f, 6.5f, 6f, 3.6f, PILL),
        rightClickNext(),
    ) + services(KM)
}
