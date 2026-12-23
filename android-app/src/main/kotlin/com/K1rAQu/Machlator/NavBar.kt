package com.K1rAQu.Machlator

import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Canvas
import android.graphics.LinearGradient
import android.graphics.Outline
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Shader
import android.view.Gravity
import android.view.View
import android.view.ViewOutlineProvider
import android.view.animation.PathInterpolator
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView

/** How the launcher moves: quick off the mark, long to settle. Android's own "animations off" stops all of it. */
object Motion {
    val EASE = PathInterpolator(0.2f, 0f, 0f, 1f)
    const val PAGE_MS = 280L
    const val OUT_MS = 110L
}

/** The highlight behind the chosen one of several views of [host]; it slides from the old one to the new one. */
class SlidingPill(private val host: View, private val radius: Float) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val edge = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
    private val at = RectF()
    private val from = RectF()
    private val to = RectF()
    private var anim: ValueAnimator? = null
    private var shaded = RectF()

    /** To ([l], [t], [r], [b]) of the host. Not [animate]d the first time, and when only the layout changed. */
    fun moveTo(l: Float, t: Float, r: Float, b: Float, animate: Boolean) {
        if (to.left == l && to.top == t && to.right == r && to.bottom == b && !at.isEmpty) return
        to.set(l, t, r, b)
        anim?.cancel()
        if (!animate || at.isEmpty) {
            at.set(to)
            host.invalidate()
            return
        }
        from.set(at)
        anim = ValueAnimator.ofFloat(0f, 1f).apply {
            duration = Motion.PAGE_MS
            interpolator = Motion.EASE
            addUpdateListener {
                val k = it.animatedValue as Float
                at.set(from.left + (to.left - from.left) * k, from.top + (to.top - from.top) * k,
                    from.right + (to.right - from.right) * k, from.bottom + (to.bottom - from.bottom) * k)
                host.invalidate()
            }
            start()
        }
    }

    fun draw(canvas: Canvas) {
        if (at.isEmpty) return
        if (shaded.top != at.top || shaded.bottom != at.bottom) {
            shaded.set(at)
            paint.shader = LinearGradient(0f, at.top, 0f, at.bottom, Ui.mix(Ui.ACCENT, Ui.SURFACE, if (Ui.palette.light) 0.22f else 0.34f),
                Ui.mix(Ui.ACCENT, Ui.SURFACE, if (Ui.palette.light) 0.14f else 0.20f), Shader.TileMode.CLAMP)
            // A thin light along the upper edge, gone halfway down.
            edge.strokeWidth = host.resources.displayMetrics.density
            edge.shader = LinearGradient(0f, at.top, 0f, at.centerY(), Ui.alpha(Ui.ACCENT, 0x66), Ui.alpha(Ui.ACCENT, 0), Shader.TileMode.CLAMP)
        }
        val r = minOf(radius, at.width() / 2f, at.height() / 2f)
        canvas.drawRoundRect(at, r, r, paint)
        val h = edge.strokeWidth / 2f
        canvas.drawRoundRect(at.left + h, at.top + h, at.right - h, at.bottom - h, r, r, edge)
    }
}

/**
 * The bar of destinations: an icon over a label, the current one on a pill that takes in both and slides from one to the
 * next. [Kind.FLOATING]: a rounded bar with room around it, over the pages; [Kind.FIXED]: a strip along the whole edge of the
 * screen (the player's choice between the two: [LauncherTheme.navFixed]); [Kind.PANEL]: the rail of the in-game panel.
 * [vertical]: a rail for the left edge, with [top] (a back or a close button) above the destinations.
 */
