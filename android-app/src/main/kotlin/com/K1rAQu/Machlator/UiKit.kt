package com.K1rAQu.Machlator

import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Canvas
import android.graphics.ColorFilter
import android.graphics.Paint
import android.graphics.PixelFormat
import android.graphics.RectF
import android.graphics.drawable.Drawable
import android.graphics.drawable.StateListDrawable
import android.text.InputType
import android.view.Gravity
import android.view.View
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.Switch
import android.widget.TextView

/** A rounded rectangle: fill, optional outline. The shape of every card and control. */
class RoundDrawable(
    private val fill: Int,
    private val stroke: Int = 0,
    private val strokeWidth: Float = 0f,
    val radius: Float,
) : Drawable() {
    private val rect = RectF()
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL; color = fill }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE; color = stroke; this.strokeWidth = this@RoundDrawable.strokeWidth
    }

    override fun draw(canvas: Canvas) {
        val h = strokeWidth / 2f
        rect.set(bounds.left + h, bounds.top + h, bounds.right - h, bounds.bottom - h)
        val r = radius.coerceAtMost(minOf(rect.width(), rect.height()) / 2f)
        if ((fill ushr 24) != 0) canvas.drawRoundRect(rect, r, r, fillPaint)
        if (strokeWidth > 0f && (stroke ushr 24) != 0) canvas.drawRoundRect(rect, r, r, strokePaint)
    }

    override fun setAlpha(alpha: Int) {
        fillPaint.alpha = alpha; strokePaint.alpha = alpha
    }

    override fun setColorFilter(colorFilter: ColorFilter?) {
        fillPaint.colorFilter = colorFilter; strokePaint.colorFilter = colorFilter
    }

    @Deprecated("Deprecated in Java")
    override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
}

/**
 * A rounded bar with a block sliding back and forth: something is being done and there is no number to show for it.
 * It moves only while it is on screen.
 */
class BusyBar(ctx: Context, private val color: Int = Ui.ACCENT) : View(ctx) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rect = RectF()

    override fun onDraw(canvas: Canvas) {
        val w = width.toFloat()
        val h = height.toFloat()
        val r = h / 2f
        paint.color = Ui.SURFACE_HI
        rect.set(0f, 0f, w, h)
        canvas.drawRoundRect(rect, r, r, paint)
        // A block a quarter of the bar wide, there and back in 1.6 s (the same pace as the start screen's bar).
        val t = (android.os.SystemClock.uptimeMillis() % 1600L) / 1600f
        val p = if (t < 0.5f) t * 2f else 2f - t * 2f
        val bw = w * 0.25f
        val x = (w - bw) * (p * p * (3f - 2f * p))
        paint.color = color
        rect.set(x, 0f, x + bw, h)
        canvas.drawRoundRect(rect, r, r, paint)
        if (isShown) postInvalidateOnAnimation()
    }
}

/**
 * The widgets every screen is made of.
 *
 * [touch]: the screen is used with a thumb over a running game (the in-game overlay): every control that takes a
 * touch is at least about 48 dp high. The launcher's screens, read at arm's length and scrolled, keep the denser sizes.
 */
class UiKit(private val ctx: Context, private val touch: Boolean = false, private val oncePerPress: Boolean = false) {
    private companion object {
        /** How long a launcher button ignores further taps after it acted (see [once]). */
        const val ONCE_MS = 500L
        /** How long a page of a screen takes to come in when its tab is chosen (see [showPage]). */
        const val PAGE_MS = Motion.PAGE_MS
        /** Room around the rail of destinations, dp. */
        const val NAV_EDGE = 10
    }

    private fun dp(v: Int) = (v * ctx.resources.displayMetrics.density).toInt()
    private fun dpf(v: Float) = v * ctx.resources.displayMetrics.density

    /** A vertical padding: [dense] in the launcher, [roomy] where [touch] asks for larger targets. */
    private fun pad(dense: Int, roomy: Int) = dp(if (touch) roomy else dense)

