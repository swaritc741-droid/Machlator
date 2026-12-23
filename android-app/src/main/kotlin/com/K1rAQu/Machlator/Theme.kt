package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.content.pm.ActivityInfo
import android.content.res.Configuration
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.Typeface
import java.util.WeakHashMap

/** The colours of one look: a base (dark, black, light) with one accent. */
class Palette(
    val light: Boolean,
    val bg: Int,
    val surface: Int,
    val surfaceHi: Int,
    val line: Int,
    val text: Int,
    val muted: Int,
    val dim: Int,
    val ok: Int,
    val warn: Int,
    val danger: Int,
    val accent: Int,
) {
    /** Selected rows, pressed tonal buttons: a little of the accent in the card's colour. */
    val accentSoft: Int = Ui.mix(accent, surface, if (light) 0.16f else 0.22f)
    val onAccent: Int = Ui.onColor(accent)
    val dangerSoft: Int = Ui.alpha(danger, 0x26)

    companion object {
        fun dark(accent: Int) = Palette(false, 0xFF101216.toInt(), 0xFF191C22.toInt(), 0xFF242830.toInt(), 0xFF2D323C.toInt(),
            0xFFF3F5F8.toInt(), 0xFFA7AFBD.toInt(), 0xFF7F8796.toInt(), 0xFF4FD59A.toInt(), 0xFFFFBE5C.toInt(), 0xFFFF7482.toInt(), accent)

        /** For OLED screens: the window is black, the cards barely lighter. */
        fun black(accent: Int) = Palette(false, 0xFF000000.toInt(), 0xFF101114.toInt(), 0xFF1C1E23.toInt(), 0xFF26292F.toInt(),
            0xFFF3F5F8.toInt(), 0xFFA7AFBD.toInt(), 0xFF7F8796.toInt(), 0xFF4FD59A.toInt(), 0xFFFFBE5C.toInt(), 0xFFFF7482.toInt(), accent)

        fun light(accent: Int) = Palette(true, 0xFFF3F4F7.toInt(), 0xFFFFFFFF.toInt(), 0xFFE7E9EE.toInt(), 0xFFDADDE4.toInt(),
            0xFF14161B.toInt(), 0xFF565E6C.toInt(), 0xFF6F7785.toInt(), 0xFF0B7A4B.toInt(), 0xFF8D5A00.toInt(), 0xFFC22338.toInt(), accent)
    }
}

/**
 * The launcher's look, built in code (the APK has no compiled layouts). The colours follow the player's choice
 * ([LauncherTheme]): each screen sets them before it makes its views, and is made again when the choice changes.
 *
 * Surfaces step up in lightness (background -> card -> control) instead of shadows. One accent colour marks what can be
 * acted on or is selected; green / amber / red are kept for state (fine, attention, cannot work) and are never used as
 * decoration. Text is the system sans in three weights, sentence case; the monospaced face is for logs, paths and
 * values that are compared digit by digit.
 */
object Ui {
    /** The colours in use. */
    @Volatile
    var palette: Palette = Palette.dark(Accent.VIOLET.dark)

    /**
     * Always a dark look, whatever the launcher's is: the pictures shown over or on the way into a game (the start, the
     * splash). They go over into the game's own black screen.
     */
    @Volatile
    var night: Palette = palette

    val BG: Int get() = palette.bg                  // the window
    val BG_DEEP: Int get() = palette.bg             // wells on a card (log view, text fields)
    val SURFACE: Int get() = palette.surface        // cards
    val SURFACE_HI: Int get() = palette.surfaceHi   // controls on a card: tonal buttons, unselected segments
    val LINE: Int get() = palette.line              // hairlines and outlines
    val TEXT: Int get() = palette.text
    val MUTED: Int get() = palette.muted            // secondary text
    val DIM: Int get() = palette.dim                // hints, disabled

    val ACCENT: Int get() = palette.accent          // actions, selection
    val ACCENT_SOFT: Int get() = palette.accentSoft // selected rows, pressed tonal buttons
    val ACCENT2: Int get() = palette.accent         // links and second groups: the same accent since the themes
    val ON_ACCENT: Int get() = palette.onAccent     // text and icons on a fill of ACCENT
    val OK: Int get() = palette.ok
    val WARN: Int get() = palette.warn
    val DANGER: Int get() = palette.danger
    val DANGER_SOFT: Int get() = palette.dangerSoft

