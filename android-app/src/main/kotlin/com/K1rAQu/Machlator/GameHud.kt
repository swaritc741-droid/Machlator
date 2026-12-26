package com.K1rAQu.Machlator

import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.PorterDuff
import android.graphics.PorterDuffColorFilter
import android.graphics.Rect
import android.text.SpannableStringBuilder
import android.text.Spanned
import android.text.TextUtils
import android.text.style.ForegroundColorSpan
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import kotlin.math.ceil

/**
 * The HUD over the game: one small card in the app's look (dark glass, a hairline, the system sans with digits of
 * equal width so the numbers do not jump) instead of rows of coloured monospaced text on the picture.
 *
 * What it says is the player's choice, figure by figure ([HudItem]), in a column with a row for each subject or in one line.
 * How it looks and where it stands is [HudLook]: a finger drags it to any place, a tap on it asks for its
 * settings ([onTap]). Where a button of the game's controls lies under it the touch is the button's ([takes]); a locked
 * card takes none.
 *
 * Colour means state only: a number is plain until it is a warning (amber: hot, FSR 4 fell back) or a failure (red:
 * about to throttle, shaders stubbed after GPU faults). GameActivity brings the figures ([put], [render]), only those that
 * are shown ([shows]). Two rows show with the HUD switched off too: the stub-shader warning and a message of the app itself
 * (quitting, the exit code).
 */
class GameHud(private val ctx: Context) {
    private val density = ctx.resources.displayMetrics.density
    private fun dp(v: Float): Int = (v * density).toInt()

    /** Kept free at the screen's edges. Before [root], which is made with them. */
    private val sideRoom = dp(14f)
    private val topRoom = dp(8f)

    private val sizes = HashMap<TextView, Float>()

    /**
     * A row that can carry an outline of its own: without the card under it white figures are lost on a light picture. It is
     * as wide as its text: a text that goes on in a second line is as wide as the longer of the two.
     */
    private class Row(ctx: Context) : TextView(ctx) {
        private val black = Paint().apply { colorFilter = PorterDuffColorFilter(0xFF000000.toInt(), PorterDuff.Mode.SRC_IN) }
        var outlined = false
            set(v) {
                if (field == v) return
                field = v
                invalidate()
            }

        override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
            super.onMeasure(widthMeasureSpec, heightMeasureSpec)
            val l = layout ?: return
            if (l.lineCount < 2 || MeasureSpec.getMode(widthMeasureSpec) == MeasureSpec.EXACTLY) return
            val text = (0 until l.lineCount).maxOf { l.getLineMax(it) }
            setMeasuredDimension(minOf(measuredWidth, ceil(text).toInt() + totalPaddingLeft + totalPaddingRight), measuredHeight)
        }

