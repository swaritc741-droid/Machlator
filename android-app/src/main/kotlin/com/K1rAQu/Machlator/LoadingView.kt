package com.K1rAQu.Machlator

import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.LinearGradient
import android.graphics.Matrix
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Shader
import android.os.SystemClock
import android.view.Gravity
import android.view.View
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView

/**
 * The screen between "Start" and the game's first frame: the game's picture over the whole screen, and at its foot the
 * name, what is being done now and for how long, in the order of the start (user, 2026-12-10): the store's sign-in when
 * the game has one ("Steam sign-in", with its choices when it fails), the shader and pipeline warm-up with a real
 * progress bar, loading the game. One line says which, no row of steps. It covers the black surface until the game
 * presents, then fades away.
 *
 * The launcher shows the same view the moment "Start" or "Play" is pressed ([starting]), so the way into the game is
 * one still picture: it stays where it is while the launcher's screen, the game's page and the game's own process take
 * over from one another (user, 2026-12-10: a grey screen for a couple of seconds came first). For the same reason
 * nothing here moves once it is shown: each line has its room kept whether it has text or not, the store's picture is
 * shown only where the phone has it already ([hasArt] goes from the launcher to the game with the start), and until the
 * game's own start begins the bar is an empty track ([still]).
 *
 * [store]: the name of the store signed in to first ("Steam", "Epic Games"), "" = none. [art]: false = without the
 * store's picture.
 */
class LoadingView(ctx: Context, game: GameEntry?, store: String = "", art: Boolean = true) : FrameLayout(ctx) {
    companion object {
        /** The stage line of a store's sign-in: "Steam sign-in". */
        fun signInTitle(store: String) = str(R.string.sign_in, store)

        private const val BAR_MS = 260L
        private const val GONE_MS = 420L
    }

    /** A rounded progress bar: a fraction, or a block sliding back and forth while there is no number to show. */
    private class Bar(ctx: Context) : View(ctx) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val rect = RectF()
        private var shown = -1f
        private var run: ValueAnimator? = null
        var fraction = -1f  // < 0 = indeterminate
            set(v) {
                if (field == v) return
                val from = shown
                field = v
                run?.cancel()
                // On from where it stands, but not back: another stage starts at its own beginning.
                if (v >= 0f && from in 0f..v && isAttachedToWindow) {
                    run = ValueAnimator.ofFloat(from, v).apply {
                        duration = BAR_MS
                        interpolator = Motion.EASE
                        addUpdateListener { shown = it.animatedValue as Float; invalidate() }
                        start()
                    }
                } else shown = v
                invalidate()
            }

