package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.graphics.Outline
import android.view.Gravity
import android.view.View
import android.view.ViewOutlineProvider
import android.view.WindowInsets
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView

/**
 * A list of things to do, slid in from the lower edge over the screen. Like [DropDown] a view on top of the window, not a
 * window of its own (the screen stays full). One at a time; [close] is what Back does.
 */
object Sheet {
    class Item(val icon: Icon, val title: String, val desc: String = "", val danger: Boolean = false, val run: () -> Unit)

    private var closer: (() -> Unit)? = null
    /** What lies over the screen while the sheet is open, null = none is. */
    var layer: View? = null
        private set

    /** Closes the open sheet. False when there is none. */
    fun close(): Boolean {
        val c = closer ?: return false
        closer = null
        c()
        return true
    }

    private fun wide(ctx: Context): Boolean = ctx.resources.configuration.run { screenWidthDp >= 600 }

    fun show(activity: Activity, title: String, items: List<Item>) =
        open(activity) { bottom -> card(activity, title, items, bottom) { item -> close(); item.run() } }

    /**
     * Slides in what [build] makes ([frame]); it is given the height of the system's bar it has to stay clear of. [maxDp]: how
     * wide it may be on a wide screen. [top]: at the upper edge, for a field whose keyboard takes the lower half.
     */
    fun open(activity: Activity, maxDp: Int = 480, top: Boolean = false, build: (Int) -> View) {
        close()
        val decor = activity.window.decorView as FrameLayout
        val d = activity.resources.displayMetrics.density
        fun dp(v: Int) = (v * d).toInt()
        val floating = top || wide(activity)
        val bottom = decor.rootWindowInsets?.getInsets(WindowInsets.Type.navigationBars())?.bottom ?: 0
        val layer = FrameLayout(activity)
        val scrim = View(activity).apply { setBackgroundColor(0x99000000.toInt()); alpha = 0f }
        val card = build(if (floating) 0 else bottom)
        layer.addView(scrim, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        layer.addView(card, lp(activity, bottom, maxDp, top))
        layer.setOnClickListener { close() }
        layer.elevation = dp(24).toFloat()
        layer.outlineProvider = null
        decor.addView(layer, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        this.layer = layer
        // The phone was turned: the same card, with what is typed in it, at its place on the new screen.
        layer.onResized {
            if (this.layer !== layer) return@onResized
            val bar = decor.rootWindowInsets?.getInsets(WindowInsets.Type.navigationBars())?.bottom ?: 0
            val floats = top || wide(activity)
            card.layoutParams = lp(activity, bar, maxDp, top)
            (card as? Card)?.fit(if (floats) 0 else bar, floats)
        }
        val shut = {
            this.layer = null
            layer.setOnClickListener(null)
            layer.isClickable = false
            scrim.animate().alpha(0f).setDuration(180L).start()
            card.animate().translationY(card.height * if (top) -0.4f else 0.4f).alpha(0f).setDuration(180L).withEndAction { decor.removeView(layer) }.start()
        }
        closer = shut
        layer.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) {}
            override fun onViewDetachedFromWindow(v: View) { if (closer === shut) { closer = null; this@Sheet.layer = null } }
        })
        card.visibility = View.INVISIBLE  // until its height is known
        card.post {
            card.visibility = View.VISIBLE
            card.translationY = if (top) -card.height.toFloat() else card.height.toFloat()
            card.animate().translationY(0f).setDuration(Motion.PAGE_MS).setInterpolator(Motion.EASE).start()
            scrim.animate().alpha(1f).setDuration(Motion.PAGE_MS).start()
        }
    }

    /** Where the card lies: the whole lower edge of a phone held upright, a card of its own on a wider screen. */
    fun lp(ctx: Context, bottom: Int, maxDp: Int = 480, top: Boolean = false): FrameLayout.LayoutParams {
        val m = ctx.resources.displayMetrics
        fun dp(v: Int) = (v * m.density).toInt()
        val floating = top || wide(ctx)
        val w = if (floating) minOf(dp(maxDp), m.widthPixels - dp(32)) else FrameLayout.LayoutParams.MATCH_PARENT
        return FrameLayout.LayoutParams(w, FrameLayout.LayoutParams.WRAP_CONTENT, (if (top) Gravity.TOP else Gravity.BOTTOM) or Gravity.CENTER_HORIZONTAL).apply {
            topMargin = dp(16)
            if (floating) bottomMargin = bottom + dp(16)
        }
    }

    fun card(ctx: Context, title: String, items: List<Item>, bottom: Int, onPick: (Item) -> Unit): View {
        val d = ctx.resources.displayMetrics.density
        fun dp(v: Int) = (v * d).toInt()
        val ui = UiKit(ctx)
        val col = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(12), dp(20), dp(12), dp(12))
            addView(TextView(ctx).apply {
                text = title
                setTextColor(Ui.TEXT)
                textSize = 21f
                typeface = Ui.BOLD
                maxLines = 2
                ellipsize = android.text.TextUtils.TruncateAt.END
                setPadding(dp(10), 0, dp(10), dp(8))
            })
        }
        for (item in items) col.addView(LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(64)
            setPadding(dp(10), dp(8), dp(10), dp(8))
            addView(ImageView(ctx).apply {
                setImageDrawable(IconDrawable(item.icon, if (item.danger) Ui.DANGER else Ui.TEXT))
                setPadding(dp(10), dp(10), dp(10), dp(10))
                background = RoundDrawable(if (item.danger) Ui.DANGER_SOFT else Ui.SURFACE_HI, 0, 0f, dp(13).toFloat())
            }, LinearLayout.LayoutParams(dp(42), dp(42)))
            addView(LinearLayout(ctx).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), 0, 0, 0)
                addView(TextView(ctx).apply {
                    text = item.title
                    setTextColor(if (item.danger) Ui.DANGER else Ui.TEXT)
                    textSize = 16f
                    typeface = Ui.MEDIUM
                })
                if (item.desc.isNotEmpty()) addView(TextView(ctx).apply {
                    text = item.desc
                    setTextColor(Ui.MUTED)
                    textSize = 13f
                    setPadding(0, dp(1), 0, 0)
                })
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            ui.tappable(this, 18f)
            setOnClickListener { onPick(item) }
        })
        return frame(ctx, col, bottom)
    }

    private fun column(ctx: Context, title: String, text: String): LinearLayout {
        val d = ctx.resources.displayMetrics.density
        fun dp(v: Int) = (v * d).toInt()
        return LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(20), dp(22), dp(18))
            addView(TextView(ctx).apply {
                this.text = title
                setTextColor(Ui.TEXT)
                textSize = 20f
                typeface = Ui.BOLD
            })
            if (text.isNotEmpty()) addView(UiKit(ctx).body(text, Ui.MUTED, 14f))
        }
    }

    /** A question with its two answers. [danger]: [yes] takes something away for good. */
    fun confirm(activity: Activity, title: String, text: String, yes: String, no: String = str(R.string.cancel), danger: Boolean = false,
                onNo: () -> Unit = {}, onYes: () -> Unit) = open(activity) { bottom ->
        val ui = UiKit(activity)
        frame(activity, column(activity, title, text).apply {
            addView(ui.row(
                ui.ghost(no, Ui.TEXT) { close(); onNo() }.apply { textSize = 15f; minHeight = ui.px(54) },
                ui.primary(yes, if (danger) Ui.DANGER else Ui.ACCENT) { close(); onYes() }), ui.full(this, 10))
        }, bottom)
    }

    /** Asks for one line of text; an empty one is not taken. */
    fun ask(activity: Activity, title: String, value: String, onText: (String) -> Unit) = open(activity, maxDp = 420, top = true) {
        val ui = UiKit(activity)
        val keys = activity.getSystemService(android.view.inputmethod.InputMethodManager::class.java)
        val field = ui.input(value, mono = false).apply {
            textSize = 16f
            isSingleLine = true
            imeOptions = android.view.inputmethod.EditorInfo.IME_ACTION_DONE or android.view.inputmethod.EditorInfo.IME_FLAG_NO_FULLSCREEN
            setSelection(text.length)
        }
        fun leave() {
            keys?.hideSoftInputFromWindow(field.windowToken, 0)
            close()
        }
        fun take() {
            val s = field.text.toString().trim()
            leave()
            if (s.isNotEmpty()) onText(s)
        }
        field.setOnEditorActionListener { _, _, _ -> take(); true }
        field.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) {
                field.postDelayed({ if (field.requestFocus()) keys?.showSoftInput(field, 0) }, Motion.PAGE_MS)
            }
            override fun onViewDetachedFromWindow(v: View) { keys?.hideSoftInputFromWindow(v.windowToken, 0) }
        })
        frame(activity, column(activity, title, "").apply {
            addView(field, ui.full(this, 12))
            addView(ui.row(ui.ghost(str(R.string.cancel), Ui.TEXT) { leave() }.apply { textSize = 15f; minHeight = ui.px(50) },
                ui.primary(str(R.string.save)) { take() }.apply { setPadding(paddingLeft, ui.px(12), paddingRight, ui.px(12)) }), ui.full(this, 6))
        }, 0, floating = true)
    }

    /** The sheet itself around [col]. */
    fun frame(ctx: Context, col: View, bottom: Int, floating: Boolean = wide(ctx)): View = Card(ctx).apply {
        fit(bottom, floating)
        addView(col)
    }

    private class Card(ctx: Context) : ScrollView(ctx) {
        private val radius = (28 * ctx.resources.displayMetrics.density).toInt()
        private var floating = false

        init {
            isVerticalScrollBarEnabled = false
            isClickable = true  // a touch between two rows does not close it
            // On the lower edge only the upper corners are round: the lower ones lie below the edge of the clip.
            outlineProvider = object : ViewOutlineProvider() {
                override fun getOutline(view: View, outline: Outline) =
                    outline.setRoundRect(0, 0, view.width, view.height + if (floating) 0 else radius, radius.toFloat())
            }
            clipToOutline = true
        }

        /** [floating]: a card of its own; otherwise it stands on the lower edge, over the system's bar of [bottom] pixels. */
        fun fit(bottom: Int, floating: Boolean) {
            this.floating = floating
            background = if (floating) RoundDrawable(Ui.SURFACE, 0, 0f, radius.toFloat()) else android.graphics.drawable.ColorDrawable(Ui.SURFACE)
            setPadding(0, 0, 0, bottom)
            invalidateOutline()
        }
    }
}

/** [then] runs after this view has got another size (not at its first one). */
fun View.onResized(then: () -> Unit) = addOnLayoutChangeListener { v, l, t, r, b, ol, ot, or, ob ->
    if (or > ol && ob > ot && (r - l != or - ol || b - t != ob - ot)) v.post { then() }
}
