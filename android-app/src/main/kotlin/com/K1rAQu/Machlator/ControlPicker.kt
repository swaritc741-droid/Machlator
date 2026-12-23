package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.text.TextUtils
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.TextView
import kotlin.math.max
import kotlin.math.min

/**
 * A keyboard, a gamepad or a mouse drawn as it is ([PressMaps]): a touch on one of its buttons picks it. [isOn]: the one
 * chosen now. [high]: how tall it may be, pixels.
 */
class PressPad(ctx: Context, private val picture: PressMaps.Picture, private val high: Int, private val isOn: (ControlAction) -> Boolean,
               private val onPick: (ControlAction) -> Unit) : View(ctx) {
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val line = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeJoin = Paint.Join.ROUND }
    private val words = Paint(Paint.ANTI_ALIAS_FLAG).apply { typeface = Ui.MEDIUM; textAlign = Paint.Align.CENTER }
    private val rect = RectF()
    private val path = Path()
    private val d = ctx.resources.displayMetrics.density
    private var k = 1f
    private var left = 0f
    private var under: PressMaps.Spot? = null

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val w = MeasureSpec.getSize(widthMeasureSpec)
        k = min(w / picture.w, high / picture.h)
        left = (w - picture.w * k) / 2f
        setMeasuredDimension(w, (picture.h * k).toInt() + 1)
    }

    private fun place(s: PressMaps.Spot) = rect.set(left + s.x * k, s.y * k, left + (s.x + s.w) * k, (s.y + s.h) * k)

    override fun onDraw(canvas: Canvas) {
        when (picture) {
            PressMaps.gamepad -> body(canvas)
            PressMaps.mouse -> {
                rect.set(left + 24.5f * k, 0f, left + 75.5f * k, 57f * k)
                path.reset()
                path.addRoundRect(rect, floatArrayOf(9f, 9f, 9f, 9f, 25f, 25f, 25f, 25f).map { it * k }.toFloatArray(), Path.Direction.CW)
                shell(canvas) { canvas.drawPath(path, it) }
            }
        }
        val gap = if (picture === PressMaps.keyboard) 1.5f * d else 0f
        for (s in picture.spots) {
            place(s)
            rect.inset(gap, gap)
            val on = isOn(s.action)
            val r = if (s.round) rect.width() / 2f else min(rect.height() * 0.28f, 9f * d)
            fill.color = if (s === under) Ui.mix(Ui.ACCENT, Ui.SURFACE_HI, 0.45f) else if (on) Ui.ACCENT else Ui.SURFACE_HI
            canvas.drawRoundRect(rect, r, r, fill)
            if (picture !== PressMaps.keyboard) {
                line.strokeWidth = d
                line.color = if (on) Ui.ACCENT else Ui.alpha(Ui.TEXT, 0x2E)
                canvas.drawRoundRect(rect, r, r, line)
            }
            words.color = if (on) Ui.ON_ACCENT else Ui.TEXT
            words.textSize = min(rect.height() * 0.46f, 14f * d)
            val wide = words.measureText(s.text)
            if (wide > rect.width() * 0.88f) words.textSize *= rect.width() * 0.88f / wide
            canvas.drawText(s.text, rect.centerX(), rect.centerY() - (words.ascent() + words.descent()) / 2f, words)
        }
    }

    private fun shell(canvas: Canvas, draw: (Paint) -> Unit) {
        fill.color = Ui.BG
        draw(fill)
        line.strokeWidth = 1.5f * d
        line.color = Ui.LINE
        draw(line)
    }

    /** The outline of a controller, its two grips below. */
    private fun body(canvas: Canvas) {
        fun x(v: Float) = left + v * k
        fun y(v: Float) = v * k
        path.reset()
        path.moveTo(x(22f), y(18f))
        path.lineTo(x(78f), y(18f))
        path.cubicTo(x(93f), y(18f), x(97f), y(30f), x(99f), y(46f))
        path.cubicTo(x(100f), y(58f), x(90f), y(60f), x(84f), y(53f))
        path.cubicTo(x(80f), y(48.5f), x(77f), y(57.6f), x(70f), y(57.6f))
        path.lineTo(x(30f), y(57.6f))
        path.cubicTo(x(23f), y(57.6f), x(20f), y(48.5f), x(16f), y(53f))
        path.cubicTo(x(10f), y(60f), x(0f), y(58f), x(1f), y(46f))
        path.cubicTo(x(3f), y(30f), x(7f), y(18f), x(22f), y(18f))
        path.close()
        shell(canvas) { canvas.drawPath(path, it) }
    }

    private fun spotAt(x: Float, y: Float): PressMaps.Spot? {
        val slack = 5f * d
        return picture.spots.filter { place(it); x >= rect.left - slack && x <= rect.right + slack && y >= rect.top - slack && y <= rect.bottom + slack }
            .minByOrNull { place(it); kotlin.math.hypot(max(0f, kotlin.math.abs(x - rect.centerX()) - rect.width() / 2f), max(0f, kotlin.math.abs(y - rect.centerY()) - rect.height() / 2f)) }
    }

    @Suppress("ClickableViewAccessibility")
    override fun onTouchEvent(ev: MotionEvent): Boolean {
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_MOVE -> under = spotAt(ev.x, ev.y)
            MotionEvent.ACTION_UP -> {
                val s = under
                under = null
                if (s != null) onPick(s.action.copy())
            }
            MotionEvent.ACTION_CANCEL -> under = null
        }
        invalidate()
        return true
    }
}

