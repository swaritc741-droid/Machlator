package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.RectF
import android.view.Gravity
import android.view.InputDevice
import android.view.View
import android.widget.LinearLayout
import android.widget.TextView

/**
 * How a gamepad's buttons are called and drawn, and the player's choices about it. Android names the buttons by their
 * place (BUTTON_A is the lower one on every pad), so one place has another sign on a PlayStation or a Nintendo pad.
 */
object PadLook {
    enum class Button { CHOOSE, BACK, WEST, NORTH, MENU, SHOULDERS, TRIGGERS, SIDEWAYS, MOVE }
    enum class Style(val label: String) { XBOX("Xbox"), PLAYSTATION("PlayStation"), NINTENDO("Nintendo") }

    private const val KEY_STYLE = "pad_style"      // -1 = by the pad itself
    private const val KEY_CHOOSE = "pad_choose"    // -1 = by the style, 0 = the lower button, 1 = the right one
    private const val KEY_HINTS = "pad_hints"

    private fun prefs(ctx: Context) = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)

    /** The maker of the pad used last (USB ids: 054c Sony, 057e Nintendo). */
    private var maker = 0
    fun seen(device: InputDevice?) { if (PhysicalGamepad.isController(device)) maker = device!!.vendorId }

    private fun byPad(): Style {
        if (maker == 0) maker = PhysicalGamepad.devices().firstOrNull()?.vendorId ?: 0
        return when (maker) { 0x054c -> Style.PLAYSTATION; 0x057e -> Style.NINTENDO; else -> Style.XBOX }
    }

    fun styleChoice(ctx: Context): Int = prefs(ctx).getInt(KEY_STYLE, -1)
    fun setStyle(ctx: Context, v: Int) = prefs(ctx).edit().putInt(KEY_STYLE, v).apply()
    fun style(ctx: Context): Style = Style.entries.getOrNull(styleChoice(ctx)) ?: byPad()

    /** Whether the right one of the four buttons chooses and the lower one goes back: a Nintendo pad's own order. */
    fun eastChooses(ctx: Context): Boolean = when (prefs(ctx).getInt(KEY_CHOOSE, -1)) { 0 -> false; 1 -> true; else -> style(ctx) == Style.NINTENDO }
    fun setEastChooses(ctx: Context, on: Boolean) = prefs(ctx).edit().putInt(KEY_CHOOSE, if (on == (style(ctx) == Style.NINTENDO)) -1 else if (on) 1 else 0).apply()

    fun hints(ctx: Context): Boolean = prefs(ctx).getBoolean(KEY_HINTS, true)
    fun setHints(ctx: Context, on: Boolean) = prefs(ctx).edit().putBoolean(KEY_HINTS, on).apply()

    /** The sign on the lower (0), right (1), left (2) and upper (3) button. */
    fun sign(style: Style, place: Int): String = when (style) {
        Style.XBOX -> "ABXY"
        Style.PLAYSTATION -> "✕○□△"
        Style.NINTENDO -> "BAYX"
    }[place].toString()

    /** What is written on [b]: one sign, or two for a pair. */
    fun signs(ctx: Context, b: Button): List<String> {
        val s = style(ctx)
        val east = eastChooses(ctx)
        return when (b) {
            Button.CHOOSE -> listOf(sign(s, if (east) 1 else 0))
            Button.BACK -> listOf(sign(s, if (east) 0 else 1))
            Button.WEST -> listOf(sign(s, 2))
            Button.NORTH -> listOf(sign(s, 3))
            Button.MENU -> listOf(if (s == Style.NINTENDO) "+" else "≡")
            Button.SHOULDERS -> when (s) { Style.XBOX -> listOf("LB", "RB"); Style.PLAYSTATION -> listOf("L1", "R1"); Style.NINTENDO -> listOf("L", "R") }
            Button.TRIGGERS -> when (s) { Style.XBOX -> listOf("LT", "RT"); Style.PLAYSTATION -> listOf("L2", "R2"); Style.NINTENDO -> listOf("ZL", "ZR") }
            Button.SIDEWAYS -> listOf("◂▸")
            Button.MOVE -> listOf("✥")
        }
    }
}