    /** A card. [accent] is kept for callers that group cards by colour; the card itself is neutral. */
    @Suppress("UNUSED_PARAMETER")
    fun panel(accent: Int = Ui.ACCENT): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.SURFACE, 0, 0f, dpf(22f))
        setPadding(dp(18), dp(16), dp(18), dp(18))
    }

    fun px(v: Int): Int = dp(v)

    /** A quiet explanation under a card. */
    fun note(text: String): View {
        val (short, rest) = GameOption.split(text)
        if (rest.isEmpty() || short.isEmpty()) return body(text, Ui.MUTED, 13f).apply { setPadding(dp(4), 0, dp(4), dp(12)) }
        return LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(4), 0, dp(4), dp(12))
            val quiet = body(short, Ui.MUTED, 13f).apply { setPadding(0, 0, 0, 0) }
            addView(quiet)
            addView(more(quiet, text), LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        }
    }

    /** The quiet title over a card. [first]: at the top of a page, without the room above. */
    fun section(text: String, first: Boolean = false): TextView = TextView(ctx).apply {
        this.text = text
        setTextColor(Ui.MUTED)
        textSize = 14f
        typeface = Ui.MEDIUM
        setPadding(dp(4), dp(if (first) 4 else 8), dp(4), dp(8))
    }

    /** A card of rows ([toggle], [choice]...) with a hairline between them. */
    fun rows(vararg views: View): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.SURFACE, 0, 0f, dpf(22f))
        setPadding(dp(18), dp(4), dp(18), dp(4))
        views.forEachIndexed { i, v ->
            if (i > 0) addView(View(ctx).apply { setBackgroundColor(Ui.LINE) },
                LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(1).coerceAtLeast(1)))
            addView(v, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        }
    }

    /** The line between two rows of a card. */
    fun hairline(): View = View(ctx).apply {
        setBackgroundColor(Ui.LINE)
        layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(1).coerceAtLeast(1))
    }

    /** The title of a row with its quiet line under it. */
    private fun rowTexts(title: String, desc: String, color: Int = Ui.TEXT): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        addView(TextView(ctx).apply {
            text = title
            setTextColor(color)
            textSize = 15.5f
            typeface = Ui.MEDIUM
        })
        if (desc.isEmpty()) return@apply
        // A long explanation: its first sentence, the rest on request, as on the page of a game.
        val (short, rest) = GameOption.split(desc)
        val quiet = TextView(ctx).apply {
            text = short
            visibility = if (short.isEmpty()) View.GONE else View.VISIBLE
            setTextColor(Ui.MUTED)
            textSize = 13f
            setLineSpacing(0f, 1.12f)
            setPadding(0, dp(2), dp(10), 0)
        }
        addView(quiet)
        if (rest.isNotEmpty()) addView(more(quiet, desc), LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT))
    }

    /** "More" under [quiet]: puts [all] of the text into it and goes. */
    private fun more(quiet: TextView, all: String) = TextView(ctx).apply {
        text = str(R.string.more)
        setTextColor(Ui.ACCENT)
        textSize = 13f
        typeface = Ui.MEDIUM
        setPadding(0, dp(3), dp(16), dp(3))
        setOnClickListener {
            quiet.text = all
            quiet.visibility = View.VISIBLE
            visibility = View.GONE
        }
    }

    /**
     * One-of-N choice as a row: the title at the left, the chosen option at the right; a tap anywhere on the row opens
     * the list over the page ([DropDown]). [usual]: the option marked as the usual one (-1 = none). Returns the row and
     * a function that moves the selection without calling [onSelect].
     */
    fun choice(title: String, desc: String, options: List<String>, selected: Int, usual: Int = -1, note: String = "",
               onSelect: (Int) -> Unit): Pair<LinearLayout, (Int) -> Unit> {
        var current = selected
        val value = TextView(ctx).apply {
            text = options.getOrNull(current) ?: ""
            setTextColor(Ui.MUTED)
            textSize = 14f
            maxLines = 4
            ellipsize = android.text.TextUtils.TruncateAt.END
            gravity = Gravity.END
            maxWidth = dp(170)
        }
        val field = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(value)
            addView(android.widget.ImageView(ctx).apply { setImageDrawable(IconDrawable(Icon.DOWN, Ui.MUTED)) },
                LinearLayout.LayoutParams(dp(18), dp(18)).apply { leftMargin = dp(6) })
        }
        val row = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(12), 0, dp(12))
            minimumHeight = dp(56)
            addView(rowTexts(title, desc), LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(field)
            tappable(this, 12f)
            setOnClickListener {
                DropDown.show(field, options, current, usual, note) { i ->
                    if (i == current) return@show
                    current = i
                    value.text = options[i]
                    onSelect(i)
                }
            }
        }
        return row to { i: Int -> current = i; value.text = options.getOrNull(i) ?: "" }
    }

    /**
     * A row that does something or only says something ([onClick] null): the title, a quiet line and at the right what it
     * stands at ([value]) and an arrow. [color]: that of the title.
     */
    fun action(title: String, desc: String, value: String = "", color: Int = Ui.TEXT, valueColor: Int = Ui.MUTED, onClick: (() -> Unit)?): LinearLayout =
        LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(12), 0, dp(12))
            minimumHeight = dp(56)
            addView(rowTexts(title, desc, color), LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (value.isNotEmpty()) addView(TextView(ctx).apply {
                text = value
                setTextColor(valueColor)
                textSize = 14f
                gravity = Gravity.END
                maxWidth = dp(170)
                setPadding(dp(10), 0, 0, 0)
            })
            if (onClick != null) {
                addView(android.widget.ImageView(ctx).apply { setImageDrawable(IconDrawable(Icon.NEXT, Ui.MUTED)) },
                    LinearLayout.LayoutParams(dp(18), dp(18)).apply { leftMargin = dp(8) })
                tappable(this, 12f)
                once(this, onClick)
            }
        }

    fun panelLp(): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            .apply { bottomMargin = dp(12) }

    /** A card's title. [index] and [tag] (the old numbering and corner codes) are not shown. */
    @Suppress("UNUSED_PARAMETER")
    fun header(index: String, title: String, tag: String = ""): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, 0, 0, dp(10))
        addView(TextView(ctx).apply {
            text = title
            setTextColor(Ui.TEXT)
            textSize = 17f
            typeface = Ui.BOLD
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
    }

    /** The caption above a control. */
    fun label(text: String, color: Int = Ui.MUTED, size: Float = 12.5f, top: Int = 10): TextView =
        TextView(ctx).apply {
            this.text = text
            setTextColor(color)
            textSize = size.coerceAtLeast(12.5f)
            typeface = Ui.MEDIUM
            setPadding(0, dp(top), 0, dp(6))
        }

    fun body(text: String, color: Int = Ui.MUTED, size: Float = 13f): TextView = TextView(ctx).apply {
        this.text = text
        setTextColor(color)
        textSize = size.coerceAtLeast(12f)
        setLineSpacing(0f, 1.15f)
        setPadding(0, dp(4), 0, 0)
    }

    private fun states(normal: Drawable, pressed: Drawable, radius: Float): StateListDrawable = StateListDrawable().apply {
        addState(intArrayOf(android.R.attr.state_pressed), pressed)
        addState(intArrayOf(-android.R.attr.state_enabled), RoundDrawable(Ui.SURFACE_HI, 0, 0f, radius))
        addState(intArrayOf(), normal)
    }

    /**
     * Makes a view that acts on a tap answer the finger at once: a soft ripple in its own rounded shape, drawn over
     * it ([radiusDp] = the corner radius of its background). Cards, rows and the destinations of a bar had no pressed
     * look at all: a tap on a game's card showed nothing until the next screen had been built, and read as a missed
     * tap (user, 2026-12-13). The ripple runs on the render thread, so it moves even while this thread builds a page.
     */
    fun tappable(v: View, radiusDp: Float, color: Int = Ui.TEXT) {
        v.foreground = android.graphics.drawable.RippleDrawable(
            ColorStateList.valueOf(Ui.alpha(color, 0x24)), null, RoundDrawable(0xFFFFFFFF.toInt(), 0, 0f, dpf(radiusDp)))
    }

    /**
     * Shows [shown] among the pages of a screen and hides the others. [animate]: the page that was there fades out and
     * the new one comes in from the side it lies on ([dir]: 1 = further along the bar of destinations, -1 = before),
     * from below or above where the destinations stand in a rail. Not animated: the first page of a screen that opens.
     */
    fun showPage(pages: List<View?>, shown: View, animate: Boolean, dir: Int = 1) {
        for (p in pages) {
            if (p == null || p === shown || p.visibility != View.VISIBLE) continue
            val fading = p.alpha < 1f
            p.animate().cancel()
            if (animate && !fading) p.animate().alpha(0f).setDuration(Motion.OUT_MS).withEndAction { p.visibility = View.GONE }.start()
            else p.visibility = View.GONE
        }
        val was = shown.visibility == View.VISIBLE && shown.alpha == 1f
        shown.animate().cancel()
        shown.visibility = View.VISIBLE
        if (!animate || was) {
            shown.alpha = 1f
            shown.translationX = 0f
            shown.translationY = 0f
            return
        }
        shown.alpha = 0f
        shown.translationX = if (landscape) 0f else dpf(30f) * dir
        shown.translationY = if (landscape) dpf(20f) * dir else 0f
        shown.animate().alpha(1f).translationX(0f).translationY(0f).setDuration(PAGE_MS).setInterpolator(Motion.EASE).withEndAction(null).start()
    }

    /**
     * A window of the launcher's own over a screen: [content] (as a rule a [panel]) centred, at most 460 dp wide,
     * nothing of the system's dialog look around it. [cancelable]: Back and a touch outside close it.
     */
    fun dialog(activity: android.app.Activity, content: View, cancelable: Boolean = true): android.app.Dialog =
        android.app.Dialog(activity).apply {
            setOwnerActivity(activity)
            requestWindowFeature(android.view.Window.FEATURE_NO_TITLE)
            setContentView(android.widget.FrameLayout(activity).apply {
                setPadding(dp(16), dp(16), dp(16), dp(16))
                addView(content, android.widget.FrameLayout.LayoutParams(android.view.ViewGroup.LayoutParams.MATCH_PARENT,
                    android.view.ViewGroup.LayoutParams.WRAP_CONTENT))
            })
            window?.apply {
                setBackgroundDrawable(android.graphics.drawable.ColorDrawable(android.graphics.Color.TRANSPARENT))
                setGravity(Gravity.CENTER)
            }
            WindowWidths.fit(activity, this, 460)
            setCancelable(cancelable)
            setCanceledOnTouchOutside(cancelable)
            // Over a running game the gamepad is the game's: only the launcher's windows are walked with it.
            if (oncePerPress) window?.let { PadNav.watch(it, activity) }
        }

    /**
     * A window that only says what is being done and takes every touch until it is over: [title], a line under it and
     * a moving bar; with [onCancel] a "Cancel" button (Back does the same). Close it with dismiss().
     */
    fun busyDialog(activity: android.app.Activity, title: String, detail: String, onCancel: (() -> Unit)? = null): android.app.Dialog {
        val box = panel()
        box.addView(header("", title))
        if (detail.isNotEmpty()) box.addView(body(detail, Ui.MUTED, 13.5f).apply { setPadding(0, 0, 0, 0) })
        box.addView(BusyBar(ctx), LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(6)).apply { topMargin = dp(16) })
        val d = dialog(activity, box, cancelable = onCancel != null)
        if (onCancel != null) {
            box.addView(ghost(str(R.string.cancel), Ui.MUTED) { d.cancel() }, full(View(ctx), 16))
            d.setOnCancelListener { onCancel() }
        }
        return d
    }

    /**
     * A button's action, once per press. In the launcher a button opens a window, starts a game or an installation:
     * a second tap that lands before the first one shows its result (a double tap, a slow phone) used to do the
     * thing twice (two windows, the game started twice). With [oncePerPress] (the launcher's screens) the same button
     * is deaf for [ONCE_MS] after it acted. Over the game (the panel, the layout editor) taps are deliberate and often
     * repeated (a size stepped up, undo, a switch tried): nothing is dropped there.
     */
    fun once(v: View, onClick: () -> Unit) {
        if (!oncePerPress) {
            v.setOnClickListener { onClick() }
            return
        }
        var last = 0L
        v.setOnClickListener {
            val now = android.os.SystemClock.elapsedRealtime()
            if (now - last >= ONCE_MS) {
                last = now
                onClick()
            }
        }
    }

    /** The main action of a screen: filled with the accent (or [color]). */
    fun primary(text: String, color: Int = Ui.ACCENT, onClick: () -> Unit): Button = Button(ctx).apply {
        this.text = text
        setTextColor(Ui.onColor(color))
        textSize = 16f
        typeface = Ui.MEDIUM
        isAllCaps = false
        stateListAnimator = null
        background = states(
            RoundDrawable(color, 0, 0f, dpf(18f)),
            RoundDrawable(Ui.alpha(color, 0xB8), 0, 0f, dpf(18f)),
            dpf(18f),
        )
        setPadding(dp(18), dp(16), dp(18), dp(16))
        if (color == Ui.ACCENT) tag = PadNav.FIRST
        once(this, onClick)
    }

    /** A secondary action: a tonal button whose label carries [color]. */
    fun ghost(text: String, color: Int = Ui.ACCENT, onClick: () -> Unit): Button = Button(ctx).apply {
        this.text = text
        setTextColor(color)
        textSize = 13.5f
        typeface = Ui.MEDIUM
        isAllCaps = false
        stateListAnimator = null
        minHeight = 0
        minimumHeight = 0
        background = states(
            RoundDrawable(Ui.SURFACE_HI, 0, 0f, dpf(14f)),
            RoundDrawable(Ui.alpha(color, 0x33), 0, 0f, dpf(14f)),
            dpf(14f),
        )
        val side = dp(if (ctx.resources.configuration.screenWidthDp < 360) 6 else 12)
        setPadding(side, pad(12, 15), side, pad(12, 15))
        once(this, onClick)
    }

    /**
     * An action that must not happen by a stray touch (quit the game, reset or delete a layout): the first tap turns
     * the button into [confirmText] for three seconds, a second tap within them runs [onConfirm].
     */
    fun confirmButton(text: String, confirmText: String, color: Int = Ui.DANGER, onConfirm: () -> Unit): Button {
        val confirm = ConfirmTap()
        lateinit var b: Button
        val restore = Runnable { b.text = text }
        b = ghost(text, color) {
            b.removeCallbacks(restore)
            if (confirm.tap(android.os.SystemClock.elapsedRealtime())) {
                b.text = text
                onConfirm()
            } else {
                b.text = confirmText
                b.postDelayed(restore, 3000L)
            }
        }
        return b
    }

    /**
     * A card of one setting inside a page: its title, a quiet mark beside it ([tag], e.g. "after a restart"), then
     * whatever the caller adds. Use [cardLp] to put it on the page.
     */
    fun card(title: String, tag: String = ""): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.SURFACE, 0, 0f, dpf(18f))
        setPadding(dp(14), dp(12), dp(14), dp(14))
        if (title.isNotEmpty() || tag.isNotEmpty()) addView(LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, 0, 0, dp(4))
            addView(TextView(ctx).apply {
                text = title
                setTextColor(Ui.TEXT)
                textSize = 15.5f
                typeface = Ui.BOLD
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (tag.isNotEmpty()) addView(pill(tag), LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT).apply { leftMargin = dp(8) })
        })
    }

    fun cardLp(): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            .apply { bottomMargin = dp(10) }

    /**
     * Something folded under a line that says what it is: a tap on the line unfolds [content] and folds it again.
     * [quiet]: the line is a small link under a control (a long explanation); otherwise it is a row of its own (a
     * block of the debug page). [onToggle] lets the screen remember what was left open.
     */
    fun fold(title: String, content: View, open: Boolean = false, quiet: Boolean = false, onToggle: (Boolean) -> Unit = {}): LinearLayout {
        val chevron = TextView(ctx).apply {
            setTextColor(Ui.MUTED)
            textSize = if (quiet) 12.5f else 15f
        }
        fun paint(on: Boolean) {
            content.visibility = if (on) View.VISIBLE else View.GONE
            chevron.text = if (on) "▴" else "▾"
        }
        val head = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(if (quiet) 44 else 48)
            addView(TextView(ctx).apply {
                text = title
                setTextColor(if (quiet) Ui.MUTED else Ui.TEXT)
                textSize = if (quiet) 12.5f else 15.5f
                typeface = if (quiet) Ui.MEDIUM else Ui.BOLD
            }, if (quiet) LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT)
                .apply { rightMargin = dp(6) }
            else LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(chevron)
            isClickable = true
            tappable(this, 10f)
            setOnClickListener {
                val on = content.visibility != View.VISIBLE
                paint(on)
                onToggle(on)
            }
        }
        paint(open)
        return LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            addView(head)
            addView(content)
        }
    }

    /** A long explanation of a setting, folded under "More" so the page stays short. */
    fun help(text: String, open: Boolean = false, onToggle: (Boolean) -> Unit = {}): LinearLayout =
        fold(str(R.string.more), body(text, Ui.MUTED, 12.5f).apply { setPadding(0, 0, 0, dp(2)) }, open, quiet = true, onToggle = onToggle)

    fun row(vararg views: View, gap: Int = 8): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.HORIZONTAL
        setPadding(0, dp(8), 0, 0)
        views.forEachIndexed { i, v ->
            addView(v, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                if (i > 0) leftMargin = dp(gap)
            })
        }
    }

    @Suppress("UNUSED_PARAMETER")
    fun full(v: View, top: Int = 8): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            .apply { topMargin = dp(top) }

    fun input(value: String, mono: Boolean = true): EditText = EditText(ctx).apply {
        setText(value)
        setTextColor(Ui.TEXT)
        setHintTextColor(Ui.DIM)
        textSize = 13f
        if (mono) typeface = Ui.MONO
        inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        background = RoundDrawable(Ui.BG_DEEP, Ui.LINE, dpf(1f), dpf(12f))
        setPadding(dp(14), dp(12), dp(14), dp(12))
    }

    private val checkTint = ColorStateList(
        arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()),
        intArrayOf(Ui.ACCENT, Ui.DIM),
    )

    /** Title + description + switch on the right. */
    fun toggle(title: String, desc: String, checked: Boolean, onChange: (Boolean) -> Unit): Pair<LinearLayout, Switch> {
        val sw = launcherSwitch(ctx).apply {
            isChecked = checked
            setOnCheckedChangeListener { _, v -> onChange(v) }
        }
        val texts = rowTexts(title, desc)
        val row = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(10), 0, dp(10))
            if (touch) minimumHeight = dp(52)
            addView(texts, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(sw)
            tappable(this, 10f)
            setOnClickListener { sw.toggle() }
        }
        return row to sw
    }

    fun check(title: String, desc: String, checked: Boolean, onChange: (Boolean) -> Unit): CheckBox =
        CheckBox(ctx).apply {
            text = if (desc.isEmpty()) title else "$title\n$desc"
            setTextColor(Ui.TEXT)
            textSize = 13f
            buttonTintList = checkTint
            isChecked = checked
            setPadding(dp(6), dp(5), 0, dp(5))
            setOnCheckedChangeListener { _, v -> onChange(v) }
        }

    /** A key / value line. */
    fun stat(key: String, value: String, valueColor: Int): LinearLayout = LinearLayout(ctx).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, dp(5), 0, dp(5))
        addView(TextView(ctx).apply {
            text = key
            setTextColor(Ui.MUTED)
            textSize = 13.5f
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        addView(TextView(ctx).apply {
            text = value
            setTextColor(valueColor)
            textSize = 13.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.END
        })
    }

    private fun paintCell(c: TextView, on: Boolean, accent: Int, radius: Float) {
        c.setTextColor(if (on) Ui.onColor(accent) else Ui.MUTED)
        c.background = RoundDrawable(if (on) accent else Ui.SURFACE_HI, 0, 0f, radius)
    }

    /**
     * Grid of independent on/off cells (several may be on). [isOn] reads the state, [onToggle] is called for a tapped
     * cell (it may refuse the change); the grid repaints from [isOn] afterwards. Returns the grid and a repaint
     * function for state changed elsewhere.
     */
    @Suppress("UNUSED_PARAMETER")
    fun chips(
        labels: List<String>,
        columns: Int,
        accent: Int = Ui.ACCENT2,
        isOn: (Int) -> Boolean,
        onToggle: (Int) -> Unit,
    ): Pair<LinearLayout, () -> Unit> {
        val cells = ArrayList<TextView>()
        fun paint() = cells.forEachIndexed { i, c -> paintCell(c, isOn(i), Ui.ACCENT, dpf(10f)) }
        val grid = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        var row: LinearLayout? = null
        labels.forEachIndexed { i, label ->
            if (i % columns == 0) {
                row = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL }
                grid.addView(row, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT).apply { if (i > 0) topMargin = dp(6) })
            }
            val cell = TextView(ctx).apply {
                text = label
                textSize = 12f
                typeface = Ui.MEDIUM
                gravity = Gravity.CENTER
                setPadding(dp(2), pad(9, 12), dp(2), pad(9, 12))
                setOnClickListener { onToggle(i); paint() }
            }
            cells += cell
            row?.addView(cell, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                if (i % columns > 0) leftMargin = dp(6)
            })
        }
        // Keep the last row's cells as wide as the others.
        val rest = labels.size % columns
        if (rest != 0) {
            repeat(columns - rest) {
                row?.addView(View(ctx), LinearLayout.LayoutParams(0, 1, 1f).apply { leftMargin = dp(6) })
            }
        }
        paint()
        return grid to { paint() }
    }

    /** A row of colour dots, one of them ringed as chosen. Returns the row and a function that moves the ring. */
    fun swatches(colors: List<Int>, selected: Int, onSelect: (Int) -> Unit): Pair<LinearLayout, (Int) -> Unit> {
        val cells = ArrayList<View>()
        fun paint(sel: Int) = cells.forEachIndexed { i, c ->
            c.background = RoundDrawable(colors[i], if (i == sel) Ui.TEXT else 0, if (i == sel) dpf(2.5f) else 0f, dpf(20f))
        }
        val row = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL }
        colors.forEachIndexed { i, _ ->
            val cell = View(ctx).apply { setOnClickListener { paint(i); onSelect(i) } }
            cells += cell
            row.addView(cell, LinearLayout.LayoutParams(dp(30), dp(30)).apply { if (i > 0) leftMargin = dp(8) })
        }
        paint(selected)
        return row to { sel: Int -> paint(sel) }
    }

    /**
     * A caption with the value on the right, over a seek bar. [format] turns the value into its text; [onChange] gets
     * every value while the thumb moves (fromUser only), [onDone] the final one when it is released. The thumb moves
     * in [step]s: values are min, min + step, ... (a stored value in between shows as the step below it). The bar's
     * own progress is the step index: use [sliderProgress] to set it from a value.
     */
    fun slider(
        title: String,
        min: Int,
        max: Int,
        value: Int,
        format: (Int) -> String,
        onChange: (Int) -> Unit,
        onDone: (Int) -> Unit = {},
        step: Int = 1,
    ): Pair<LinearLayout, SeekBar> {
        val st = step.coerceAtLeast(1)
        val shown = min + sliderProgress(value, min, max, st) * st
        val valueText = TextView(ctx).apply {
            text = format(shown)
            setTextColor(Ui.TEXT)
            textSize = 13.5f
            typeface = Ui.MEDIUM
        }
        val bar = seekBar(min, max, value, st, onDone) { v, fromUser ->
            valueText.text = format(v)
            if (fromUser) onChange(v)
        }
        val box = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            addView(LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL
                setPadding(0, dp(12), 0, dp(2))
                addView(TextView(ctx).apply {
                    text = title
                    setTextColor(Ui.TEXT)
                    textSize = 14.5f
                    typeface = Ui.MEDIUM
                }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                addView(valueText)
            })
            addView(bar, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT))
        }
        return box to bar
    }

    /** The bar of a [slider] alone. [onMove]: every value and whether the finger set it; [onDone]: the finger left. */
    fun seekBar(min: Int, max: Int, value: Int, step: Int, onDone: (Int) -> Unit, onMove: (Int, Boolean) -> Unit): SeekBar = StepBar(ctx).apply {
        done = { onDone(min + progress * step) }
        this.max = (max - min) / step
        progress = sliderProgress(value, min, max, step)
        progressTintList = ColorStateList.valueOf(Ui.ACCENT)
        thumbTintList = ColorStateList.valueOf(Ui.ACCENT)
        progressBackgroundTintList = ColorStateList.valueOf(Ui.MUTED)
        // The bar itself is thin: the padding makes the strip that takes the thumb tall enough to hit. At the sides it is as
        // much as the thumb reaches over the ends, so the bar begins under the first letter of its title.
        val end = dp(7)
        if (touch) setPadding(end, dp(12), end, dp(12)) else setPadding(end, paddingTop, end, paddingBottom)
        setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(sb: SeekBar, progress: Int, fromUser: Boolean) = onMove(min + progress * step, fromUser)
            override fun onStartTrackingTouch(sb: SeekBar) {}
            override fun onStopTrackingTouch(sb: SeekBar) { onDone(min + sb.progress * step) }
        })
    }

    /** SeekBar position of [value] for a [slider] of the same min / max / step. */
    fun sliderProgress(value: Int, min: Int, max: Int, step: Int = 1): Int {
        val st = step.coerceAtLeast(1)
        return ((value - min) / st).coerceIn(0, (max - min) / st)
    }

    fun divider(): View = View(ctx).apply {
        setBackgroundColor(Ui.LINE)
        layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(1)).apply {
            topMargin = dp(10); bottomMargin = dp(6)
        }
    }

    // ---- pieces shared by the launcher's screens ---------------------------------------------------------------------

    /** The large title at the top of a screen, with a quiet line under it. */
    fun screenTitle(title: String, subtitle: String = "", compact: Boolean = false): LinearLayout = LinearLayout(ctx).apply {
        // Compact (landscape, where height is scarce): one line, the quiet text beside the title.
        orientation = if (compact) LinearLayout.HORIZONTAL else LinearLayout.VERTICAL
        if (compact) gravity = Gravity.BOTTOM
        addView(TextView(ctx).apply {
            text = title
            setTextColor(Ui.TEXT)
            textSize = if (compact) 20f else 28f
            typeface = Ui.BOLD
            maxLines = if (compact) 1 else 2
        })
        if (subtitle.isNotEmpty()) addView(TextView(ctx).apply {
            text = subtitle
            setTextColor(Ui.MUTED)
            textSize = 13f
            maxLines = if (compact) 1 else 3
            ellipsize = android.text.TextUtils.TruncateAt.END
            setPadding(if (compact) dp(12) else 0, dp(2), 0, if (compact) dp(2) else 0)
        })
    }

    /** Landscape: height is scarce and width is not. Screens then put their destinations on a rail at the left
     *  ([nav]), shrink their titles and lay cards out in columns ([twoColumns]). */
    val landscape: Boolean
        get() = ctx.resources.configuration.orientation == android.content.res.Configuration.ORIENTATION_LANDSCAPE

    /**
     * A launcher screen takes the whole display: no status bar (a swipe from the edge shows it for a moment) and the
     * content runs under the camera cut-out instead of leaving a band beside it.
     */
    @Suppress("DEPRECATION")  // the bar colours: ignored from Android 15 (edge to edge), still what Android 12-14 draw
    fun fullScreen(window: android.view.Window) {
        window.statusBarColor = Ui.BG
        window.navigationBarColor = Ui.BG_DEEP
        window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
        }
        window.decorView.post {
            window.insetsController?.let { c ->
                c.hide(android.view.WindowInsets.Type.statusBars())
                c.systemBarsBehavior = android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        }
    }

    /**
     * The launcher's screens replace one another with a short cross-fade instead of the system's slide: the library
     * and a game's screen share their frame (the bar of destinations stays where it is), and a sideways slide of the
     * whole screen, bar included, read as leaving the app (the player's remark). Called from onCreate of each screen.
     */
    fun fadeBetweenScreens(activity: android.app.Activity) {
        // The launcher's own animations (res/anim), under 200 ms: the system's fade_in lasts half a second, and with
        // it a game's screen opened slowly however fast it was built (user, 2026-12-10). The screen that comes up
        // fades in over the one that stays, growing the last few percent into place; on the way back the one that
        // leaves fades out the same way in reverse over the one under it, so the two directions can be told apart (a
        // bare 120 ms fade, up to 0.3.49, read as a flicker: user, 2026-12-13). There is no generated R class in this
        // build, so the three are looked up by name, in the package the resources are compiled for: that of the
        // classes, not activity.packageName, which is another one in the variants of tools/build_apk.py.
        val pkg = Ui::class.java.name.substringBeforeLast('.')
        fun anim(name: String): Int = activity.resources.getIdentifier(name, "anim", pkg)
        val fadeIn = anim("screen_in")
        val fadeOut = anim("screen_out")
        val hold = anim("screen_hold")
        val own = fadeIn != 0 && fadeOut != 0 && hold != 0
        if (android.os.Build.VERSION.SDK_INT >= 34) {
            activity.overrideActivityTransition(android.app.Activity.OVERRIDE_TRANSITION_OPEN,
                if (own) fadeIn else android.R.anim.fade_in, if (own) hold else android.R.anim.fade_out)
            activity.overrideActivityTransition(android.app.Activity.OVERRIDE_TRANSITION_CLOSE,
                if (own) hold else android.R.anim.fade_in, if (own) fadeOut else android.R.anim.fade_out)
        } else {
            @Suppress("DEPRECATION")
            activity.overridePendingTransition(if (own) fadeIn else android.R.anim.fade_in, if (own) hold else android.R.anim.fade_out)
        }
    }

    /** Width of the in-game panel's rail of sections. */
    val railWidth: Int get() = dp(82)

    private val tablet: Boolean get() = ctx.resources.configuration.smallestScreenWidthDp >= 600

    private val navFixed: Boolean by lazy { LauncherTheme.navFixed(ctx) }
    private val navRail: Int get() = dp(if (tablet) 104 else 92)

    /** Width the rail of destinations takes in landscape, with the room around it. */
    val navRailWidth: Int get() = navRail + dp(NAV_EDGE) * if (navFixed) 1 else 2

    /** Where the launcher's bar of destinations lies: a rail down the left edge, or a bar over the foot of the pages. */
    fun navLp(): android.widget.FrameLayout.LayoutParams {
        val match = android.widget.FrameLayout.LayoutParams.MATCH_PARENT
        val lp = if (landscape) android.widget.FrameLayout.LayoutParams(navRail, match, Gravity.START)
            else android.widget.FrameLayout.LayoutParams(match, android.widget.FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM)
        if (navFixed) return lp
        return lp.apply { if (landscape) setMargins(dp(NAV_EDGE), dp(NAV_EDGE), dp(NAV_EDGE), dp(NAV_EDGE)) else setMargins(dp(14), 0, dp(14), dp(14)) }
    }

    /** The system's navigation bar takes [bottom] pixels: the destinations stand clear of it. Returns the room to keep free under a page's last card. */
    fun fitNav(nav: NavBar, bottom: Int): Int {
        if (nav.fixed) {
            nav.clear(bottom)
            return if (landscape) bottom else nav.high + bottom
        }
        val lp = nav.layoutParams as android.view.ViewGroup.MarginLayoutParams
        val margin = bottom + dp(if (landscape) NAV_EDGE else if (bottom > 0) 6 else 14)
        if (lp.bottomMargin != margin) {
            lp.bottomMargin = margin
            nav.layoutParams = lp
        }
        return if (landscape) bottom else margin + nav.high + dp(4)
    }

    /**
     * Rearranges the children of the vertical [col] from index [keepTop] on into two columns of about equal height
     * (each child measured at half of [widthPx]; a child goes to the shorter column, so the reading order stays
     * roughly top to bottom). For pages of cards in landscape.
     */
    fun twoColumns(col: LinearLayout, keepTop: Int, widthPx: Int) {
        val kids = (keepTop until col.childCount).map { col.getChildAt(it) }
        if (kids.size < 2 || widthPx <= 0) return
        col.removeViews(keepTop, kids.size)
        val gap = dp(12)
        val colW = (widthPx - gap) / 2
        val left = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        val right = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        var hl = 0
        var hr = 0
        for (k in kids) {
            k.measure(View.MeasureSpec.makeMeasureSpec(colW, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED))
            val lp = k.layoutParams as? android.view.ViewGroup.MarginLayoutParams
            val h = (if (k.visibility == View.GONE) 0 else k.measuredHeight) + (lp?.topMargin ?: 0) + (lp?.bottomMargin ?: 0)
            if (hl <= hr) { left.addView(k); hl += h } else { right.addView(k); hr += h }
        }
        col.addView(LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(left, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(right, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { leftMargin = gap })
        })
    }

    /** A small rounded label ("UE 4.27", "Steam"); [color] tints the text and, faintly, the fill. */
    fun pill(text: String, color: Int = Ui.MUTED): TextView = TextView(ctx).apply {
        this.text = text
        setTextColor(color)
        textSize = 11.5f
        typeface = Ui.MEDIUM
        maxLines = 1
        background = RoundDrawable(if (color == Ui.MUTED) Ui.SURFACE_HI else Ui.alpha(color, 0x26), 0, 0f, dpf(9f))
        setPadding(dp(8), dp(3), dp(8), dp(4))
    }

    /** A round button that is only an icon (back, add, delete). */
    fun iconButton(icon: Icon, color: Int = Ui.TEXT, filled: Boolean = true, onClick: () -> Unit): View =
        android.widget.ImageView(ctx).apply {
            setImageDrawable(IconDrawable(icon, color))
            val pad = dp(10)
            setPadding(pad, pad, pad, pad)
            background = states(
                RoundDrawable(if (filled) Ui.SURFACE_HI else 0, 0, 0f, dpf(22f)),
                RoundDrawable(Ui.alpha(color, 0x33), 0, 0f, dpf(22f)),
                dpf(22f),
            )
            layoutParams = LinearLayout.LayoutParams(dp(44), dp(44))
            isClickable = true
            once(this, onClick)
        }

    /** A field to search in, as a round bar. [onQuery]: the text after each letter. Returns the bar and the field in it. */
    fun search(hint: String, text: String, onQuery: (String) -> Unit): Pair<View, EditText> {
        val input = EditText(ctx).apply {
            setText(text)
            setSelection(text.length)
            this.hint = hint
            setHintTextColor(Ui.DIM)
            setTextColor(Ui.TEXT)
            textSize = 16f
            background = null
            isSingleLine = true
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
            imeOptions = android.view.inputmethod.EditorInfo.IME_ACTION_SEARCH or android.view.inputmethod.EditorInfo.IME_FLAG_NO_FULLSCREEN
            setPadding(dp(10), 0, dp(6), 0)
            onText(onQuery)
            setOnEditorActionListener { v, _, _ ->
                ctx.getSystemService(android.view.inputmethod.InputMethodManager::class.java)?.hideSoftInputFromWindow(v.windowToken, 0)
                true
            }
        }
        return LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = RoundDrawable(Ui.SURFACE, Ui.LINE, dpf(1f), dpf(24f))
            setPadding(dp(14), 0, dp(12), 0)
            addView(android.widget.ImageView(ctx).apply { setImageDrawable(IconDrawable(Icon.SEARCH, Ui.MUTED)) }, LinearLayout.LayoutParams(dp(20), dp(20)))
            addView(input, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f))
        } to input
    }

    /** A round button over a picture, which may be of any colour: white on a dark glass. */
    fun glassButton(icon: Icon, label: String, onClick: () -> Unit): View = iconButton(icon, 0xFFFFFFFF.toInt()) { onClick() }.apply {
        background = RoundDrawable(0x99000000.toInt(), 0, 0f, dpf(22f))
        tappable(this, 22f, 0xFFFFFFFF.toInt())
        contentDescription = label
    }

    /** The launcher's bar of destinations ([NavBar]), floating or fixed as the player chose; a rail in landscape, with [top] (a back button) above it. */
    fun nav(items: List<Pair<Icon, String>>, top: View? = null, onSelect: (Int) -> Unit): NavBar =
        NavBar(ctx, items, landscape, if (navFixed) NavBar.Kind.FIXED else NavBar.Kind.FLOATING, top, { v, r -> tappable(v, r) }, onSelect)

    /** The in-game panel's rail of sections, with [top] (the close button) above. */
    fun rail(items: List<Pair<Icon, String>>, top: View?, onSelect: (Int) -> Unit): NavBar =
        NavBar(ctx, items, true, NavBar.Kind.PANEL, top, { v, r -> tappable(v, r) }, onSelect)
}