/** One of several, side by side, the chosen one filled; it scrolls sideways when they do not fit. */
class SegmentRow(ctx: Context, names: List<String>, private var chosen: Int, private val onPick: (Int) -> Unit) : HorizontalScrollView(ctx) {
    private val d = ctx.resources.displayMetrics.density
    private fun dp(v: Int) = (v * d).toInt()
    private val row = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL; setPadding(dp(3), dp(3), dp(3), dp(3)) }
    private val cells = names.mapIndexed { i, name ->
        TextView(ctx).apply {
            text = name
            textSize = 13.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.CENTER
            maxLines = 1
            minimumHeight = dp(38)
            setPadding(dp(13), 0, dp(13), 0)
            setOnClickListener { if (chosen != i) { select(i); onPick(i) } }
        }
    }

    init {
        isHorizontalScrollBarEnabled = false
        isFillViewport = true
        background = RoundDrawable(Ui.BG, 0, 0f, 14f * d)
        for (c in cells) row.addView(c, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(38), 1f))
        addView(row, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.WRAP_CONTENT))
        select(chosen, animate = false)
    }

    fun select(i: Int, animate: Boolean = true) {
        chosen = i
        cells.forEachIndexed { n, c ->
            c.isSelected = n == i
            c.setTextColor(if (n == i) Ui.ON_ACCENT else Ui.MUTED)
            c.background = if (n == i) RoundDrawable(Ui.ACCENT, 0, 0f, 11f * d) else null
        }
        post { cells.getOrNull(i)?.let { c -> if (c.right > scrollX + width || c.left < scrollX) { if (animate) smoothScrollTo(c.left - dp(30), 0) else scrollTo(c.left - dp(30), 0) } } }
    }
}

/** Something that can be put on the screen: its name, and how it is made. */
class ControlKind(val name: String, val make: () -> ControlElement)

/** Everything the editor can add besides single buttons, in the order it is offered. [kbm]: a keyboard-and-mouse layout. */
object ControlPalette {
    private val B = ControlElement.Kind.BUTTON
    private val S = ControlElement.Kind.STICK

    fun button(bind: ControlElement.Bind, code: Int, label: String = "") =
        ControlElement("", B, bind, intArrayOf(code), hw = 6f, hh = 6f, label = label)

    /** The button that sends [a]: a trigger and a shoulder are wide, as on a controller. */
    fun button(a: ControlAction): ControlElement = when (a.type) {
        ControlAction.Type.KEY -> if (MacKeys.name(a.code).length > 2) ControlTemplates.key("", a.code, MacKeys.name(a.code), 0.5f, 0.5f, 0f, 0f, 6.5f, 4f, ControlElement.Shape.PILL)
            else button(ControlElement.Bind.KEY, a.code)
        ControlAction.Type.MOUSE -> button(ControlElement.Bind.MOUSE_BUTTON, a.code)
        ControlAction.Type.WHEEL_UP -> ControlElement("", B, ControlElement.Bind.WHEEL_UP, hw = 5f, hh = 5f)
        ControlAction.Type.WHEEL_DOWN -> ControlElement("", B, ControlElement.Bind.WHEEL_DOWN, hw = 5f, hh = 5f)
        ControlAction.Type.PAD -> when (a.code) {
            PadButtons.LT, PadButtons.RT, PadButtons.LB, PadButtons.RB ->
                ControlTemplates.pad("", a.code, 0.5f, 0.5f, 0f, 0f, 7.2f, 4.4f, ControlElement.Shape.ROUNDED)
            PadButtons.MENU, PadButtons.OPTIONS -> ControlTemplates.pad("", a.code, 0.5f, 0.5f, 0f, 0f, 4.8f, 3.2f, ControlElement.Shape.PILL)
            else -> ControlTemplates.pad("", a.code, 0.5f, 0.5f, 0f, 0f, 5.6f)
        }
    }