class NavBar(
    ctx: Context,
    items: List<Pair<Icon, String>>,
    private val vertical: Boolean,
    private val kind: Kind,
    top: View?,
    private val ripple: (View, Float) -> Unit,
    onSelect: (Int) -> Unit,
) : LinearLayout(ctx) {
    enum class Kind { FLOATING, FIXED, PANEL }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()

    val fixed: Boolean get() = kind == Kind.FIXED
    /** Its height at the foot of the screen, without the system's bar under it. */
    val high: Int get() = dp(CELL) + dp(if (fixed) 5 else 6) * 2
    private val edge = Paint().apply { color = Ui.LINE }

    /** The system's bar takes [bottom] pixels at the foot of the screen: a fixed bar runs on under it. */
    fun clear(bottom: Int) {
        if (!fixed) return
        val foot = dp(if (vertical) 6 else 5) + bottom
        if (paddingBottom != foot) setPadding(paddingLeft, paddingTop, paddingRight, foot)
    }

    /** It stands at the side of the screen, not at its foot. */
    val rail: Boolean get() = vertical

    private val cells = ArrayList<LinearLayout>()
    private val icons = ArrayList<IconDrawable>()
    private val images = ArrayList<ImageView>()
    private val badges = arrayOfNulls<String>(items.size)
    private val pill = SlidingPill(this, dp(if (vertical) 20 else 22).toFloat())
    private var current = -1
    private val badgePaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rect = RectF()

    init {
        orientation = if (vertical) VERTICAL else HORIZONTAL
        setWillNotDraw(false)
        val crowded = items.size > 4 || kind == Kind.PANEL
        if (kind == Kind.FLOATING) {
            val radius = dp(28).toFloat()
            background = RoundDrawable(Ui.SURFACE, Ui.LINE, dp(1).toFloat(), radius)
            elevation = dp(8).toFloat()
            outlineProvider = object : ViewOutlineProvider() {
                override fun getOutline(view: View, outline: Outline) = outline.setRoundRect(0, 0, view.width, view.height, radius)
            }
            isClickable = true  // a touch between two destinations does not reach the page under the bar
            if (vertical) setPadding(dp(8), dp(6), dp(8), dp(6)) else setPadding(dp(6), dp(6), dp(6), dp(6))
        } else if (kind == Kind.FIXED) {
            setBackgroundColor(Ui.SURFACE)
            isClickable = true
            if (vertical) setPadding(dp(8), dp(6), dp(8), dp(6)) else setPadding(dp(8), dp(5), dp(8), dp(5))
        } else {
            setBackgroundColor(Ui.BG)
            if (vertical) setPadding(dp(4), 0, dp(4), 0)
        }
        if (vertical) gravity = Gravity.CENTER_HORIZONTAL
        if (vertical && top != null) addView(top, LayoutParams(dp(42), dp(42)).apply { topMargin = dp(2) })
        if (vertical && kind != Kind.PANEL) addView(View(ctx), LayoutParams(1, 0, 1f))
        items.forEachIndexed { i, (icon, label) ->
            val drawable = IconDrawable(icon, Ui.MUTED)
            icons += drawable
            val image = ImageView(ctx).apply { setImageDrawable(drawable) }
            images += image
            val cell = LinearLayout(ctx).apply {
                orientation = VERTICAL
                gravity = Gravity.CENTER
                addView(image, LayoutParams(dp(28), dp(24)))
                addView(TextView(ctx).apply {
                    text = label
                    gravity = Gravity.CENTER
                    maxLines = 1
                    includeFontPadding = false
                    // A long word of another language gets smaller instead of losing its end.
                    setAutoSizeTextTypeUniformWithConfiguration(8, if (crowded) 11 else 12, 1, android.util.TypedValue.COMPLEX_UNIT_SP)
                }, LayoutParams(LayoutParams.MATCH_PARENT, dp(17)).apply { topMargin = dp(if (crowded) 1 else 3); leftMargin = dp(3); rightMargin = dp(3) })
                contentDescription = label
                ripple(this, if (vertical) 20f else 22f)
                setOnClickListener { onSelect(i) }
            }
            cells += cell
            addView(cell, if (vertical) LayoutParams(LayoutParams.MATCH_PARENT, dp(if (crowded) CELL_PANEL else 62)).apply { if (i > 0 && !crowded) topMargin = dp(6) }
                else LayoutParams(0, dp(CELL), 1f).apply { if (i > 0) leftMargin = dp(4) })
        }
        if (vertical && kind != Kind.PANEL) addView(View(ctx), LayoutParams(1, 0, 1f))
    }

    /** Destination [i] in sight, where the rail is longer than its place. */
    fun reveal(i: Int) {
        val c = cells.getOrNull(i) ?: return
        if (c.height > 0) c.requestRectangleOnScreen(android.graphics.Rect(0, -dp(28), c.width, c.height + dp(28)), false)  // clear of the fading edge
    }

    fun mark(sel: Int) {
        val slide = current >= 0
        current = sel
        cells.forEachIndexed { i, cell ->
            val on = i == sel
            icons[i].setColor(if (on) Ui.ACCENT else Ui.MUTED)
            cell.isSelected = on
            (cell.getChildAt(1) as TextView).apply {
                setTextColor(if (on) Ui.TEXT else Ui.MUTED)
                typeface = if (on) Ui.MEDIUM else Ui.REGULAR
            }
        }
        place(slide)
    }

    /** A number on destination [i] ("" = a dot, null = nothing). */
    fun badge(i: Int, text: String?) {
        if (badges[i] == text) return
        badges[i] = text
        invalidate()
    }

    private fun place(animate: Boolean) {
        val c = cells.getOrNull(current) ?: return
        if (c.width > 0) pill.moveTo(c.left.toFloat(), c.top.toFloat(), c.right.toFloat(), c.bottom.toFloat(), animate)
    }

    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        super.onLayout(changed, l, t, r, b)
        if (changed) place(false) else place(true)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        if (fixed) {
            // A line towards the pages.
            val h = dp(1).coerceAtLeast(1).toFloat()
            if (vertical) canvas.drawRect(width - h, 0f, width.toFloat(), height.toFloat(), edge) else canvas.drawRect(0f, 0f, width.toFloat(), h, edge)
        }
        pill.draw(canvas)
    }

    private companion object {
        const val CELL = 58
        const val CELL_PANEL = 50
    }

    override fun dispatchDraw(canvas: Canvas) {
        super.dispatchDraw(canvas)
        badges.forEachIndexed { i, text ->
            if (text == null) return@forEachIndexed
            val x = (cells[i].left + images[i].left).toFloat()
            val y = (cells[i].top + images[i].top).toFloat()
            badgePaint.color = Ui.ACCENT
            if (text.isEmpty()) {
                canvas.drawCircle(x + dp(26), y + dp(3), dp(5).toFloat(), badgePaint)
                return@forEachIndexed
            }
            badgePaint.textSize = 11f * resources.displayMetrics.scaledDensity
            badgePaint.typeface = Ui.MEDIUM
            badgePaint.textAlign = Paint.Align.CENTER
            val h = dp(18).toFloat()
            val w = maxOf(h, badgePaint.measureText(text) + dp(10))
            rect.set(x + dp(17), y - dp(5), x + dp(17) + w, y - dp(5) + h)
            canvas.drawRoundRect(rect, h / 2f, h / 2f, badgePaint)
            badgePaint.color = Ui.ON_ACCENT
            canvas.drawText(text, rect.centerX(), rect.centerY() - (badgePaint.descent() + badgePaint.ascent()) / 2f, badgePaint)
        }
    }
}