/** Draws the signs of the buttons: a round one for a single button, two rounded plates for a pair. */
private class PadSigns(private val ctx: Context) {
    private val d = ctx.resources.displayMetrics.density
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG)
    private val pen = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
    }
    private val letters = Paint(Paint.ANTI_ALIAS_FLAG).apply { textAlign = Paint.Align.CENTER; typeface = Ui.BOLD }
    private val r = RectF()

    private fun wide(sign: String, high: Float): Float = if (sign.length == 1) high else high * 1.36f
    fun width(b: PadLook.Button, high: Float): Float = PadLook.signs(ctx, b).let { l -> l.sumOf { wide(it, high).toDouble() }.toFloat() + (l.size - 1) * 4 * d }

    /** [b] from ([x], [mid]) on, [high] tall. */
    fun draw(canvas: Canvas, b: PadLook.Button, x: Float, mid: Float, high: Float) {
        var at = x
        for (sign in PadLook.signs(ctx, b)) {
            val w = wide(sign, high)
            r.set(at, mid - high / 2f, at + w, mid + high / 2f)
            fill.color = Ui.SURFACE_HI
            val corner = if (sign.length == 1) high / 2f else high * 0.32f
            canvas.drawRoundRect(r, corner, corner, fill)
            sign(canvas, sign, r.centerX(), mid, high)
            at += w + 4 * d
        }
    }

    /** The shapes are drawn, not written: a typeface has them in another weight and height, or not at all. */
    private fun sign(canvas: Canvas, s: String, cx: Float, cy: Float, high: Float) {
        val k = high * 0.2f
        pen.color = Ui.TEXT
        pen.strokeWidth = high * 0.085f
        fun line(x0: Float, y0: Float, x1: Float, y1: Float) = canvas.drawLine(cx + x0 * k, cy + y0 * k, cx + x1 * k, cy + y1 * k, pen)
        when (s) {
            "✕" -> { line(-1f, -1f, 1f, 1f); line(-1f, 1f, 1f, -1f) }
            "○" -> canvas.drawCircle(cx, cy, k * 1.15f, pen)
            "□" -> canvas.drawRect(cx - k, cy - k, cx + k, cy + k, pen)
            "△" -> { line(0f, -1.25f, 1.15f, 0.75f); line(1.15f, 0.75f, -1.15f, 0.75f); line(-1.15f, 0.75f, 0f, -1.25f) }
            "≡" -> for (y in -1..1) line(-1f, y * 0.8f, 1f, y * 0.8f)
            "+" -> { line(-1.1f, 0f, 1.1f, 0f); line(0f, -1.1f, 0f, 1.1f) }
            "◂▸" -> { line(-1f, -0.9f, -1.9f, 0f); line(-1.9f, 0f, -1f, 0.9f); line(1f, -0.9f, 1.9f, 0f); line(1.9f, 0f, 1f, 0.9f) }
            // Four arrow heads: a cross would be the "+" of a Nintendo pad.
            "✥" -> for ((x, y) in listOf(1f to 0f, -1f to 0f, 0f to 1f, 0f to -1f)) {
                line(x * 1.05f - y * 0.45f, y * 1.05f - x * 0.45f, x * 1.5f, y * 1.5f)
                line(x * 1.05f + y * 0.45f, y * 1.05f + x * 0.45f, x * 1.5f, y * 1.5f)
            }
            else -> {
                letters.color = Ui.TEXT
                letters.textSize = high * if (s.length == 1) 0.56f else 0.48f
                canvas.drawText(s, cx, cy - (letters.descent() + letters.ascent()) / 2f, letters)
            }
        }
    }
}

/** The strip of hints at the foot of a screen; what has no room is left out, the least needed first. */
class PadStrip(ctx: Context) : View(ctx) {
    companion object { const val HIGH = 40 }

    private val d = resources.displayMetrics.density
    private val signs = PadSigns(ctx)
    private val words = Paint(Paint.ANTI_ALIAS_FLAG).apply { textSize = 13f * resources.displayMetrics.scaledDensity; typeface = Ui.MEDIUM }
    private val back = Paint()
    private var hints: List<Pair<PadLook.Button, String>> = emptyList()