    fun sticks(kbm: Boolean): List<ControlKind> {
        val pad = listOf(
            ControlKind(str(R.string.left_stick)) { ControlElement("", S, ControlElement.Bind.PAD_STICK_LEFT, hw = 14f, hh = 14f) },
            ControlKind(str(R.string.right_stick)) { ControlElement("", S, ControlElement.Bind.PAD_STICK_RIGHT, hw = 12.5f, hh = 12.5f) },
            ControlKind(str(R.string.floating_stick_with_run)) {
                ControlTemplates.floatingStick("", ControlElement.Bind.PAD_STICK_LEFT, intArrayOf(), "", ControlAction.pad(PadButtons.L3))
            },
            ControlKind(str(R.string.d_pad)) { ControlTemplates.dpad("", ControlElement.Bind.PAD_DPAD, intArrayOf()) },
        )
        val keys = listOf(
            ControlKind(str(R.string.stick_wasd)) { ControlTemplates.wasdStick("") },
            ControlKind(str(R.string.floating_wasd_with_run)) {
                ControlTemplates.floatingStick("", ControlElement.Bind.KEYS_STICK, intArrayOf(MacKeys.W, MacKeys.S, MacKeys.A, MacKeys.D),
                    "WASD", ControlAction.key(MacKeys.SHIFT))
            },
            ControlKind(str(R.string.stick_arrows)) { ControlTemplates.arrowsStick("") },
            ControlKind(str(R.string.stick_mouse)) { ControlTemplates.mouseStick("") },
            ControlKind(str(R.string.d_pad_arrows)) {
                ControlTemplates.dpad("", ControlElement.Bind.KEYS_STICK, intArrayOf(MacKeys.UP, MacKeys.DOWN, MacKeys.LEFT, MacKeys.RIGHT))
            },
        )
        return if (kbm) keys + pad else pad + keys
    }

    fun shooting(kbm: Boolean): List<ControlKind> {
        val mouse = listOf(
            ControlKind(str(R.string.fire_and_aim_lmb)) {
                ControlTemplates.mouse("", 0, str(R.string.fire), 0.5f, 0.5f, 0f, 0f, 9f, ControlColors.ACCENT).apply { aim = true }
            },
            ControlKind(str(R.string.touch_camera_mouse)) { ControlTemplates.touchpad("", ControlElement.Bind.MOUSE_STICK) },
        )
        val pad = listOf(
            ControlKind(str(R.string.fire_and_aim_rt)) {
                ControlTemplates.pad("", PadButtons.RT, 0.5f, 0.5f, 0f, 0f, 9f, color = ControlColors.ACCENT, label = str(R.string.fire)).apply { aim = true }
            },
            ControlKind(str(R.string.touch_camera_right_stick)) { ControlTemplates.touchpad("", ControlElement.Bind.PAD_STICK_RIGHT) },
        )
        return if (kbm) mouse + pad else pad + mouse
    }

    fun special(kbm: Boolean): List<ControlKind> = listOf(
        ControlKind(str(R.string.radial_menu)) {
            if (kbm) ControlTemplates.radial("", str(R.string.weapon), listOf(MacKeys.K1, MacKeys.K2, MacKeys.K3, MacKeys.K4))
            else ControlElement("", ControlElement.Kind.WHEEL, ControlElement.Bind.RADIAL, hw = 5.5f, hh = 5.5f, label = str(R.string.items_2)).apply {
                for (b in listOf(PadButtons.UP, PadButtons.RIGHT, PadButtons.DOWN, PadButtons.LEFT)) steps += ControlAction.pad(b)
            }
        },
        ControlKind(str(R.string.toggle_tap_on_tap_off)) {
            (if (kbm) button(ControlElement.Bind.KEY, MacKeys.SHIFT, str(R.string.run)) else button(ControlElement.Bind.PAD_BUTTON, PadButtons.L3))
                .apply { press = ControlElement.Press.TOGGLE }
        },
        ControlKind(str(R.string.turbo_repeats_while_held)) {
            (if (kbm) button(ControlElement.Bind.MOUSE_BUTTON, 0) else button(ControlElement.Bind.PAD_BUTTON, PadButtons.X))
                .apply { press = ControlElement.Press.TURBO }
        },
    ) + bound(kbm)