        /** The empty track, nothing sliding: a picture that does not move cannot be seen to stall ([LoadingView.still]). */
        var still = false
            set(v) {
                if (field == v) return
                field = v
                invalidate()
            }

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            val r = h / 2f
            paint.color = 0x2EFFFFFF
            rect.set(0f, 0f, w, h)
            canvas.drawRoundRect(rect, r, r, paint)
            paint.color = Ui.night.accent
            if (still && fraction < 0f) return
            if (fraction >= 0f) {
                rect.set(0f, 0f, (w * shown.coerceIn(0f, 1f)).coerceAtLeast(h), h)
                canvas.drawRoundRect(rect, r, r, paint)
            } else {
                // A block a quarter of the bar wide, there and back in 1.6 s.
                val t = (SystemClock.uptimeMillis() % 1600L) / 1600f
                val p = if (t < 0.5f) t * 2f else 2f - t * 2f
                val bw = w * 0.26f
                val x = (w - bw) * (p * p * (3f - 2f * p))
                rect.set(x, 0f, x + bw, h)
                canvas.drawRoundRect(rect, r, r, paint)
                postInvalidateOnAnimation()
            }
        }
    }

    /**
     * What lies under the words: the store's picture ([wide] on a screen on its side, [tall] on an upright one), else the
     * game's icon over a wash of its colours; darker towards the foot, where the words are.
     */
    private class Backdrop(ctx: Context, private val icon: Bitmap?, name: String, private val wide: Bitmap?, private val tall: Bitmap?) : View(ctx) {
        private val colors = icon?.let { CoverColors.of(it) } ?: CoverColors.of(name)
        private val letter = name.trim().take(1).uppercase()
        private val wash = Paint()
        private val shade = Paint()
        private val picture = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
        private val at = RectF()
        private val place = Matrix()
        private var art: Bitmap? = null
        /** Where the words begin: the icon stays above them. Taken once for a shape of the screen, so it never moves. */
        private var room = 0
        private var roomFor = 0
        fun wordsAt(top: Int) {
            val shape = width * 31 + height
            if (roomFor == shape) return
            roomFor = shape
            room = top
            invalidate()
        }

        override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
            val upright = h > w
            val a = if (upright) tall ?: wide else wide
            art = a
            wash.shader = LinearGradient(0f, 0f, w * 0.35f, h.toFloat(), colors.first, colors.second, Shader.TileMode.CLAMP)
            val dark = Ui.night.bg
            fun shade(from: Float, mid: Float, to: Float, end: Int) = LinearGradient(0f, 0f, 0f, h.toFloat(),
                intArrayOf(Ui.alpha(dark, 0), Ui.alpha(dark, 0), Ui.alpha(dark, 0xB8), Ui.alpha(dark, end), Ui.alpha(dark, end)),
                floatArrayOf(0f, from, mid, to, 1f), Shader.TileMode.CLAMP)
            shade.shader = shade(0.12f, 0.58f, 1f, 0xF2)
            if (a == null) return
            // Upright it fills the width and the upper two thirds, and is gone in the dark where it ends.
            val high = if (upright) h * 0.64f else h.toFloat()
            val k = maxOf(w.toFloat() / a.width, high / a.height)
            place.setScale(k, k)
            place.postTranslate((w - a.width * k) / 2f, if (upright) 0f else (h - a.height * k) / 2f)
            if (upright) (a.height * k / h).coerceAtMost(1f).let { foot -> shade.shader = shade(foot * 0.35f, foot * 0.8f, foot * 0.995f, 0xFF) }
        }

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            val a = art
            if (a != null) {
                canvas.drawColor(Ui.night.bg)
                canvas.drawBitmap(a, place, picture)
            } else canvas.drawRect(0f, 0f, w, h, wash)
            canvas.drawRect(0f, 0f, w, h, shade)
            if (a == null) {
                val dp = resources.displayMetrics.density
                val side = minOf(minOf(w, h) * if (h > w) 0.42f else 0.34f, 190 * dp, room * 0.55f)
                val cy = minOf(h * if (h > w) 0.32f else 0.33f, room - side / 2f - 22 * dp)
                if (icon != null) {
                    at.set((w - side) / 2f, cy - side / 2f, (w + side) / 2f, cy + side / 2f)
                    canvas.drawBitmap(icon, null, at, picture)
                } else {
                    picture.color = 0xE6FFFFFF.toInt()
                    picture.typeface = Ui.BOLD
                    picture.textAlign = Paint.Align.CENTER
                    picture.textSize = side * 0.8f
                    canvas.drawText(letter, w / 2f, cy - (picture.descent() + picture.ascent()) / 2f, picture)
                }
            }
        }
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()
    private val tablet = resources.configuration.smallestScreenWidthDp >= 600

    private fun line(size: Float, color: Int, lines: Int = 1) = TextView(context).apply {
        setTextColor(color)
        textSize = size
        maxLines = lines
        ellipsize = android.text.TextUtils.TruncateAt.END
    }

    private val nameText = line(36f, Ui.night.text, 2).apply {
        text = game?.name ?: ""
        typeface = Ui.BOLD
        setLineSpacing(0f, 0.95f)
        setShadowLayer(dp(8).toFloat(), 0f, dp(1).toFloat(), 0x99000000.toInt())
    }
    private val stageText = line(17f, Ui.night.text, 2).apply { typeface = Ui.MEDIUM }
    /** How much of the stage is done, at the end of its line. */
    private val shareText = line(17f, Ui.night.text).apply {
        typeface = Ui.MEDIUM
        fontFeatureSettings = "tnum"
        setPadding(dp(12), 0, 0, 0)
    }
    private val detailText = line(14f, Ui.night.muted).apply {
        setLines(1)  // its room is kept while it is empty: nothing moves when the seconds appear
        fontFeatureSettings = "tnum"
    }
    private val hintText = line(14f, Ui.night.muted, 6).apply { setLineSpacing(0f, 1.15f) }
    private val bar = Bar(ctx)

    private val backdrop: Backdrop

    /** The store's picture is under the words, on a screen of some shape. */
    val hasArt: Boolean

    // What [set] remembers between its calls: the stage shown, since when and with what count, and the skip button.
    private enum class SkipState { NONE, OFFERED, TAKEN }
    private var shownStage = 0
    private var stageSince = 0L
    private var stageDone = 0
    private var stageCut = false  // the time of this stage ends before its count does
    private var skippableSince = 0L
    private var skipState = SkipState.NONE

    /** The name, the stage and its bar, the lines under it: at the foot, at the left. */
    private val block = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        addView(nameText)
        addView(LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(stageText, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(shareText)
        }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(12) })
        addView(bar, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(8)).apply { topMargin = dp(10) })
        addView(detailText, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(9) })
        addView(hintText, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(6) })
    }

    /** The buttons of a choice (a sign-in that failed), one under the other: at the right, on an upright screen under the block. */
    private val actions = LinearLayout(ctx).apply {
        orientation = LinearLayout.VERTICAL
        visibility = GONE
    }

    init {
        setBackgroundColor(Ui.night.bg)
        isClickable = true  // touches do not reach the controls while the game is not on screen
        val wide = if (art) game?.let { Covers.kept(ctx, it, tall = false) } else null
        val tall = if (art) game?.let { Covers.kept(ctx, it, tall = true) } else null
        hasArt = wide != null || tall != null
        val full = LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT)
        backdrop = Backdrop(ctx, game?.let { GameIcons.get(ctx, it.id) }, game?.name ?: "", wide, tall)
        addView(backdrop, full)
        addView(block, LayoutParams(0, LayoutParams.WRAP_CONTENT, Gravity.BOTTOM or Gravity.LEFT))
        addView(actions, LayoutParams(0, LayoutParams.WRAP_CONTENT, Gravity.BOTTOM or Gravity.RIGHT))
        set(0, 0, 0, 0)
        if (store.isNotEmpty()) signIn(signInTitle(store), "")
    }

    /** Places the block and the buttons for the screen's shape: it can turn while this is shown. */
    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val w = MeasureSpec.getSize(widthMeasureSpec)
        val h = MeasureSpec.getSize(heightMeasureSpec)
        val upright = h > w
        // A camera in the corner of the screen is not over the words.
        val cut = rootWindowInsets?.displayCutout
        val side = dp(if (tablet) 56 else if (upright) 22 else 34)
        val left = maxOf(side, (cut?.safeInsetLeft ?: 0) + dp(12))
        val right = maxOf(side, (cut?.safeInsetRight ?: 0) + dp(12))
        val foot = dp(if (tablet) 54 else if (upright) 34 else 30)
        val free = w - left - right
        val buttons = if (upright && !tablet) free else minOf(dp(230), free)
        nameText.setTextSize(android.util.TypedValue.COMPLEX_UNIT_SP, if (tablet) 44f else if (upright) 34f else 36f)
        val hints = if (upright && !tablet) 3 else 2
        if (hintText.minLines != hints) hintText.minLines = hints  // room for a hint from the start
        // Their places are read by the pass that is under way: nothing is asked to be laid out again.
        (actions.layoutParams as LayoutParams).apply { width = buttons; rightMargin = right; bottomMargin = foot }
        val under = if (!upright) 0 else {
            actions.measure(MeasureSpec.makeMeasureSpec(buttons, MeasureSpec.EXACTLY), MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED))
            maxOf(dp(174), actions.measuredHeight) + dp(18)
        }
        val wide = if (upright) minOf(free, dp(600)) else minOf(free - buttons - dp(24), dp(if (tablet) 600 else 520))
        (block.layoutParams as LayoutParams).apply { width = wide; leftMargin = left; bottomMargin = foot + under }
        super.onMeasure(widthMeasureSpec, heightMeasureSpec)
    }

    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        super.onLayout(changed, l, t, r, b)
        backdrop.wordsAt(block.top)
    }

    /**
     * True: nothing on the screen moves (the bar is an empty track). For the stretch of a start when this process or
     * the system is busy with something else and a moving bar would only show it stalling: the launcher building the
     * game's page, the game's process coming up, the screen turning on its side.
     */
    var still: Boolean
        get() = bar.still
        set(v) {
            bar.still = v
        }

    /**
     * The store's sign-in, before the runtime starts: [stage] the line in large type, [detail] under it, [hint] the
     * quiet line. [choices]: none = waiting (the bar runs); one = waiting with a way out (e.g. "start without Steam")
     * under the running bar; more = a choice to make, the first one the main choice (the bar goes).
     */
    fun signIn(stage: String, detail: String, hint: String = "", choices: List<Pair<String, () -> Unit>> = emptyList()) {
        if (closing) return
        stageText.text = stage
        shareText.text = ""
        detailText.text = detail
        hintText.text = hint
        bar.visibility = if (choices.size <= 1) VISIBLE else INVISIBLE  // its room stays
        bar.fraction = -1f
        showChoices(choices)
    }

    /** The line under the sign-in's title while it waits (the host's stage and the seconds); the buttons stay. */
    fun signInDetail(detail: String) {
        if (closing) return
        detailText.text = detail
    }

    /** The store's step is done: the buttons go, the runtime's stages follow on the same lines. */
    fun signedIn() {
        if (closing) return
        showChoices(emptyList())
        bar.visibility = VISIBLE
    }

    /** There are buttons to press ([onAsks]: they came or went); a gamepad works them. */
    var asks = false
        private set
    var onAsks: () -> Unit = {}

    private fun showChoices(choices: List<Pair<String, () -> Unit>>) {
        actions.removeAllViews()
        choices.forEachIndexed { i, (label, act) ->
            val main = i == 0 && choices.size > 1
            addAction(label, if (main) Ui.night.onAccent else Ui.night.text, if (main) Ui.night.accent else 0x26FFFFFF).apply {
                UiKit(context).tappable(this, 16f, if (main) Ui.night.onAccent else Ui.night.text)
                if (i == 0) tag = PadNav.FIRST
                setOnClickListener {
                    // One answer: the buttons go at once (a second tap must not answer again).
                    showChoices(emptyList())
                    act()
                }
            }
        }
        val were = asks
        asks = choices.isNotEmpty()
        val came = asks && actions.visibility != VISIBLE
        actions.visibility = if (asks) VISIBLE else GONE
        if (came) {
            actions.alpha = 0f
            actions.animate().alpha(1f).setDuration(Motion.PAGE_MS).start()
        }
        if (were != asks) onAsks()
    }

    private fun addAction(label: String, color: Int, fill: Int): TextView = TextView(context).apply {
        text = label
        textSize = 15f
        typeface = Ui.MEDIUM
        gravity = Gravity.CENTER
        minimumHeight = dp(48)
        setPadding(dp(16), dp(10), dp(16), dp(10))
        setTextColor(color)
        if (fill != 0) background = RoundDrawable(fill, 0, 0f, dp(16).toFloat())
        actions.addView(this, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            .apply { if (actions.childCount > 0) topMargin = dp(9) })
    }

    /**
     * The button that ends the compiling before the start, in the parts the game can also do while it runs (the stages 5, 1
     * and 2, which come after what it would stand still for). It answers one tap: the tap puts a line that takes no touches
     * in its place, until what is being compiled is finished and the next stage comes (and the runtime takes the request
     * once as well).
     */
    private fun offerSkip(skip: () -> Unit) {
        skipState = SkipState.OFFERED
        showChoices(listOf(str(R.string.skip_compiling) to {
            if (skipState == SkipState.OFFERED) {
                skipState = SkipState.TAKEN
                addAction(str(R.string.skipping), Ui.night.muted, 0)
                actions.visibility = VISIBLE
                skip()
            }
        }))
    }

    /**
     * [stage]: what MachlatorJni.nativeGetStartupProgress reports (first 6, the shaders and pipelines the game would
     * stand still for, and 5, particle effects built ahead; then 1 other shaders, 2 other pipelines, 3 loading the game,
     * 4 the game starts, else starting); [done] of [total] for the stages that count; [secs] since start. [most]: seconds
     * after which the stages 5 and 1 end at the latest, 0 = with the last effect or shader. [skip]: what the button of the stages 5, 1 and 2
     * does, null = no button (and no game after the compiling).
     */
    fun set(stage: Int, done: Int, total: Int, secs: Long, heat: Int = 0, most: Int = 0, skip: (() -> Unit)? = null) {
        if (closing) return
        val skippable = stage == 1 || stage == 2 || stage == 5
        val now = SystemClock.elapsedRealtime()
        if (skippable && skippableSince == 0L) skippableSince = now
        // Not for a compile that is over in a moment: a button that flashes by is pressed by accident.
        if (skippable && skip != null && skipState == SkipState.NONE && now - skippableSince >= 2000) offerSkip(skip)
        if (!skippable && skipState != SkipState.NONE) {
            showChoices(emptyList())
            skipState = SkipState.NONE
        }
        val ending = skippable && skipState == SkipState.TAKEN
        val counted = (skippable || stage == 6) && total > 0 && !ending
        if (stage != shownStage) {
            shownStage = stage
            stageSince = now
            stageDone = done
            stageCut = false
        }
        stageText.text = if (ending) str(R.string.finishing_what_is_in_work) else when (stage) {
            1 -> str(R.string.preparing_shaders)
            2, 6 -> str(R.string.compiling_pipelines)
            5 -> str(R.string.preparing_effects)
            3 -> str(R.string.loading_the_game)
            4 -> str(R.string.the_game_is_starting)
            else -> str(R.string.starting)
        }
        // Whichever comes first: the last of them or the end of the time the start gives them.
        val limited = (stage == 5 || stage == 1) && most > 0
        val waited = (now - stageSince).toFloat()
        val doneShare = done.toFloat() / total.coerceAtLeast(1)
        val timeShare = if (limited) waited / (waited + most * 1000f) else 0f
        val share = maxOf(doneShare, timeShare)
        // The bar tells the time then, and "1784 / 11827" under 82 % looked like a mistake: the start does not wait for all.
        if (timeShare > doneShare + 0.1f) stageCut = true
        bar.fraction = if (counted) share else -1f
        val time = duration(secs)
        shareText.text = if (counted) "${(share * 100f).toInt()} %" else ""
        // No "0 s": the first second looks exactly like the launcher's own picture of the start ([starting]).
        val count = if (stageCut) str(R.string.done_so_far, done) else "$done / $total"
        detailText.text = if ((stage == 5 || limited) && counted) count + timeLeft(done, total, most)
            else if (counted) "$done / $total · $time" else if (secs > 0) time else ""
        hintText.text = if (ending) str(R.string.the_game_starts_as_soon_as)
        else when (stage) {
            // heat: the compile governor's level (compile_gov): 2+ = fewer compile threads and rests between jobs.
            1, 2, 5, 6 -> if (heat >= 2) str(R.string.the_phone_is_hot_compiling_slower)
            else if (stage == 6) str(R.string.first_what_the_game_would_stand)
            else if (stage == 5) str(R.string.done_once_so_that_fire_smoke) +
                if (skip != null) str(R.string.the_start_waits_only_for_a) else ""
            else if (skip == null) str(R.string.done_once_for_what_the_game)
            else if (stageCut) str(R.string.the_start_waits_only_for_a).trim()
            else str(R.string.done_once_for_a_game_without)
            3, 4 -> if (secs >= 20) str(R.string.a_large_game_takes_a_minute) else ""
            else -> ""
        }
    }

    private fun duration(secs: Long) =
        if (secs >= 60) str(R.string.min_s, secs / 60, secs % 60)
        else str(R.string.s_3, secs)

    /** " · about 2 min left", from the pace of this stage so far; "" in its first seconds, when that says little yet;
     *  [most] seconds if the start waits no longer. */
    private fun timeLeft(done: Int, total: Int, most: Int): String {
        val ms = SystemClock.elapsedRealtime() - stageSince
        val made = done - stageDone
        val secs = when {
            ms >= 5000 && made >= 5 -> (ms * (total - done) / made / 1000).let { if (most > 0) minOf(it, most.toLong()) else it }
            most in 1..60 -> most.toLong()
            else -> return ""
        }
        val left = if (secs >= 90) str(R.string.min, (secs + 30) / 60) else duration((secs / 10 + 1) * 10)
        return str(R.string.about_left, left)
    }

    /** The launcher's picture of a start that has just been asked for: the stage line and the empty bar, nothing moving. */
    fun starting() {
        set(0, 0, 0, 0)
        still = true
    }

    /** The game has presented its first frame: fade out and stay gone. */
    fun finish() {
        if (visibility != VISIBLE || closing) return
        showChoices(emptyList())  // a gamepad is the game's from here on
        isClickable = false
        animate().alpha(0f).setDuration(GONE_MS).setInterpolator(Motion.EASE).withEndAction { if (!closing) visibility = GONE }.start()
    }

    /** [closing] was called: the picture stays until the process ends, whatever else asks to change it. */
    var closing = false
        private set

    /**
     * The player quits the game: the same picture comes back over the game and takes every touch until the process
     * ends (user, 2026-12-13: the way out showed one quiet line, the panel stayed open under the finger and "Exit"
     * could be pressed again and again). [detail]: what is being done meanwhile; [hint]: the quiet line under it.
     */
    fun closing(detail: String, hint: String = "") {
        closing = true
        animate().cancel()
        stageText.text = str(R.string.closing_the_game)
        shareText.text = ""
        detailText.text = detail
        hintText.text = hint
        showChoices(emptyList())
        bar.visibility = VISIBLE
        bar.still = false
        bar.fraction = -1f
        isClickable = true
        if (visibility != VISIBLE) {
            alpha = 0f
            visibility = VISIBLE
        }
        animate().alpha(1f).setDuration(160L).start()
    }

    /** While [closing]: what is being waited for now, with one button not to wait; the button stays as it is between calls. */
    fun closingStep(detail: String, hint: String, label: String, act: () -> Unit) {
        if (!closing) return
        detailText.text = detail
        hintText.text = hint
        if (!asks && !stepAnswered) showChoices(listOf(label to { stepAnswered = true; act() }))
    }
    private var stepAnswered = false
}
