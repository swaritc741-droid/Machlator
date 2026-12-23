package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.graphics.Canvas
import android.graphics.ColorFilter
import android.graphics.Outline
import android.graphics.Paint
import android.graphics.PixelFormat
import android.graphics.drawable.Drawable
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import android.view.ViewOutlineProvider
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import kotlin.math.abs

/**
 * What a page of the overlay builds with: the game's live settings, the facts of this run, the ways back into
 * GameActivity, and the two shapes every block is made of (a card, a folded explanation).
 */
class OverlayHost(
    val activity: Activity,
    val ui: UiKit,
    val live: LiveSettings,
    val facts: OverlayFacts,
    val state: OverlayState,
    /** The game's control layouts (GameActivity holds and saves them). */
    val controls: () -> ControlProfiles,
    /** Switches the screen's shape (LiveSettings.ASPECT_*). */
    val onAspect: (Int) -> Unit,
    val onPadChanged: () -> Unit,
    /** Opens the editor of the layout on screen (the panel closes). */
    val onEditLayout: () -> Unit,
    /** Puts the game's next layout on screen. */
    val onSwitchLayout: () -> Unit,
    val onHudChanged: () -> Unit,
    /** The spatial upscaler or its sharpness changed: the runtime and the surface's size follow (GameActivity). */
    val onUpscaler: () -> Unit,
    val onExit: () -> Unit,
    /** Debug: an on-demand frame probe of the next frame with this label; false = the log folder is unknown. */
    val onFrameProbe: (String) -> Boolean,
    /** Closes the panel. */
    val close: () -> Unit,
    /** Shows another section. */
    val open: (OverlaySection) -> Unit,
    /** Builds the page on screen again (a change that decides what the page holds). */
    val rebuild: () -> Unit,
    /** The panel's own settings changed (its side, the pause): the panel and GameActivity follow. */
    val onPanelPrefs: () -> Unit,
    /** The video recorder. */
    val recorder: GameRecorder,
) {
    /** What the page on screen refreshes twice a second while the panel is open (status lines). */
    val ticks = ArrayList<() -> Unit>()

    /** The rows of the page being built, in order (OverlayRows); OverlayPages.build lays them out in the page's block. */
    val units = ArrayList<View>()

    fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    fun save() = live.save(activity)
    fun toast(text: String, long: Boolean = false) =
        Toast.makeText(activity, text, if (long) Toast.LENGTH_LONG else Toast.LENGTH_SHORT).show()

    /** A long explanation folded under "More"; the panel remembers that it was opened. */
    fun help(card: LinearLayout, id: String, text: String) {
        card.addView(ui.help(text, id in state.unfolded) { state.fold(id, it) })
    }
}
/**
 * The in-game overlay, opened by the gear of ControlsView: a sheet at one side of the screen, so the picture stays in
 * view beside it while settings are tried out. It sits inside GameActivity's own view tree (no Dialog: the window
 * keeps its immersive mode and focus).
 *
 * This class is the frame only: the sheet with its rail of sections and the page beside it, opening and closing
 * (a tap outside, the close button, Back, a swipe towards the edge), the slide, the twice-a-second refresh of status
 * lines. What the sections are and what stands in each is OverlayModel (data, tested on a PC); how each block looks
 * is the Overlay*Page files. Every change goes to the runtime at once (MachlatorJni.nativeSet*) and into
 * LiveSettings, which the launcher reads when it comes back to the front.
 */