    /** Buttons that send something other than one key: what a button can be bound to on the page of special ones. */
    fun bound(kbm: Boolean): List<ControlKind> = listOf(
        ControlKind(str(R.string.macro_one_after_another)) {
            button(ControlElement.Bind.MACRO, 0).apply {
                if (kbm) { steps += ControlAction.key(MacKeys.Q); steps += ControlAction.key(MacKeys.E) }
                else { steps += ControlAction.pad(PadButtons.B); steps += ControlAction.pad(PadButtons.A) }
            }
        },
        ControlKind(str(R.string.chord_all_together)) {
            button(ControlElement.Bind.MACRO, 0).apply {
                chord = true
                if (kbm) { steps += ControlAction.key(MacKeys.SHIFT); steps += ControlAction.key(MacKeys.W) }
                else { steps += ControlAction.pad(PadButtons.LB); steps += ControlAction.pad(PadButtons.RB) }
                label = steps.joinToString("+") { it.name }
            }
        },
        ControlKind(str(R.string.shift_layer)) { button(ControlElement.Bind.LAYER, 0) },
        ControlKind(str(R.string.menus_right_click)) {
            ControlElement("", B, ControlElement.Bind.RIGHT_CLICK_NEXT, hw = 6.5f, hh = 3.6f, shape = ControlElement.Shape.PILL)
        },
        ControlKind(str(R.string.touch_mouse)) { ControlTemplates.pointerButton() },
        ControlKind(str(R.string.hide_the_controls)) { ControlTemplates.hideButton(ControlProfile.Type.GAMEPAD) },
        ControlKind(str(R.string.next_layout)) { ControlTemplates.switchButton() },
    )
}

/** The editor's windows to pick from: what a control sends, and what to add. */
class ControlPicker(private val activity: Activity, private val ui: UiKit) {
    /** A page of the window: its name and what is on it, given the height it may take. */
    class Page(val name: String, val build: (Int) -> View)

    private fun dp(v: Int) = (v * activity.resources.displayMetrics.density).toInt()

    private val widthPx: Int get() = min(dp(WIDE), activity.resources.displayMetrics.widthPixels - dp(32))

    fun window(title: String, pages: List<Page>, first: Int, onPage: (Int) -> Unit = {}, clear: (() -> Unit)? = null) =
        Sheet.open(activity, maxDp = WIDE) { bottom -> card(title, pages, first, bottom, onPage, clear) }