    val REGULAR: Typeface = Typeface.create("sans-serif", Typeface.NORMAL)
    val MEDIUM: Typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
    val BOLD: Typeface = Typeface.create("sans-serif", Typeface.BOLD)
    val MONO: Typeface = Typeface.create("monospace", Typeface.NORMAL)

    /** Text colour that reads on a fill of [color]: white on deep fills, near-black on light ones. */
    fun onColor(color: Int): Int {
        val r = (color shr 16) and 0xFF
        val g = (color shr 8) and 0xFF
        val b = color and 0xFF
        val luma = (r * 299 + g * 587 + b * 114) / 1000
        return if (luma > 140) 0xFF101116.toInt() else 0xFFFFFFFF.toInt()
    }

    /** [color] with another opacity (0..255). */
    fun alpha(color: Int, a: Int): Int = (color and 0x00FFFFFF) or (a shl 24)

    /** [share] of [a] in [b], opaque. */
    fun mix(a: Int, b: Int, share: Float): Int {
        fun ch(shift: Int): Int {
            val x = (a shr shift) and 0xFF
            val y = (b shr shift) and 0xFF
            return (y + (x - y) * share + 0.5f).toInt().coerceIn(0, 255) shl shift
        }
        return 0xFF000000.toInt() or ch(16) or ch(8) or ch(0)
    }
}

/** The accents to choose from: [dark] on the dark looks, [light] on the light one. PHONE takes Android's own colours. */
enum class Accent(val id: String, val dark: Int, val light: Int, val label: Int, val darkStyle: Int, val lightStyle: Int) {
    VIOLET("violet", 0xFF9A8CFF.toInt(), 0xFF5A48D8.toInt(), R.string.accent_violet, R.style.Accent_violet, R.style.AccentLight_violet),
    BLUE("blue", 0xFF5CB0FF.toInt(), 0xFF1766C0.toInt(), R.string.accent_blue, R.style.Accent_blue, R.style.AccentLight_blue),
    TEAL("teal", 0xFF45D3C2.toInt(), 0xFF0B756A.toInt(), R.string.accent_teal, R.style.Accent_teal, R.style.AccentLight_teal),
    GREEN("green", 0xFF74D98F.toInt(), 0xFF1F7A3D.toInt(), R.string.accent_green, R.style.Accent_green, R.style.AccentLight_green),
    AMBER("amber", 0xFFFFC05A.toInt(), 0xFF8A5600.toInt(), R.string.accent_amber, R.style.Accent_amber, R.style.AccentLight_amber),
    CORAL("coral", 0xFFFF8A78.toInt(), 0xFFB83A26.toInt(), R.string.accent_coral, R.style.Accent_coral, R.style.AccentLight_coral),
    MONO("mono", 0xFFECEEF2.toInt(), 0xFF1B1D22.toInt(), R.string.accent_mono, R.style.Accent_mono, R.style.AccentLight_mono),
    PHONE("phone", 0, 0, R.string.accent_phone, R.style.Accent_phone, R.style.AccentLight_phone);

    fun color(ctx: Context, onLight: Boolean): Int = when {
        this != PHONE -> if (onLight) light else dark
        onLight -> ctx.getColor(android.R.color.system_accent1_600)
        else -> ctx.getColor(android.R.color.system_accent1_200)
    }
}

/** What the player chose under Settings, Appearance, and how a screen takes it on. */
object LauncherTheme {
    const val DARK = "dark"
    const val BLACK = "black"
    const val LIGHT = "light"
    const val SYSTEM = "system"
    val BASES = listOf(DARK to R.string.theme_dark, BLACK to R.string.theme_black, LIGHT to R.string.theme_light, SYSTEM to R.string.theme_system)

    const val ROTATE_AUTO = 0
    const val ROTATE_PORTRAIT = 1
    const val ROTATE_LANDSCAPE = 2

