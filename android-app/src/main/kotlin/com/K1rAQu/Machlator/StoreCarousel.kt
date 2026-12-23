package com.K1rAQu.Machlator

import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Outline
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.MotionEvent
import android.view.VelocityTracker
import android.view.View
import android.view.ViewConfiguration
import android.view.ViewGroup
import android.view.ViewOutlineProvider
import android.view.animation.PathInterpolator
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import kotlin.math.abs

/**
 * The stores as a ring of cards: the chosen one in the centre with the account on it, its neighbours half hidden at the
 * sides. A swipe, a tap on a neighbour or left / right on a gamepad turns the ring; a tap on the centre is [onCentre].
 */
class StoreCarousel(
    ctx: Context,
    private val stores: List<Store>,
    start: Int,
    private val ui: UiKit,
    /** The chosen store and the way the ring turned: 1 = the card at the right came in. */
    private val onSelect: (Int, Int) -> Unit,
    private val onCentre: (Int) -> Unit,
) : ViewGroup(ctx), PadStop {
    /** [short]: the name at the side. [top], [foot]: the colours the card runs between. */
    class Store(val name: String, val short: String, val top: Int, val foot: Int)

    private val d = resources.displayMetrics.density
    private fun dp(v: Int): Int = (v * d).toInt()
    private val tablet = resources.configuration.smallestScreenWidthDp >= 600
    private val high = dp(if (tablet) 132 else if (ui.landscape) 92 else 124)
    /** How far from the edge the middle of a neighbour stands: on a wide page all of it is there, on a narrow one half. */
    private fun inset(): Float = if (tablet || ui.landscape) cards[0].width * CarouselMath.scale(1f) / 2f else dp(35).toFloat()

    private var place = start.toFloat()
    private var goal = start
    private var anim: ValueAnimator? = null
    private val cards = stores.mapIndexed { i, s -> Card(s).also { c ->
        c.setOnClickListener { if (i == goal) onCentre(i) else turnTo(i) }
        addView(c)
    } }

    /** The store in the centre (or on its way there). */
    val current: Int get() = goal

    private inner class Card(s: Store) : FrameLayout(context) {
        val shade = View(context).apply { setBackgroundColor(0xFF000000.toInt()) }
        // Low cards (a phone on its side) have the button beside the words, not under them.
        private val flat = high < dp(110)
        val line = TextView(context).apply {
            setTextColor(0xD9FFFFFF.toInt())
            textSize = 13f
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            gravity = if (flat) Gravity.START else Gravity.CENTER
        }
        val button = TextView(context).apply {
            setTextColor(0xFF17181C.toInt())
            textSize = 14f
            typeface = Ui.BOLD
            gravity = Gravity.CENTER
            background = RoundDrawable(0xFFFFFFFF.toInt(), 0, 0f, 18 * d)
            setPadding(dp(18), 0, dp(18), 0)
            visibility = View.GONE
        }
        private val name = TextView(context).apply {
            text = s.name
            setTextColor(0xFFFFFFFF.toInt())
            textSize = 24f
            typeface = Ui.BOLD
            maxLines = 1
            gravity = if (flat) Gravity.START else Gravity.CENTER
        }
        val full: View = LinearLayout(context).apply {
            orientation = if (flat) LinearLayout.HORIZONTAL else LinearLayout.VERTICAL
            gravity = Gravity.CENTER
            setPadding(dp(18), 0, dp(18), 0)
            if (flat) {
                addView(LinearLayout(context).apply {
                    orientation = LinearLayout.VERTICAL
                    addView(name)
                    addView(line)
                }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT))
                addView(button, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(36)).apply { leftMargin = dp(20) })
            } else {
                addView(name)
                addView(line)
                addView(button, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(36)).apply { topMargin = dp(8) })
            }
        }
        val short = TextView(context).apply {
            text = s.short
            setTextColor(0xFFFFFFFF.toInt())
            textSize = 17f
            typeface = Ui.BOLD
            gravity = Gravity.CENTER
        }

        init {
            background = GradientDrawable(GradientDrawable.Orientation.TL_BR, intArrayOf(s.foot, s.top))
            outlineProvider = object : ViewOutlineProvider() {
                override fun getOutline(view: View, outline: Outline) = outline.setRoundRect(0, 0, view.width, view.height, 24 * d)
            }
            clipToOutline = true
            val fill = LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT)
            addView(full, fill)
            addView(short, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
            addView(shade, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
            ui.tappable(this, 24f, 0xFFFFFFFF.toInt())
        }
    }

    init {
        clipChildren = false
        clipToPadding = false
        arrange()
    }

    /** What the card of store [i] says: [line] under the name, [button] ("" = none). */
    fun say(i: Int, line: String, button: String) {
        val c = cards[i]
        if (c.line.text.toString() != line) c.line.text = line
        if (c.button.text.toString() != button) c.button.text = button
        c.button.visibility = if (button.isEmpty()) View.GONE else View.VISIBLE
        c.contentDescription = listOf(stores[i].name, line, button).filter { it.isNotEmpty() }.joinToString(". ")
    }

    /** Brings store [i] to the centre the shorter way round. [quiet]: at once and without telling. */
    fun turnTo(i: Int, quiet: Boolean = false) {
        val to = CarouselMath.nearest(i, place, stores.size)
        if (quiet) {
            anim?.cancel()
            goal = i
            place = i.toFloat()
            arrange()
            return
        }
        run(to)
    }

    private fun run(to: Float) {
        val was = goal
        val dir = if (to > place) 1 else -1
        goal = CarouselMath.centre(to, stores.size)
        anim?.cancel()
        val from = place
        if (from != to) anim = ValueAnimator.ofFloat(0f, 1f).apply {
            duration = 420L
            interpolator = TURN
            addUpdateListener {
                place = from + (to - from) * (it.animatedValue as Float)
                arrange()
            }
            start()
        }
        if (goal != was) onSelect(goal, dir)
    }

    private fun side(): Float = (width / 2f - inset()).coerceAtLeast(1f)

    /** How far outwards the name of a neighbour goes to stand in the middle of what is to be seen of its card. */
    private fun shift(): Float {
        val half = cards[0].width / 2f
        val small = half * CarouselMath.scale(1f)
        val covered = (half - (side() - small)).coerceAtLeast(0f)
        val cut = (side() + small - (width / 2f + dp(16))).coerceAtLeast(0f)
        return (covered - cut) / 2f
    }

    private fun arrange() {
        val side = side()
        val shift = shift()
        cards.forEachIndexed { i, c ->
            val o = CarouselMath.offset(i, place, stores.size)
            c.translationX = CarouselMath.x(o) * side
            c.short.translationX = CarouselMath.x(o) * shift
            val s = CarouselMath.scale(o)
            c.scaleX = s
            c.scaleY = s
            c.shade.alpha = CarouselMath.shade(o)
            c.full.alpha = CarouselMath.full(o)
            c.short.alpha = CarouselMath.short(o)
            // The nearer the centre, the further in front.
            c.elevation = (1.6f - abs(o)) * 6 * d
        }
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val w = MeasureSpec.getSize(widthMeasureSpec)
        val card = MeasureSpec.makeMeasureSpec(minOf((w * 0.62f).toInt(), dp(360)), MeasureSpec.EXACTLY)
        for (c in cards) c.measure(card, MeasureSpec.makeMeasureSpec(high, MeasureSpec.EXACTLY))
        setMeasuredDimension(w, high)
    }

    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        for (c in cards) {
            val x = (r - l - c.measuredWidth) / 2
            c.layout(x, 0, x + c.measuredWidth, high)
        }
        arrange()
    }

    // ---- the finger

    private val slop = ViewConfiguration.get(ctx).scaledTouchSlop
    private var downX = 0f
    private var downY = 0f
    private var from = 0f
    private var dragging = false
    private var speed: VelocityTracker? = null

    /** How far a finger goes for one card. */
    private fun step(): Float = side() / 0.55f

    private fun drags(e: MotionEvent): Boolean {
        if (dragging) return true
        val dx = e.x - downX
        if (abs(dx) <= slop || abs(dx) < abs(e.y - downY)) return false
        dragging = true
        downX = e.x
        from = place
        anim?.cancel()
        parent?.requestDisallowInterceptTouchEvent(true)
        return true
    }

    private fun down(e: MotionEvent) {
        downX = e.x
        downY = e.y
        dragging = false
        speed?.recycle()
        speed = VelocityTracker.obtain().apply { addMovement(e) }
    }

    override fun onInterceptTouchEvent(e: MotionEvent): Boolean = when (e.actionMasked) {
        MotionEvent.ACTION_DOWN -> { down(e); false }
        MotionEvent.ACTION_MOVE -> { speed?.addMovement(e); drags(e) }
        else -> false
    }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        speed?.addMovement(e)
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> down(e)
            MotionEvent.ACTION_MOVE -> if (drags(e)) {
                place = from - ((e.x - downX) / step()).coerceIn(-1f, 1f)
                arrange()
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (dragging) {
                    val v = speed?.let { it.computeCurrentVelocity(1000); it.xVelocity } ?: 0f
                    val home = CarouselMath.nearest(goal, from, stores.size)
                    val moved = if (e.actionMasked == MotionEvent.ACTION_CANCEL) 0f else (e.x - downX) / step()
                    run(CarouselMath.settle(home, moved, v / step()))
                }
                dragging = false
                speed?.recycle()
                speed = null
            }
        }
        return true
    }

    // ---- the gamepad: one stop, left and right turn the ring

    override fun padView(): View = cards[goal]
    override fun padPress() { cards[goal].performClick() }
    override fun padArrow(dx: Int): Boolean {
        turn(dx)
        return true
    }

    /** One card further ([by] 1: the one at the right comes in). */
    fun turn(by: Int) = run(CarouselMath.nearest(goal, place, stores.size) + by)

    private companion object {
        val TURN = PathInterpolator(0.3f, 0f, 0.1f, 1f)
    }
}