    /** The window itself. [clear]: a button that takes the binding away. */
    fun card(title: String, pages: List<Page>, first: Int, bottom: Int, onPage: (Int) -> Unit, clear: (() -> Unit)?): View {
        val screen = activity.resources.displayMetrics.heightPixels
        val low = screen < dp(480)
        val named = pages.size < 2 || !low
        val body = FrameLayout(activity)
        val high = screen - bottom - dp(32 + 28 + 44 + 12) - if (named && pages.size > 1) dp(44) else 0
        fun fill(i: Int) {
            body.removeAllViews()
            body.addView(pages[i].build(high))
        }
        val close = ui.iconButton(Icon.CLOSE, Ui.MUTED) { Sheet.close() }.apply { contentDescription = str(R.string.close) }
        val col = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(16), dp(14), dp(16), dp(14))
        }
        val name = TextView(activity).apply {
            text = title
            setTextColor(Ui.TEXT)
            textSize = 18f
            typeface = Ui.BOLD
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        }
        val turns = if (pages.size < 2) null else SegmentRow(activity, pages.map { it.name }, first) { i -> onPage(i); fill(i) }
        fun line(main: View): View = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(main, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (clear != null) addView(ui.ghost(str(R.string.clear), Ui.DANGER) { Sheet.close(); clear() },
                LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(44)).apply { leftMargin = dp(8) })
            addView(close, LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(8) })
        }
        if (named || turns == null) col.addView(line(name))
        if (turns != null) col.addView(if (named) turns else line(turns),
            LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(44)).apply { if (named) topMargin = dp(8) })
        col.addView(body, ui.full(col, 12))
        fill(first)
        return Sheet.frame(activity, col, 0, floating = true)
    }

    private fun pad(picture: PressMaps.Picture, current: (ControlAction) -> Boolean, onPick: (ControlAction) -> Unit): (Int) -> View = { high ->
        PressPad(activity, picture, high, current) { a -> Sheet.close(); onPick(a) }
    }

    /** The three pictures to press on, the likeliest first: the gamepad in a layout for one, else the keyboard. */
    private fun pads(kbm: Boolean, current: (ControlAction) -> Boolean, onPick: (ControlAction) -> Unit): List<Page> {
        val g = Page(str(R.string.gamepad), pad(PressMaps.gamepad, current, onPick))
        val k = Page(str(R.string.keyboard_2), pad(PressMaps.keyboard, current, onPick))
        val m = Page(str(R.string.mouse), pad(PressMaps.mouse, current, onPick))
        return if (kbm) listOf(k, m, g) else listOf(g, k, m)
    }

    private fun pageOf(type: ControlAction.Type?, kbm: Boolean): Int = when (type) {
        null -> 0
        ControlAction.Type.PAD -> if (kbm) 2 else 0
        ControlAction.Type.KEY -> if (kbm) 0 else 1
        else -> if (kbm) 1 else 2
    }

    /** One key, button or wheel turn: the shift layer's alternative, a step of a macro, a sector, a stick's edge. */
    fun action(title: String, kbm: Boolean, current: ControlAction?, clear: (() -> Unit)? = null, onPick: (ControlAction) -> Unit) =
        window(title, pads(kbm, { it == current }, onPick), pageOf(current?.type, kbm), clear = clear)

    /** Only a key: one direction of a stick made of keys. */
    fun key(title: String, current: Int, onPick: (Int) -> Unit) = window(title, listOf(
        Page("", pad(PressMaps.keyboard, { it.type == ControlAction.Type.KEY && it.code == current }) { onPick(it.code) })), 0)

    /** What a button sends: one of the pictures, or something special ([onKind]). [current]: null = it sends something special. */
    fun button(kbm: Boolean, current: ControlAction?, onPick: (ControlAction) -> Unit, onKind: (ControlKind) -> Unit) =
        window(str(R.string.what_it_sends), pads(kbm, { it == current }, onPick) +
            Page(str(R.string.special_controls)) { tiles(ControlPalette.bound(kbm), it, onKind) }, if (current == null) 3 else pageOf(current.type, kbm))

    /** What to add: a button by pressing its picture, a stick, a camera area, something special. */
    fun palette(kbm: Boolean, first: Int, onPage: (Int) -> Unit, onAdd: (ControlElement) -> Unit) {
        val made: (ControlKind) -> Unit = { onAdd(it.make()) }
        window(str(R.string.new_control), pads(kbm, { false }) { a -> onAdd(ControlPalette.button(a)) } + listOf(
            Page(str(R.string.sticks_and_d_pads)) { tiles(ControlPalette.sticks(kbm), it, made) },
            Page(str(R.string.shooting_and_camera)) { tiles(ControlPalette.shooting(kbm), it, made) },
            Page(str(R.string.special_controls)) { tiles(ControlPalette.special(kbm), it, made) },
        ), first, onPage)
    }

    /** One of several kinds, as pictures. */
    fun kinds(title: String, kinds: List<ControlKind>, onPick: (ControlKind) -> Unit) =
        window(title, listOf(Page("") { tiles(kinds, it, onPick) }), 0)

    private fun tiles(kinds: List<ControlKind>, high: Int, onPick: (ControlKind) -> Unit): View {
        val gap = dp(8)
        val columns = ((widthPx - dp(32) + gap) / (dp(116) + gap)).coerceIn(2, 6)
        val rows = (kinds.size + columns - 1) / columns
        val picture = ((high - (rows - 1) * gap) / rows - dp(48)).coerceIn(dp(44), dp(76))
        return LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            for ((n, some) in kinds.chunked(columns).withIndex()) addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                for (i in 0 until columns) addView(some.getOrNull(i)?.let { tile(it, picture, onPick) } ?: View(activity),
                    LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f).apply { if (i > 0) leftMargin = gap })
            }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { if (n > 0) topMargin = gap })
        }
    }

    private fun tile(k: ControlKind, picture: Int, onPick: (ControlKind) -> Unit): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_HORIZONTAL
        background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(16).toFloat())
        setPadding(dp(6), dp(5), dp(6), dp(7))
        addView(ControlPreviewView(activity, k.make()), LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, picture))
        addView(TextView(activity).apply {
            text = k.name
            setTextColor(Ui.TEXT)
            textSize = 12.5f
            gravity = Gravity.CENTER
            maxLines = 2
            minLines = 2
            ellipsize = TextUtils.TruncateAt.END
        })
        ui.tappable(this, 16f)
        setOnClickListener {
            Sheet.close()
            onPick(k)
        }
    }

    private companion object {
        const val WIDE = 800
    }
}