/**
 * The list a select opens: over the page, next to its row, with the chosen option marked and a note under the options.
 * Inside an activity it is a view on top of the window (no window of its own: the screen stays full); inside a dialog,
 * whose window is no larger than itself, it is a popup window. One at a time; [close] is what Back does.
 */
object DropDown {
    private var closer: (() -> Unit)? = null
    /** What lies over the screen while a list is open, null = none is (or it is in a window of its own). */
    var layer: View? = null
        private set

    /** Closes the open list. False when there is none. */
    fun close(): Boolean {
        val c = closer ?: return false
        closer = null
        c()
        return true
    }

    /** An option [enabled] says no to is grey; a tap on it calls [onDisabled] (to say why) and the list stays. */
    fun show(anchor: View, options: List<String>, selected: Int, usual: Int = -1, note: String = "",
             enabled: (Int) -> Boolean = { true }, onDisabled: (Int) -> Unit = {}, onPick: (Int) -> Unit) {
        close()
        val ctx = anchor.context
        val d = ctx.resources.displayMetrics.density
        fun dp(v: Int) = (v * d).toInt()
        val ui = UiKit(ctx)
        val list = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        val scroll = android.widget.ScrollView(ctx).apply {
            background = RoundDrawable(Ui.SURFACE_HI, Ui.LINE, d, dp(20).toFloat())
            setPadding(dp(6), dp(6), dp(6), dp(6))
            isVerticalScrollBarEnabled = false
            elevation = dp(12).toFloat()
            outlineProvider = object : ViewOutlineProvider() {
                override fun getOutline(view: View, outline: Outline) = outline.setRoundRect(0, 0, view.width, view.height, dp(20).toFloat())
            }
            clipToOutline = true
            addView(list)
        }
        var chosen: View? = null
        options.forEachIndexed { i, label ->
            val on = i == selected
            val can = enabled(i)
            val row = LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                minimumHeight = dp(46)
                setPadding(dp(12), dp(6), dp(12), dp(6))
                if (on) background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(14).toFloat())
                addView(TextView(ctx).apply {
                    text = label
                    textSize = 15f
                    typeface = if (on) Ui.MEDIUM else Ui.REGULAR
                    setTextColor(if (can) Ui.TEXT else Ui.DIM)
                }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                if (i == usual && !on) addView(TextView(ctx).apply {
                    text = str(R.string.usual)
                    textSize = 12.5f
                    setTextColor(Ui.MUTED)
                    setPadding(dp(10), 0, 0, 0)
                })
                if (on) addView(ImageView(ctx).apply { setImageDrawable(IconDrawable(Icon.CHECK, Ui.ACCENT)) },
                    LinearLayout.LayoutParams(dp(18), dp(18)).apply { leftMargin = dp(10) })
                ui.tappable(this, 14f)
                isSelected = on
                setOnClickListener {
                    if (can) {
                        close()
                        onPick(i)
                        if (!anchor.isAttachedToWindow) (ctx as? TurnedScreen)?.chosenAfterTurn()
                    } else onDisabled(i)
                }
            }
            if (on) chosen = row
            list.addView(row)
        }
        if (note.isNotEmpty()) list.addView(TextView(ctx).apply {
            text = note
            textSize = 13f
            setTextColor(Ui.MUTED)
            setLineSpacing(0f, 1.12f)
            setPadding(dp(12), dp(9), dp(12), dp(8))
        })