    private const val KEY_BASE = "theme_base"
    private const val KEY_ACCENT = "theme_accent"
    private const val KEY_GAME_COLOR = "theme_game_color"
    private const val KEY_SMALL_COVERS = "small_covers"
    private const val KEY_ROTATION = "launcher_rotation"
    private const val KEY_NAV_FIXED = "nav_fixed"

    private fun prefs(ctx: Context) = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)

    fun base(ctx: Context): String = prefs(ctx).getString(KEY_BASE, DARK).takeIf { b -> BASES.any { it.first == b } } ?: DARK
    fun setBase(ctx: Context, v: String) = prefs(ctx).edit().putString(KEY_BASE, v).apply()

    fun accent(ctx: Context): Accent {
        val id = prefs(ctx).getString(KEY_ACCENT, null)
        return Accent.entries.firstOrNull { it.id == id } ?: Accent.VIOLET
    }
    fun setAccent(ctx: Context, v: Accent) = prefs(ctx).edit().putString(KEY_ACCENT, v.id).apply()

    /** A game's screen takes its accent from the game's icon. */
    fun gameColor(ctx: Context): Boolean = prefs(ctx).getBoolean(KEY_GAME_COLOR, true)
    fun setGameColor(ctx: Context, v: Boolean) = prefs(ctx).edit().putBoolean(KEY_GAME_COLOR, v).apply()

    fun smallCovers(ctx: Context): Boolean = prefs(ctx).getBoolean(KEY_SMALL_COVERS, false)
    fun setSmallCovers(ctx: Context, v: Boolean) = prefs(ctx).edit().putBoolean(KEY_SMALL_COVERS, v).apply()

    /** The bar of destinations takes the whole edge of the screen instead of floating over the pages. */
    fun navFixed(ctx: Context): Boolean = prefs(ctx).getBoolean(KEY_NAV_FIXED, false)
    fun setNavFixed(ctx: Context, v: Boolean) = prefs(ctx).edit().putBoolean(KEY_NAV_FIXED, v).apply()

    fun rotation(ctx: Context): Int = prefs(ctx).getInt(KEY_ROTATION, ROTATE_AUTO).coerceIn(ROTATE_AUTO, ROTATE_LANDSCAPE)
    fun setRotation(ctx: Context, v: Int) = prefs(ctx).edit().putInt(KEY_ROTATION, v).apply()

    fun isLight(ctx: Context): Boolean = when (base(ctx)) {
        LIGHT -> true
        SYSTEM -> (ctx.resources.configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK) != Configuration.UI_MODE_NIGHT_YES
        else -> false
    }

    private fun darkPalette(ctx: Context, accent: Int): Palette = if (base(ctx) == BLACK) Palette.black(accent) else Palette.dark(accent)

    /**
     * Sets [Ui]'s colours. [game]: the game whose screen this is (its icon gives the accent, unless switched off).
     * [overGame]: the game's own process, dark whatever the launcher is: its panel lies over a running picture.
     */
    fun load(ctx: Context, game: String? = null, overGame: Boolean = false) {
        val a = accent(ctx)
        val own = if (game != null && gameColor(ctx)) GameIcons.get(ctx, game)?.let { GameAccent.of(it) } else null
        // The picture of a start is one and the same on three screens (the library, the game's page, the game's own
        // process): always in the chosen accent, or its bar would change colour on the way.
        val night = darkPalette(ctx, a.color(ctx, false))
        Ui.night = night
        Ui.palette = when {
            !overGame && isLight(ctx) -> Palette.light(own?.second ?: a.color(ctx, true))
            own != null -> darkPalette(ctx, own.first)
            else -> night
        }
    }

    /** A launcher screen, before super.onCreate(): the colours, the system's own parts (dialogs, cursor) and the rotation. */
    fun apply(activity: Activity) {
        load(activity)
        val light = isLight(activity)
        val a = accent(activity)
        activity.setTheme(if (light) R.style.Theme_Machlator_Light else if (base(activity) == BLACK) R.style.Theme_Machlator_Black else R.style.Theme_Machlator)
        activity.theme.applyStyle(if (light) a.lightStyle else a.darkStyle, true)
        rotate(activity)
    }

    /** The game's own process, before its views are made: a dark look in the chosen accent, for the system's dialogs too. */
    fun applyOverGame(activity: Activity) {
        load(activity, overGame = true)
        activity.theme.applyStyle(accent(activity).darkStyle, true)
    }

    /**
     * Automatic goes by the phone's sensor alone, as the game screen's start does: with the system's own rule a phone
     * whose auto-rotate is off only offered a "rotate" button. Who wants the launcher to stay put picks a side.
     */
    fun rotate(activity: Activity) {
        val want = when (rotation(activity)) {
            ROTATE_PORTRAIT -> ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT
            ROTATE_LANDSCAPE -> ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
            else -> ActivityInfo.SCREEN_ORIENTATION_SENSOR
        }
        if (activity.requestedOrientation != want) activity.requestedOrientation = want
    }
}

