package com.K1rAQu.Machlator

import android.content.Context
import android.graphics.Canvas
import android.view.Gravity
import android.view.View
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView

// What the launcher's Settings and a game's page are both made of: a list of sections, each a page of its own. Upright the
// list is a page and a section opens over it; on its side the list stays at the left and the section stands beside it.

/** A line of the list: the section's icon, its title and a quiet line ([summary]). [small]: in the list at the left. */
class SectionRow(ctx: Context, ui: UiKit, icon: Icon, title: String, small: Boolean, onClick: () -> Unit) : LinearLayout(ctx) {
    val summary: TextView

    init {
        val d = ctx.resources.displayMetrics.density
        fun dp(v: Int) = (v * d).toInt()
        orientation = HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        minimumHeight = dp(if (small) 54 else 66)
        if (small) setPadding(dp(10), dp(6), dp(10), dp(6)) else setPadding(dp(16), dp(8), dp(12), dp(8))
        val side = dp(if (small) 34 else 40)
        addView(ImageView(ctx).apply {
            setImageDrawable(IconDrawable(icon, Ui.ACCENT))
            val p = dp(if (small) 7 else 9)
            setPadding(p, p, p, p)
            background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(if (small) 11 else 13).toFloat())
        }, LayoutParams(side, side))
        summary = TextView(ctx).apply {
            setTextColor(Ui.MUTED)
            textSize = 12.5f
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            setPadding(0, dp(1), 0, 0)
        }
        addView(LinearLayout(ctx).apply {
            orientation = VERTICAL
            addView(TextView(ctx).apply {
                text = title
                setTextColor(Ui.TEXT)
                textSize = if (small) 14.5f else 16f
                typeface = Ui.MEDIUM
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
            })
            addView(summary)
        }, LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f).apply { leftMargin = dp(if (small) 11 else 14) })
        if (!small) addView(ImageView(ctx).apply { setImageDrawable(IconDrawable(Icon.NEXT, Ui.MUTED)) },
            LayoutParams(dp(18), dp(18)).apply { leftMargin = dp(8) })
        ui.tappable(this, if (small) 18f else 22f)
        setOnClickListener { onClick() }
    }
}

/** The list at the left: [rows] one under another, the highlight sliding to the marked one. */
class SectionSide(ctx: Context, private val rows: List<View>) : LinearLayout(ctx) {
    private val pill = SlidingPill(this, 18 * ctx.resources.displayMetrics.density)
    private var shown = -1

    init {
        orientation = VERTICAL
        setWillNotDraw(false)
        for (r in rows) addView(r, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT).apply {
            topMargin = (2 * ctx.resources.displayMetrics.density).toInt()
        })
    }

    fun mark(i: Int) {
        val slide = shown >= 0
        shown = i
        rows.forEachIndexed { n, r -> r.isSelected = n == i }
        place(slide)
        // Opened from elsewhere, it may lie out of sight.
        rows.getOrNull(i)?.let { r -> r.post { r.requestRectangleOnScreen(android.graphics.Rect(0, 0, r.width, r.height)) } }
    }

    private fun place(animate: Boolean) {
        val r = rows.getOrNull(shown) ?: return
        if (r.width > 0) pill.moveTo(r.left.toFloat(), r.top.toFloat(), r.right.toFloat(), r.bottom.toFloat(), animate)
    }

    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        super.onLayout(changed, l, t, r, b)
        place(false)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        pill.draw(canvas)
    }
}

/** Holds one page at a time. */
class PageHost(ctx: Context) : FrameLayout(ctx) {
    var page: View? = null
        private set

    /** [next] comes in from ([dx], [dy]); what was there fades under it. */
    fun swap(next: View, dx: Int, dy: Int, animate: Boolean) {
        val old = page
        page = next
        for (i in childCount - 1 downTo 0) {
            val v = getChildAt(i)
            if (v !== old || !animate) { v.animate().cancel(); removeView(v) }
        }
        addView(next, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
        if (!animate || old == null) return
        old.animate().cancel()
        old.animate().alpha(0f).setDuration(Motion.OUT_MS).withEndAction { removeView(old) }.start()
        next.alpha = 0f
        next.translationX = dx.toFloat()
        next.translationY = dy.toFloat()
        next.animate().alpha(1f).translationX(0f).translationY(0f).setDuration(Motion.PAGE_MS).setInterpolator(Motion.EASE).start()
    }
}

/** Children side by side, on as many lines as they need. */
class FlowLayout(ctx: Context, private val gap: Int) : android.view.ViewGroup(ctx) {
    private fun flow(width: Int, place: ((View, Int, Int) -> Unit)?): Int {
        var x = 0
        var y = 0
        var line = 0
        for (i in 0 until childCount) {
            val c = getChildAt(i)
            if (c.visibility == View.GONE) continue
            if (x > 0 && x + c.measuredWidth > width) { x = 0; y += line + gap; line = 0 }
            place?.invoke(c, x, y)
            x += c.measuredWidth + gap
            line = maxOf(line, c.measuredHeight)
        }
        return y + line
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val w = MeasureSpec.getSize(widthMeasureSpec) - paddingLeft - paddingRight
        for (i in 0 until childCount) getChildAt(i).measure(MeasureSpec.makeMeasureSpec(w, MeasureSpec.AT_MOST), MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED))
        setMeasuredDimension(MeasureSpec.getSize(widthMeasureSpec), flow(w, null) + paddingTop + paddingBottom)
    }

    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        flow(r - l - paddingLeft - paddingRight) { c, x, y ->
            c.layout(paddingLeft + x, paddingTop + y, paddingLeft + x + c.measuredWidth, paddingTop + y + c.measuredHeight)
        }
    }
}