class GameSettingsPanel(
    private val activity: Activity,
    private val live: LiveSettings,
    private val facts: OverlayFacts,
    onAspect: (Int) -> Unit,
controls: () -> ControlProfiles,
    onPadChanged: () -> Unit,
    onEditLayout: () -> Unit,
    onSwitchLayout: () -> Unit,
    onHudChanged: () -> Unit,
    onUpscaler: () -> Unit,
    private val onExit: () -> Unit,
    /**
     * The panel opened (true) or closed (false), or its pause setting changed while it is open: GameActivity wakes the
     * controls and tells the game about its focus.
     */
    private val onVisibility: (Boolean) -> Unit,
    onFrameProbe: (String) -> Boolean = { false },
    recorder: GameRecorder,
) {
    private companion object {
        const val SLIDE_IN_MS = 260L
        const val EXIT_CONFIRM_MS = 3000L
        const val SLIDE_OUT_MS = 180L
        /** The corners of the sheet's inner side, dp. */
        const val CORNER = 26
        const val TICK_MS = 500L
        const val PAGE_SIDE = 18
    }

    private val ui = UiKit(activity, touch = true)
    private val handler = Handler(Looper.getMainLooper())
    private val state = OverlayState()
    private val sections = OverlayModel.sections(facts)
    private val density = activity.resources.displayMetrics.density
    private fun dp(v: Int): Int = (v * density).toInt()

    private var open = false

    /** The panel is open (true from the moment it starts to slide in until it starts to slide out). */
    val isShown: Boolean get() = open

    private val sheetWidth: Int
        get() {
            // The longer side: the panel is built while the start's picture may still stand upright; it is used with
            // the screen on its side.
            val screenPx = activity.resources.displayMetrics.let { maxOf(it.widthPixels, it.heightPixels) }
            return (OverlayGesture.sheetWidthDp((screenPx / density).toInt()) * density).toInt().coerceAtMost(screenPx)
        }

    /** +1: the sheet stands at the right edge and leaves to the right; -1: at the left. */
    private val outDir: Float get() = if (live.overlay.leftSide) -1f else 1f

    val root: FrameLayout = FrameLayout(activity).apply {
        visibility = View.GONE
        // The rest of the screen: a touch there closes the panel (and never reaches the controls underneath). It is
        // not dimmed: the picture beside the panel is what the settings are judged by.
        isClickable = true
        setOnClickListener { hide() }
    }

    private val host = OverlayHost(activity, ui, live, facts, state, controls, onAspect, onPadChanged, onEditLayout,
        onSwitchLayout, onHudChanged, onUpscaler, onExit, onFrameProbe,
        close = { hide() },
        open = { showSection(it) },
        rebuild = { buildPage() },
        onPanelPrefs = {
            // After the touch that changed the setting has finished: the sheet's parts change places under it.
            handler.post {
                arrange()
                onVisibility(open)
            }
        },
        recorder = recorder)

    // No title above the page (user, 2026-12-10): the rail shows which section is open.
    private val page = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(PAGE_SIDE), dp(8), dp(PAGE_SIDE), dp(16))
    }
    private val scroll = ScrollView(activity).apply {
        isVerticalScrollBarEnabled = false
        addView(page)
    }
    private val content = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        addView(scroll, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
    }

    // The rail of sections at the screen's edge where the thumb is: the close button above them, the way out of the
    // game at the bottom (user, 2026-12-10: it asks first), always in sight. The sections keep their size and scroll on a
    // short screen (user, 2026-12-22); the lower edge fades where there are more of them.
    private val closeButton = ui.iconButton(Icon.CLOSE, Ui.MUTED, filled = false) { hide() }
    private val railNav = ui.rail(sections.map { railIcon(it) to OverlayModel.railTitle(it, facts) },
        top = closeButton) { i -> showSection(sections[i]) }
    // The exit confirms on the button itself (user, 2026-12-10): the first tap turns it into a red "Sure?" for three
    // seconds, a second tap in that time quits.
    private val exitConfirm = ConfirmTap(EXIT_CONFIRM_MS)
    private val exitImage = android.widget.ImageView(activity).apply {
        setImageDrawable(IconDrawable(Icon.LOGOUT, Ui.DANGER))
        setPadding(dp(19), dp(4), dp(19), dp(4))
    }
    private val exitLabel = TextView(activity).apply {
        text = str(R.string.exit)
        textSize = 11f
        gravity = Gravity.CENTER
        maxLines = 1
        setTextColor(Ui.DANGER)
        setPadding(0, dp(1), 0, 0)
    }
    private val exitCell = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_HORIZONTAL
        setPadding(0, dp(5), 0, dp(5))
        addView(exitImage, LinearLayout.LayoutParams(dp(62), dp(28)))
        addView(exitLabel)
        ui.tappable(this, 18f, Ui.DANGER)
        setOnClickListener {
            if (exitConfirm.tap(SystemClock.elapsedRealtime())) {
                onExit()
                return@setOnClickListener
            }
            paintExit(true)
            handler.postDelayed(exitDisarm, EXIT_CONFIRM_MS + 50)
        }
    }
    private val exitDisarm = Runnable { if (!exitConfirm.armed(SystemClock.elapsedRealtime())) paintExit(false) }

    /** The exit button at rest (a red icon and "Exit") or armed (a red pill: "Sure?", a second tap quits). */
    private fun paintExit(armed: Boolean) {
        exitImage.setImageDrawable(IconDrawable(Icon.LOGOUT, if (armed) Ui.onColor(Ui.DANGER) else Ui.DANGER))
        exitLabel.text = if (armed) str(R.string.sure) else str(R.string.exit)
        exitLabel.setTextColor(if (armed) Ui.onColor(Ui.DANGER) else Ui.DANGER)
        exitLabel.typeface = if (armed) Ui.MEDIUM else Ui.REGULAR
        exitCell.background = if (armed) RoundDrawable(Ui.DANGER, 0, 0f, dp(18).toFloat()) else null
    }
    private val rail = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setBackgroundColor(Ui.BG_DEEP)
        railNav.setBackgroundColor(Ui.BG_DEEP)
        railNav.setPadding(dp(4), dp(6), dp(4), dp(6))
        val sectionsAt = ScrollView(activity)
        sectionsAt.isVerticalScrollBarEnabled = false
        sectionsAt.isVerticalFadingEdgeEnabled = true
        sectionsAt.setFadingEdgeLength(dp(28))
        sectionsAt.addView(railNav)
        addView(sectionsAt, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
        addView(exitCell, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
            LinearLayout.LayoutParams.WRAP_CONTENT).apply { bottomMargin = dp(10); leftMargin = dp(8); rightMargin = dp(8) })
    }

    private fun railIcon(s: OverlaySection): Icon = when (s) {
        OverlaySection.GAME -> Icon.PLAY
        OverlaySection.HUD -> Icon.GAUGE
        OverlaySection.PICTURE -> Icon.DISPLAY
        OverlaySection.PERFORMANCE -> Icon.CHIP
        OverlaySection.CONTROLS -> Icon.GAMEPAD
        OverlaySection.GAME_GRAPHICS -> Icon.PAINT
        OverlaySection.DEBUG -> Icon.BUG
    }

    /** The width the page's rows get (the sheet without the rail and the page's padding), px. */
    private val pageWidthPx: Int get() = sheetWidth - ui.railWidth - dp(PAGE_SIDE) * 2

    /** The sheet's dark ground with a hairline around it; its corners are round on the inner side only: the rest lies beyond the edge of the screen. */
    private inner class Ground : Drawable() {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val line = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = density }
        override fun draw(canvas: Canvas) {
            val beyond = dp(CORNER + 4).toFloat()
            val l = bounds.left - if (live.overlay.leftSide) beyond else 0f
            val r = bounds.right + if (live.overlay.leftSide) 0f else beyond
            val c = dp(CORNER).toFloat()
            paint.color = Ui.alpha(Ui.BG, 0xF6)
            line.color = Ui.LINE
            canvas.drawRoundRect(l, bounds.top.toFloat(), r, bounds.bottom.toFloat(), c, c, paint)
            val h = density / 2f
            canvas.drawRoundRect(l + h, bounds.top - h, r - h, bounds.bottom + h, c, c, line)
        }
        override fun setAlpha(alpha: Int) {}
        override fun setColorFilter(colorFilter: ColorFilter?) {}
        @Deprecated("Deprecated in Java")
        override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
    }
    /**
     * The sheet: the page and the rail side by side. A sideways drag towards the screen's edge moves it and, far or
     * fast enough, closes the panel (OverlayGesture: a slider or a switch under the finger takes its own drag first,
     * the page's scroll takes a vertical one).
     */
    private inner class Sheet(ctx: Context) : LinearLayout(ctx) {
        private val slop = ViewConfiguration.get(ctx).scaledTouchSlop.toFloat()
        private val flingMin = 700f * density
        private var downX = 0f
        private var downY = 0f
        private var dragging = false
        private var lastX = 0f
        private var lastMs = 0L
        private var velocity = 0f  // px/s towards the edge

        /** A move of the finger: does the drag that shuts the sheet begin with it? */
        private fun begins(ev: MotionEvent): Boolean {
            if (dragging || !open || !OverlayGesture.starts(ev.rawX - downX, ev.rawY - downY, slop, outDir)) return false
            dragging = true
            // The drag is counted from here, so the sheet does not jump by the distance it took to start.
            downX = ev.rawX
            lastX = ev.rawX
            lastMs = ev.eventTime
            velocity = 0f
            animate().cancel()
            parent?.requestDisallowInterceptTouchEvent(true)
            return true
        }

        override fun onInterceptTouchEvent(ev: MotionEvent): Boolean {
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    downX = ev.rawX
                    downY = ev.rawY
                    dragging = false
                }
                MotionEvent.ACTION_MOVE -> if (begins(ev)) return true
            }
            return false
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            // A finger that came down on an empty place of the sheet: no child took it, so the moves arrive here.
            if (!dragging && ev.actionMasked == MotionEvent.ACTION_MOVE) begins(ev)
            if (!dragging) return super.onTouchEvent(ev)
            when (ev.actionMasked) {
                MotionEvent.ACTION_MOVE -> {
                    val dt = ev.eventTime - lastMs
                    if (dt > 0) {
                        velocity = velocity * 0.4f + (ev.rawX - lastX) * outDir * 1000f / dt * 0.6f
                        lastX = ev.rawX
                        lastMs = ev.eventTime
                    }
                    translationX = OverlayGesture.offset(ev.rawX - downX, outDir, width.toFloat()) * outDir
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    dragging = false
                    val shut = ev.actionMasked == MotionEvent.ACTION_UP &&
                        OverlayGesture.closes(abs(translationX), velocity, width.toFloat(), flingMin)
                    if (shut) hide() else slideIn()
                }
            }
            return true
        }
    }

    private val sheet = Sheet(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        background = Ground()
        outlineProvider = object : ViewOutlineProvider() {
            override fun getOutline(view: View, outline: Outline) {
                val beyond = dp(CORNER + 4)
                outline.setRoundRect(if (live.overlay.leftSide) -beyond else 0, 0, view.width + if (live.overlay.leftSide) 0 else beyond, view.height, dp(CORNER).toFloat())
            }
        }
        clipToOutline = true
        // Touches on the sheet's own empty places stay here (they must not close it through the rest of the screen).
        isClickable = true
        isSoundEffectsEnabled = false
    }

    /** Puts the rail at the screen's edge and the page inwards of it, on the side the player chose. */
    private fun arrange() {
        sheet.removeAllViews()
        val railLp = LinearLayout.LayoutParams(ui.railWidth, LinearLayout.LayoutParams.MATCH_PARENT)
        val contentLp = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f)
        if (live.overlay.leftSide) {
            sheet.addView(rail, railLp)
            sheet.addView(content, contentLp)
        } else {
            sheet.addView(content, contentLp)
            sheet.addView(rail, railLp)
        }
        sheet.layoutParams = FrameLayout.LayoutParams(sheetWidth, FrameLayout.LayoutParams.MATCH_PARENT,
            if (live.overlay.leftSide) Gravity.START else Gravity.END)
        sheet.translationX = if (open) 0f else sheetWidth * outDir
        sheet.invalidateOutline()
    }

    /** What the open panel takes of a screen [width] wide, from left to right. */
    fun covers(width: Int): Pair<Int, Int> = if (live.overlay.leftSide) 0 to sheetWidth else width - sheetWidth to width

    // ---------------------------------------------------------------- under a gamepad (PadNav)

    /** Where the ring moves. */
    val padScope: View get() = sheet
    /** The section on screen, in a word: the ring returns to where it stood in each. */
    val padScreen: String get() = "panel " + state.current(sections).name
    /** Where the ring starts: the first thing of the page, not the rail. */
    fun padFirst(): View? = firstIn(page)
    /** The next section (1) or the one before (-1). */
    fun padSection(dir: Int) {
        val i = sections.indexOf(state.current(sections)) + dir
        if (i in sections.indices) showSection(sections[i])
    }
    /** The strip of hints, at the foot of the page. */
    fun padStrip(strip: View) = content.addView(strip, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(PadStrip.HIGH)))

    private fun firstIn(v: View): View? {
        if (v.visibility != View.VISIBLE) return null
        if (v.hasOnClickListeners() || v is android.widget.SeekBar) return v
        if (v is android.view.ViewGroup) for (i in 0 until v.childCount) firstIn(v.getChildAt(i))?.let { return it }
        return null
    }

    // ---------------------------------------------------------------- pages

    private fun showSection(s: OverlaySection) {
        val was = sections.indexOf(state.current(sections))
        state.select(s, sections)
        buildPage()
        scroll.scrollTo(0, 0)
        val dir = sections.indexOf(s) - was
        if (dir == 0) return
        page.animate().cancel()
        page.alpha = 0f
        page.translationY = dp(if (dir > 0) 18 else -18).toFloat()
        page.animate().alpha(1f).translationY(0f).setDuration(Motion.PAGE_MS).setInterpolator(Motion.EASE).start()
    }

    /** Builds the section on screen from the settings as they are now (cheap: a few dozen views). */
    private fun buildPage() {
        DropDown.close()  // the row it belongs to goes
        val s = state.current(sections)
        railNav.mark(sections.indexOf(s))
        railNav.post { railNav.reveal(sections.indexOf(s)) }
        OverlayPages.build(host, s, page, pageWidthPx)
        tick()
    }

    /** What the pages are built from changed while the game runs ([OverlayFacts]): the page on screen is built again. */
    fun factsChanged() {
        if (open) buildPage()
    }

    private fun tick() {
        for (t in host.ticks.toList()) t()
    }

    private val ticker = object : Runnable {
        override fun run() {
            if (!open) return
            tick()
            handler.postDelayed(this, TICK_MS)
        }
    }

    // ---------------------------------------------------------------- open / close

    private fun slideIn() {
        // A hardware layer for the length of the slide: the sheet is drawn once and moved by the compositor, so the
        // game's frames are not held up by redrawing it.
        sheet.animate().translationX(0f).setDuration(SLIDE_IN_MS).setInterpolator(Motion.EASE).withLayer().start()
    }

    fun show() {
        if (open) return
        open = true
        arrange()
        sheet.translationX = sheetWidth * outDir
        buildPage()  // the settings may have changed since the panel was last open (the launcher, the layout editor)
        root.visibility = View.VISIBLE
        root.bringToFront()
        slideIn()
        handler.removeCallbacks(ticker)
        handler.postDelayed(ticker, TICK_MS)
        onVisibility(true)
    }

    fun hide() {
        if (!open) return
        open = false
        handler.removeCallbacks(ticker)
        DropDown.close()
        // An armed exit does not wait for the next opening.
        exitConfirm.reset()
        handler.removeCallbacks(exitDisarm)
        paintExit(false)
        host.ticks.clear()
        sheet.animate().translationX(sheet.width.coerceAtLeast(sheetWidth) * outDir).setDuration(SLIDE_OUT_MS)
            .setInterpolator(Motion.EASE).withLayer()
            .withEndAction { if (!open) root.visibility = View.GONE }.start()
        // The game gets its controls and its focus back at once, not when the slide ends.
        onVisibility(false)
    }

    // The initializer block is the last thing in the class on purpose: Kotlin runs property initializers and init
    // blocks in the order they are written, so what is built here may use any property declared above. Twice
    // (0.1.107 and 0.1.114 of CyPort) a property declared below such a block was still null when a page was built,
    // and the game activity crashed at launch. Pages themselves are built when the panel opens, not here.
    init {
        root.addView(sheet, FrameLayout.LayoutParams(sheetWidth, FrameLayout.LayoutParams.MATCH_PARENT, Gravity.END))
        arrange()
        // A block the model lists and no page draws would be a setting that went missing without a word: say so once.
        val undrawn = OverlayModel.ITEMS.map { it.id }.filter { it !in OverlayPages.drawn }
        if (undrawn.isNotEmpty()) MachlatorJni.nativeLogLine("Overlay: blocks without a view: ${undrawn.joinToString()}")
    }
}