    fun show(list: List<Pair<PadLook.Button, String>>) {
        if (list == hints) return
        hints = list
        contentDescription = list.joinToString(listComma()) { it.second }
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        back.color = Ui.BG_DEEP
        canvas.drawRect(0f, 0f, width.toFloat(), height.toFloat(), back)
        back.color = Ui.LINE
        canvas.drawRect(0f, 0f, width.toFloat(), maxOf(1f, d), back)
        val sign = 24 * d
        val gap = 18 * d
        val room = width - paddingLeft - paddingRight - 32 * d
        fun wide(h: Pair<PadLook.Button, String>) = signs.width(h.first, sign) + 7 * d + words.measureText(h.second)
        var used = -gap
        val fit = hints.takeWhile { h -> (used + gap + wide(h) <= room).also { if (it) used += gap + wide(h) } }
        var x = paddingLeft + 16 * d
        val mid = HIGH * d / 2f
        words.color = Ui.MUTED
        for (h in fit) {
            signs.draw(canvas, h.first, x, mid, sign)
            canvas.drawText(h.second, x + signs.width(h.first, sign) + 7 * d, mid - (words.descent() + words.ascent()) / 2f, words)
            x += wide(h) + gap
        }
    }
}

/** Settings, Controller: what the buttons do in the launcher and how they are called. */
class PadPage(private val activity: Activity, private val ui: UiKit, private val onChanged: () -> Unit) {
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    fun summary(): String = PhysicalGamepad.connected().distinct().joinToString(listComma()).ifEmpty { str(R.string.pad_none) }

    fun fill(col: LinearLayout) {
        val style = PadLook.style(activity)
        val chosen = PadLook.styleChoice(activity)
        val styles = PadLook.Style.entries
        col.addView(ui.rows(
            ui.choice(str(R.string.pad_labels), str(R.string.pad_labels_note), listOf(str(R.string.automatic)) + styles.map { it.label },
                chosen + 1, usual = 0) { i -> PadLook.setStyle(activity, i - 1); onChanged() }.first,
            ui.choice(str(R.string.pad_choose_button), "", listOf(PadLook.sign(style, 0), PadLook.sign(style, 1)),
                if (PadLook.eastChooses(activity)) 1 else 0, usual = if (style == PadLook.Style.NINTENDO) 1 else 0) { i -> PadLook.setEastChooses(activity, i == 1); onChanged() }.first,
            ui.toggle(str(R.string.pad_hints), str(R.string.pad_hints_note), PadLook.hints(activity)) { PadLook.setHints(activity, it) }.first,
        ), ui.panelLp())
        col.addView(ui.section(str(R.string.pad_what_buttons_do)))
        col.addView(ui.rows(
            line(PadLook.Button.MOVE, str(R.string.pad_move)),
            line(PadLook.Button.CHOOSE, str(R.string.pad_choose)),
            line(PadLook.Button.BACK, str(R.string.back)),
            line(PadLook.Button.WEST, str(R.string.play)),
            line(PadLook.Button.NORTH, str(R.string.pad_search)),
            line(PadLook.Button.MENU, str(R.string.menu)),
            line(PadLook.Button.SHOULDERS, str(R.string.pad_sections)),
            line(PadLook.Button.TRIGGERS, str(R.string.pad_triggers)),
        ), ui.panelLp())
        col.addView(ui.note(str(R.string.pad_in_games_note)))
    }

    private fun line(b: PadLook.Button, text: String): View = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        minimumHeight = dp(46)
        addView(object : View(activity) {
            private val signs = PadSigns(activity)
            override fun onDraw(canvas: Canvas) = signs.draw(canvas, b, 0f, height / 2f, dp(26).toFloat())
        }, LinearLayout.LayoutParams(dp(92), dp(30)))
        addView(TextView(activity).apply {
            this.text = text
            setTextColor(Ui.TEXT)
            textSize = 15f
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
    }
}