/** The colour a game's icon is remembered by, made readable as an accent. */
object GameAccent {
    private const val BINS = 24
    private const val SIDE = 32
    private val seen = WeakHashMap<Bitmap, Pair<Int, Int>?>()

    /** -> (accent on dark, accent on light), or null for an icon without a colour of its own (grey, black and white). */
    @Synchronized
    fun of(icon: Bitmap): Pair<Int, Int>? {
        if (seen.containsKey(icon)) return seen[icon]
        val found = runCatching { find(icon) }.getOrNull()
        seen[icon] = found
        return found
    }

    private fun find(icon: Bitmap): Pair<Int, Int>? {
        // Halved step by step: one jump from 1024 px to 32 would look at a few pixels only.
        var bmp = icon
        while (bmp.width / 2 >= SIDE && bmp.height / 2 >= SIDE) bmp = Bitmap.createScaledBitmap(bmp, bmp.width / 2, bmp.height / 2, true)
        val px = IntArray(bmp.width * bmp.height)
        bmp.getPixels(px, 0, bmp.width, 0, 0, bmp.width, bmp.height)
        val weight = FloatArray(BINS)
        val sat = FloatArray(BINS)
        val hsv = FloatArray(3)
        var opaque = 0
        for (c in px) {
            if ((c ushr 24) < 128) continue
            opaque++
            Color.colorToHSV(c, hsv)
            if (hsv[1] < 0.25f || hsv[2] < 0.2f) continue
            val w = hsv[1] * hsv[2]
            val bin = (hsv[0] / 360f * BINS).toInt().coerceIn(0, BINS - 1)
            weight[bin] += w
            sat[bin] += w * hsv[1]
        }
        if (opaque == 0) return null
        // A hue spreads over neighbouring bins: each is judged with its two neighbours.
        fun around(i: Int, a: FloatArray) = a[i] + 0.6f * (a[(i + 1) % BINS] + a[(i + BINS - 1) % BINS])
        val best = (0 until BINS).maxByOrNull { around(it, weight) } ?: return null
        if (around(best, weight) < opaque * 0.03f) return null
        val hue = (best + 0.5f) * 360f / BINS
        val s = (around(best, sat) / around(best, weight)).coerceIn(0.45f, 0.85f)
        var l = 0.62f
        while (l < 0.9f && contrast(hsl(hue, s, l), 0xFF242830.toInt()) < 5.5f) l += 0.02f
        val onDark = hsl(hue, s, l)
        l = 0.44f
        while (l > 0.1f && contrast(hsl(hue, s, l), 0xFFE7E9EE.toInt()) < 4.6f) l -= 0.02f
        return onDark to hsl(hue, s, l)
    }

    private fun contrast(a: Int, b: Int): Float {
        val x = Color.luminance(a) + 0.05f
        val y = Color.luminance(b) + 0.05f
        return if (x > y) x / y else y / x
    }

    private fun hsl(h: Float, s: Float, l: Float): Int {
        val c = (1f - kotlin.math.abs(2f * l - 1f)) * s
        val m = l - c / 2f
        fun ch(shift: Float): Int {
            val k = ((h / 60f + shift) % 6f + 6f) % 6f
            val v = when {
                k < 1f -> k
                k < 3f -> 1f
                k < 4f -> 4f - k
                else -> 0f
            }
            return ((v * c + m) * 255f + 0.5f).toInt().coerceIn(0, 255)
        }
        return Color.rgb(ch(2f), ch(0f), ch(4f))
    }
}