/** A platform Switch in the launcher's look: a wide pill with a round thumb, no ripple of its own. */
fun launcherSwitch(ctx: Context): Switch = Switch(ctx).apply {
    val d = ctx.resources.displayMetrics.density
    trackDrawable = SwitchPart(d, thumb = false)
    thumbDrawable = SwitchPart(d, thumb = true)
    trackTintList = null
    thumbTintList = null
    switchMinWidth = (52 * d).toInt()
    background = null
    showText = false
}

private class SwitchPart(private val d: Float, private val thumb: Boolean) : Drawable() {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rect = RectF()
    private var on = false
    private var usable = true

    override fun getIntrinsicWidth(): Int = ((if (thumb) 26 else 52) * d).toInt()
    override fun getIntrinsicHeight(): Int = (32 * d).toInt()
    override fun isStateful(): Boolean = true
    override fun onStateChange(state: IntArray): Boolean {
        val o = android.R.attr.state_checked in state
        val e = android.R.attr.state_enabled in state
        if (o == on && e == usable) return false
        on = o
        usable = e
        invalidateSelf()
        return true
    }

    private fun shade(c: Int) = if (usable) c else Ui.alpha(c, 0x66)

    override fun draw(canvas: Canvas) {
        paint.style = Paint.Style.FILL
        if (thumb) {
            paint.color = shade(if (on) Ui.ON_ACCENT else Ui.MUTED)
            canvas.drawCircle(bounds.exactCenterX(), bounds.exactCenterY(), 10f * d, paint)
            return
        }
        rect.set(bounds)
        paint.color = shade(if (on) Ui.ACCENT else Ui.SURFACE_HI)
        canvas.drawRoundRect(rect, rect.height() / 2f, rect.height() / 2f, paint)
        if (on) return
        val s = 1.5f * d
        rect.inset(s / 2f, s / 2f)
        paint.style = Paint.Style.STROKE
        paint.strokeWidth = s
        paint.color = shade(Ui.LINE)
        canvas.drawRoundRect(rect, rect.height() / 2f, rect.height() / 2f, paint)
    }

    override fun setAlpha(alpha: Int) {}
    override fun setColorFilter(colorFilter: ColorFilter?) {}

    @Deprecated("Deprecated in Java")
    override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
}