        val screen = ctx.resources.displayMetrics
        val wide = minOf(dp(330), screen.widthPixels - dp(24))
        scroll.measure(View.MeasureSpec.makeMeasureSpec(wide, View.MeasureSpec.AT_MOST), View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED))
        val w = scroll.measuredWidth.coerceIn(minOf(dp(216), wide), wide)
        scroll.measure(View.MeasureSpec.makeMeasureSpec(w, View.MeasureSpec.EXACTLY), View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED))
        val full = scroll.measuredHeight
        fun showChosen() = chosen?.let { c -> scroll.post { if (c.bottom > scroll.height - dp(12)) scroll.scrollTo(0, c.top - dp(60)) } }

        val decor = (ctx as? android.app.Activity)?.window?.decorView as? FrameLayout
        if (decor == null || anchor.rootView !== decor) {
            val popup = android.widget.PopupWindow(scroll, w, minOf(full, dp(420), screen.heightPixels / 2), true)
            popup.elevation = dp(12).toFloat()
            popup.setOnDismissListener { closer = null }
            closer = { popup.dismiss() }
            popup.showAsDropDown(anchor, 0, dp(6), Gravity.END)
            showChosen()
            return
        }
        val layer = FrameLayout(ctx)
        var up = false
        /** Under the field, or over it where there is no room; in the middle once a turn of the phone has taken the field away. */
        fun place(): FrameLayout.LayoutParams {
            val room = decor.height - dp(12)
            val h = minOf(full, dp(420), room - dp(12))
            if (!anchor.isAttachedToWindow) return FrameLayout.LayoutParams(minOf(w, decor.width - dp(24)), h, Gravity.CENTER)
            val a = IntArray(2)
            val o = IntArray(2)
            anchor.getLocationInWindow(a)
            decor.getLocationInWindow(o)
            val top = a[1] - o[1]
            val bottom = top + anchor.height
            up = bottom + dp(6) + h > room && top - dp(6) - h >= dp(12)
            val y = minOf(if (up) top - dp(6) - h else bottom + dp(6), room - h).coerceAtLeast(dp(12))
            val x = (a[0] - o[0] + anchor.width - w).coerceIn(dp(12), (decor.width - w - dp(12)).coerceAtLeast(dp(12)))
            return FrameLayout.LayoutParams(w, h).apply { leftMargin = x; topMargin = y }
        }
        val at = place()
        layer.addView(scroll, at)
        layer.onResized { if (this.layer === layer) { scroll.layoutParams = place(); showChosen() } }
        layer.setOnClickListener { close() }
        layer.elevation = dp(24).toFloat()
        layer.outlineProvider = null
        decor.addView(layer, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        this.layer = layer
        val shut = {
            this.layer = null
            layer.isClickable = false
            scroll.animate().alpha(0f).setDuration(Motion.OUT_MS).withEndAction { decor.removeView(layer) }.start()
        }
        closer = shut
        layer.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) {}
            override fun onViewDetachedFromWindow(v: View) { if (closer === shut) { closer = null; this@DropDown.layer = null } }
        })
        scroll.pivotX = w.toFloat()
        scroll.pivotY = if (up) at.height.toFloat() else 0f
        scroll.alpha = 0f
        scroll.scaleX = 0.92f
        scroll.scaleY = 0.92f
        scroll.animate().alpha(1f).scaleX(1f).scaleY(1f).setDuration(170L).setInterpolator(Motion.EASE).start()
        showChosen()
    }
}