        override fun onDraw(canvas: Canvas) {
            if (outlined) {
                // Through a layer that turns everything black: the spans of a row bring colours of their own.
                val layer = canvas.saveLayer(0f, 0f, width.toFloat(), height.toFloat(), black)
                paint.style = Paint.Style.STROKE
                paint.strokeJoin = Paint.Join.ROUND
                paint.strokeWidth = textSize * 0.2f
                super.onDraw(canvas)
                paint.style = Paint.Style.FILL
                canvas.restoreToCount(layer)
            }
            super.onDraw(canvas)
        }
    }

    private fun row(size: Float, color: Int, bold: Boolean = false, mono: Boolean = false): TextView = Row(ctx).apply {
        setTextColor(color)
        textSize = size
        typeface = if (mono) Ui.MONO else if (bold) Ui.MEDIUM else Ui.REGULAR
        if (!mono) fontFeatureSettings = "tnum"
        // A soft shadow keeps the text readable when the card itself is made nearly transparent.
        setShadowLayer(3f, 0f, 1f, 0xB0000000.toInt())
        maxLines = 1
        isSingleLine = true
        ellipsize = TextUtils.TruncateAt.END
        setPadding(dp(4f), 0, dp(4f), 0)  // room for the outline
        sizes[this] = size
    }

    /** The column: a row for each subject. */
    private val column: Map<HudGroup, TextView> = HudGroup.values().associateWith { g ->
        when (g) {
            HudGroup.FRAMES -> row(15f, Ui.MUTED, bold = true)
            HudGroup.FSR4, HudGroup.NET -> row(11f, Ui.MUTED)
            else -> row(12f, Ui.MUTED)
        }.apply { visibility = View.GONE }
    }
    /** The one-line layout; more than the screen is wide goes on in a second line, broken between two figures. */
    private val single: TextView = row(12.5f, Ui.MUTED).apply {
        visibility = View.GONE
        isSingleLine = false
        maxLines = 3
        setLineSpacing(0f, 1.12f)
    }
    /** The app's own word (quitting, the exit code, a PC that is no longer paired): always shown. */
    val message: TextView = row(13f, Ui.TEXT).apply { visibility = View.GONE }
    /** Shaders stubbed after GPU faults: always shown. */
    val warning: TextView = row(12f, Ui.DANGER).apply { visibility = View.GONE }
    val pipe: TextView = row(11f, Ui.MUTED)
    val pipe2: TextView = row(11f, Ui.MUTED).apply { visibility = View.GONE }
    /** The last lines of the runtime log (the shader warm-up run, which has no picture to show). */
    val log: List<TextView> = List(LOG_ROWS) { row(10.5f, Ui.MUTED, mono = true) }

    private val card = Card()
    val root: LinearLayout = card.apply {
        orientation = LinearLayout.VERTICAL
        for (v in listOf(single, column.getValue(HudGroup.FRAMES), message, warning) + (column - HudGroup.FRAMES).values + listOf(pipe, pipe2) + log)
            // Not the card's width (what a column gives by itself): such a row does not ask for a new size when its text gets shorter.
            addView(v, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        // The full width at most, clear of the screen's rounded corners; the place itself is a shift from there ([place]).
        layoutParams = placeParams(false)
    }

    // ---- its place

    private inner class Card : LinearLayout(ctx) {
        private val screenLaid = OnLayoutChangeListener { _, _, _, _, _, _, _, _, _ -> place(false) }

        override fun onAttachedToWindow() {
            super.onAttachedToWindow()
            (parent as? View)?.addOnLayoutChangeListener(screenLaid)
        }

        override fun onDetachedFromWindow() {
            (parent as? View)?.removeOnLayoutChangeListener(screenLaid)
            super.onDetachedFromWindow()
        }

        /** The width the figures last asked for; 0: take the next one as it is. */
        private var asked = 0

        /** What stands on the card is another set of figures: it takes the size of the new one. */
        fun refit() {
            asked = 0
            requestLayout()
        }

        override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
            super.onMeasure(widthMeasureSpec, heightMeasureSpec)
            // 100.2 and 99.8 take turns: a digit less does not move the card's edge.
            if (measuredWidth < asked && asked - measuredWidth <= dp(DIGITS_DP * look.scale / 100f) && asked <= MeasureSpec.getSize(widthMeasureSpec))
                setMeasuredDimension(asked, measuredHeight)
            else asked = measuredWidth
        }

        override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
            super.onLayout(changed, l, t, r, b)
            place(false)
            // At the screen's edge a pull at the card is not Android's back gesture.
            if (changed) systemGestureExclusionRects = if (movable) listOf(Rect(0, 0, r - l, b - t)) else emptyList()
        }

        override fun onTouchEvent(e: MotionEvent): Boolean = finger(e)
    }

    @Volatile private var look = HudLook()
    private var goalX = Int.MIN_VALUE
    private var goalY = Int.MIN_VALUE

    /** Whether the touch at that point of the screen is the card's, and not that of a button lying under it. */
    var takes: (Float, Float) -> Boolean = { _, _ -> false }
    /** A tap on the card, with the time its finger came down. */
    var onTap: (Long) -> Unit = {}
    /** The card was let go in a new place ([HudLook.x], [HudLook.y]). */
    var onMoved: (Int, Int) -> Unit = { _, _ -> }

    private fun placeParams(wide: Boolean) = FrameLayout.LayoutParams(
        if (wide) FrameLayout.LayoutParams.MATCH_PARENT else FrameLayout.LayoutParams.WRAP_CONTENT,
        FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.LEFT).apply { setMargins(sideRoom, topRoom, sideRoom, topRoom) }

    /** The part of the screen an open panel takes, from left to right; nothing when both are the same. */
    private var coveredFrom = 0
    private var coveredTo = 0

    /** The panel has opened over the screen between [from] and [to] (closed: 0, 0): the card moves out from under it. */
    fun cover(from: Int, to: Int) {
        coveredFrom = from
        coveredTo = to
        place(true)
    }

    private fun besidePanel(x: Int, screen: Int) = HudPlace.clear(x, screen, root.width, sideRoom, coveredFrom, coveredTo)

    /** Where its share of the free room puts the card; null before it is laid out. */
    fun home(): Pair<Int, Int>? {
        val screen = root.parent as? View ?: return null
        if (screen.width == 0 || root.width == 0) return null
        return besidePanel(HudPlace.at(look.x, screen.width, root.width, sideRoom), screen.width) to HudPlace.at(look.y, screen.height, root.height, topRoom)
    }

    /** Where it stands while its settings are open beside it ([HudPlace.apart]); null: at [home]. */
    var aside: Pair<Int, Int>? = null
        set(v) {
            if (field == v) return
            field = v
            place(true)
        }

    /** The card to its place. */
    private fun place(smooth: Boolean) {
        if (dragging) return
        val (x, y) = aside ?: home() ?: return
        if (x == goalX && y == goalY) return  // it stands there, or is on its way
        goalX = x
        goalY = y
        root.animate().cancel()
        val shiftX = (x - root.left).toFloat()
        val shiftY = (y - root.top).toFloat()
        if (smooth) root.animate().translationX(shiftX).translationY(shiftY).setDuration(MOVE_MS).setInterpolator(Motion.EASE).start()
        else {
            root.translationX = shiftX
            root.translationY = shiftY
        }
    }

    // ---- a finger on it

    private val movable: Boolean get() = !look.locked && look.on && !look.log
    private val slop = dp(7f)
    private var pointer = -1
    private var downAt = 0L
    private var downX = 0f
    private var downY = 0f
    private var fromX = 0f
    private var fromY = 0f
    private var dragging = false

    /** That point of the screen lies on the card. */
    fun holds(x: Float, y: Float): Boolean =
        root.visibility == View.VISIBLE && x >= root.x && y >= root.y && x < root.x + root.width && y < root.y + root.height

    private fun finger(e: MotionEvent): Boolean {
        val screen = root.parent as? View ?: return false
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                if (!movable || !takes(root.x + e.x, root.y + e.y)) return false
                pointer = e.getPointerId(0)
                downAt = e.eventTime
                downX = e.rawX
                downY = e.rawY
                fromX = root.x
                fromY = root.y
            }
            MotionEvent.ACTION_MOVE -> {
                val i = e.findPointerIndex(pointer)
                if (i < 0) return true
                val dx = e.getRawX(i) - downX
                val dy = e.getRawY(i) - downY
                if (!dragging) {
                    if (dx * dx + dy * dy < slop.toFloat() * slop) return true
                    dragging = true
                    goalX = Int.MIN_VALUE
                    root.animate().cancel()
                    paintCard()
                }
                val x = (fromX + dx).toInt().coerceIn(sideRoom, (screen.width - root.width - sideRoom).coerceAtLeast(sideRoom))
                val y = (fromY + dy).toInt().coerceIn(topRoom, (screen.height - root.height - topRoom).coerceAtLeast(topRoom))
                root.x = besidePanel(x, screen.width).toFloat()
                root.y = y.toFloat()
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                pointer = -1
                if (dragging) {
                    dragging = false
                    val x = HudPlace.settle(HudPlace.share(root.x.toInt(), screen.width, root.width, sideRoom), middle = true)
                    val y = HudPlace.settle(HudPlace.share(root.y.toInt(), screen.height, root.height, topRoom), middle = false)
                    look = look.copy(x = x, y = y)
                    paintCard()
                    place(true)
                    onMoved(x, y)
                } else if (e.actionMasked == MotionEvent.ACTION_UP) {
                    root.performClick()
                    onTap(downAt)
                }
            }
        }
        return true
    }

    // ---- its look

    /** Its settings are open beside it: a ring says whose they are. */
    var chosen = false
        set(v) {
            field = v
            paintCard()
        }

    private fun paintCard() {
        val k = look.scale / 100f
        val ring = chosen || dragging
        root.background = if (!look.background && !ring) null
            else RoundDrawable(if (look.background) Ui.alpha(Ui.BG, 0xCC) else 0, if (ring) Ui.ACCENT else Ui.alpha(Ui.LINE, 0xCC),
                density * if (ring) 2f else 1f, 12f * density * k)
        root.setPadding(dp(7f * k), dp(6f * k), dp(7f * k), dp(7f * k))
    }

    /** "label value   label value": the labels quiet, the values in the text colour (or the colour they carry). */
    fun line(vararg parts: Pair<String, CharSequence>): CharSequence {
        val sb = SpannableStringBuilder()
        for ((label, value) in parts) {
            if (sb.isNotEmpty()) sb.append("   ")
            if (label.isNotEmpty()) sb.append(label).append(' ')
            val start = sb.length
            sb.append(value)
            // A value that brought its own colour keeps it; the rest of the value takes the text colour.
            if (value !is Spanned || value.getSpans(0, value.length, ForegroundColorSpan::class.java).isEmpty()) {
                sb.setSpan(ForegroundColorSpan(Ui.TEXT), start, sb.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
            }
        }
        return sb
    }

    /** A value in a state colour (Ui.WARN, Ui.DANGER). */
    fun colored(text: String, color: Int): CharSequence = SpannableStringBuilder(text).apply {
        setSpan(ForegroundColorSpan(color), 0, length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
    }

    // ---- its figures

    private val values = java.util.EnumMap<HudItem, CharSequence>(HudItem::class.java)
    private val briefs = java.util.EnumMap<HudItem, CharSequence>(HudItem::class.java)
    /** Rows whose figures are not on screen yet. */
    private val stale = java.util.EnumSet.allOf(HudGroup::class.java)

    /** Whether that figure is on the card: the others are not worked out. Any thread. */
    fun shows(item: HudItem): Boolean = look.on && (look.log || item in look.items)

    /**
     * What [item] says from now on, null when there is nothing to say of it; [brief]: the shorter form for the one-line
     * layout. [render] brings it on the card.
     */
    fun put(item: HudItem, value: CharSequence?, brief: CharSequence? = value) {
        if (value != null && value !is Spanned && value == values[item]) return
        if (value == null && item !in values) return
        if (value == null) { values.remove(item); briefs.remove(item) } else { values[item] = value; briefs[item] = brief }
        if (shows(item)) stale.add(HudGroup.of(item))  // another row's news does not lay the card out again ([apply] brings all)
    }

    private fun label(l: HudLabel): String = when (l) {
        HudLabel.NONE -> ""
        HudLabel.CPU -> "CPU"
        HudLabel.THREAD -> str(R.string.thread)
        HudLabel.GPU -> "GPU"
        HudLabel.RAM -> str(R.string.ram)
        HudLabel.GAME -> str(R.string.game)
        HudLabel.BATTERY -> str(R.string.battery)
    }

    /** The figures of [g] added to [sb]; false when it has none. The blanks inside a run do not break. */
    private fun add(g: HudGroup, sb: SpannableStringBuilder, line: Boolean): Boolean {
        val runs = g.shown { shows(it) && (!it.optional || it in values) }
        for ((i, run) in runs.withIndex()) {
            if (i > 0) sb.append(if (line) "\u00A0 " else "   ")
            val name = label(run.first)
            if (name.isNotEmpty()) sb.append(name.replace(' ', '\u00A0')).append('\u00A0')
            for ((n, item) in run.second.withIndex()) {
                if (n > 0) sb.append(if (item == HudItem.GENERATED) "\u00A0→\u00A0" else "\u00A0")
                val value = (if (line) briefs[item] else values[item]) ?: "—"
                val start = sb.length
                sb.append(value)
                // The frame time stands beside the frame rate quietly; a value that brought its own colour keeps it.
                val quiet = item == HudItem.FRAME_TIME && shows(HudItem.FPS)
                if (value !is Spanned || value.getSpans(0, value.length, ForegroundColorSpan::class.java).isEmpty())
                    sb.setSpan(ForegroundColorSpan(if (quiet) Ui.MUTED else Ui.TEXT), start, sb.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
                if (quiet && !line) sb.setSpan(android.text.style.RelativeSizeSpan(0.82f), start, sb.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
                if (line && (item == HudItem.FPS || item == HudItem.GENERATED))
                    sb.setSpan(android.text.style.TypefaceSpan(Ui.MEDIUM), start, sb.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
            }
        }
        return runs.isNotEmpty()
    }

    /** What [put] brought, onto the card. On the main thread. */
    fun render() {
        if (stale.isEmpty()) return
        if (look.line && !look.log) {
            val sb = SpannableStringBuilder()
            for (g in HudGroup.values()) {
                val before = sb.length
                if (before > 0) {
                    sb.append("\u00A0\u00A0·\u00A0 ")
                    sb.setSpan(ForegroundColorSpan(Ui.DIM), before, sb.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
                }
                if (!add(g, sb, line = true)) sb.delete(before, sb.length)
            }
            single.text = sb
            single.visibility = if (sb.isEmpty() || !look.on) View.GONE else View.VISIBLE
            for (v in column.values) v.visibility = View.GONE
        } else {
            single.visibility = View.GONE
            for (g in stale) {
                val v = column.getValue(g)
                val sb = SpannableStringBuilder()
                if (add(g, sb, line = false)) { v.text = sb; v.visibility = View.VISIBLE } else v.visibility = View.GONE
            }
        }
        stale.clear()
    }

    /**
     * True: the card is not on screen whatever is set. The game screen holds it while a start stands upright (the
     * card is placed for a screen on its side and comes with it). A message or a warning of the app ends the hold:
     * those are always shown.
     */
    var held = false
        set(v) {
            field = v
            show(wanted)
        }

    /** What the settings and the messages ask for; [held] keeps a visible card off the screen. */
    private var wanted = View.VISIBLE

    private fun show(visibility: Int) {
        wanted = visibility
        root.visibility = if (held && visibility == View.VISIBLE) View.INVISIBLE else visibility
    }

    /** A message of the app itself; it stays on screen with the HUD off too. */
    fun say(text: String) {
        message.text = text
        message.visibility = View.VISIBLE
        held = false
        show(View.VISIBLE)
    }

    /** The stub-shader warning (shown with the HUD off too). */
    fun warn(text: String) {
        warning.text = text
        warning.visibility = View.VISIBLE
        held = false
        show(View.VISIBLE)
    }

    /** What it says, the card's place, opacity and size. */
    fun apply(to: HudLook) {
        val moved = to.x != look.x || to.y != look.y
        if (to.log != look.log) root.layoutParams = placeParams(to.log)
        if (to.on != look.on || to.line != look.line || to.items != look.items || to.log != look.log) stale.addAll(HudGroup.values())
        val sized = stale.isNotEmpty() || to.scale != look.scale || to.pipelines != look.pipelines
        look = to
        val always = warning.visibility == View.VISIBLE || message.visibility == View.VISIBLE
        show(if (!to.on && !always) View.GONE else View.VISIBLE)
        render()
        // The pipeline rows are a debugging aid: only the overlay's Debug page asks for them (user, 2026-12-10).
        pipe.visibility = if (showsPipelines) View.VISIBLE else View.GONE
        if (!showsPipelines) pipe2.visibility = View.GONE
        for (r in log) r.visibility = if (to.log) View.VISIBLE else View.GONE
        root.alpha = to.opacity.coerceIn(20, 100) / 100f
        val k = to.scale.coerceIn(HudPlace.SCALE_MIN, HudPlace.SCALE_MAX) / 100f
        for ((v, s) in sizes) {
            v.textSize = s * k
            (v as Row).outlined = !to.background
        }
        paintCard()
        if (sized) card.refit()
        if (moved) place(true)
    }

    /** Whether the pipeline rows are on screen: the Debug switch, or the warm-up run. */
    val showsPipelines: Boolean get() = look.log || (look.on && look.pipelines)

    companion object {
        const val LOG_ROWS = 3
        private const val MOVE_MS = 240L
        /** What a digit or two of the figures take, dp. */
        private const val DIGITS_DP = 16f
    }
}
