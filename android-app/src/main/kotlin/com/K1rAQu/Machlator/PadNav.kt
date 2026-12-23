package com.K1rAQu.Machlator

import android.animation.ValueAnimator
import android.app.Activity
import android.graphics.Canvas
import android.graphics.ColorFilter
import android.graphics.Paint
import android.graphics.PixelFormat
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.drawable.Drawable
import android.graphics.drawable.RippleDrawable
import android.view.InputDevice
import android.view.KeyEvent
import android.view.Menu
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.ViewTreeObserver
import android.view.Window
import android.view.inputmethod.InputMethodManager
import android.webkit.WebView
import android.widget.CompoundButton
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.TextView
import kotlin.math.abs

/** A view that is one stop for the ring however many views it is made of. */
interface PadStop {
    /** What the ring goes around. */
    fun padView(): View
    fun padPress()
    /** Left (-1) or right (1) was pushed; false = the ring goes on. */
    fun padArrow(dx: Int): Boolean
}

/** What the X button does with a view (its [View.getTag]): the view is then one stop, the buttons in it are not. */
class PadAction(val label: String, val run: () -> Unit)

/** What the buttons do on a screen of the launcher, besides moving the ring and pressing what is in it. */
abstract class PadHost {
    /** Where the ring moves; null = nowhere now (a game is being started). An open list or sheet comes before it. */
    abstract fun scope(): View?
    /** What is on the screen, in a word: the ring returns to where it stood on each. */
    abstract fun screen(): String
    abstract fun canBack(): Boolean
    abstract fun back()
    /** Where the ring stands on a screen not seen before; null = the first large thing on it. */
    open fun first(): View? = null
    /** The list beside the page: "back" goes to it first. */
    open fun side(): View? = null
    open fun canSearch(): Boolean = false
    open fun search() {}
    /** LB (-1) and RB (1). */
    open fun shoulder(dir: Int) {}
    /** LT (-1) and RT (1), and what they do; "" = nothing here. */
    open val triggers: String get() = ""
    open fun trigger(dir: Int) {}
    /** X, where the thing in the ring has nothing of its own for it. */
    open fun action(): PadAction? = null
    /** The menu button, where the thing in the ring has no menu. False = there is none. */
    open fun hasMenu(): Boolean = false
    open fun menu() {}
    /** The gamepad is this screen's now. Over a game it is the game's most of the time: say so when that changes ([PadNav.turn]). */
    open fun takes(): Boolean = true
    /** What the strip calls "back". */
    open val backLabel: String get() = str(R.string.back)
    /** The strip of hints came or went ([PadNav.stripHeight]). */
    open fun stripChanged() {}
}

/**
 * The launcher under a gamepad (or the arrows of a keyboard): a ring goes from one thing to the next, and the buttons do
 * what the strip at the foot of the screen says. It works from what is on the screen, so a page needs nothing of its own for it;
 * what a page can add is [PadHost]'s and [PadAction]'s. Android's own focus is not used: it has no look in this
 * launcher, and in touch mode, which most of the launcher is used in, a view may not even have it. A touch puts the
 * ring away. The windows of the system (its questions, its pickers) and web pages are left to Android.
 */
class PadNav private constructor(private val window: Window, private val activity: Activity, private val host: PadHost?) {
    companion object {
        /** The gamepad was used last, not the screen. Shared by all screens: the next one opens with its ring. */
        var using = false
            private set

        fun screen(activity: Activity, host: PadHost): PadNav = PadNav(activity.window, activity, host).apply { hook() }

        /** A window of the launcher's own over a screen ([UiKit.dialog]); "back" does there what Android's Back does. */
        fun watch(window: Window, activity: Activity) { PadNav(window, activity, null).hook() }

        /** A button that is the point of its window: the ring starts on it. */
        val FIRST = Any()

        private const val HOLD_MS = 380L
        private const val REPEAT_MS = 95L
        private const val SLIDE_MS = 140L
        private const val TRIGGER_MS = 200L
        private const val STICK_ON = 0.5f
        private const val STICK_OFF = 0.35f
    }

    private val d = activity.resources.displayMetrics.density
    private fun dp(v: Int): Int = (v * d).toInt()
    private val decor = window.decorView as FrameLayout
    private lateinit var original: Window.Callback

    /** A thing the ring can stand on: [view] is pressed, the ring goes around [box]. */
    private class Stop(val view: View, val box: View, val group: View)
    /** Where the ring stood: what was there and its place. */
    private class Spot(val name: String, val box: PadGeometry.Box)

    private var current: View? = null
    private var spot: Spot? = null
    private var scopeNow: View? = null
    private var screenNow = ""
    private val spots = HashMap<String, Spot>()
    private var focused = false
    private val open: Boolean get() = host == null || host.takes()
    private val showing: Boolean get() = using && focused && open

    // ---- the window

    private fun hook() {
        original = window.callback ?: return
        window.callback = Hook(original, this)
        decor.addView(sink, FrameLayout.LayoutParams(1, 1))
        decor.overlay.add(ring)
        decor.viewTreeObserver.addOnGlobalLayoutListener { stale = true }
        decor.viewTreeObserver.addOnPreDrawListener(ViewTreeObserver.OnPreDrawListener { follow(); true })
        decor.viewTreeObserver.addOnGlobalFocusChangeListener { _, now ->
            if (now is EditText) { if (showing) stand(now) } else if (now == null) decor.post { holdFocus() }
        }
        holdFocus()
    }

    private fun holdFocus() { if (open && decor.findFocus() == null) sink.requestFocus() }

    /** The gamepad has gone from the game to what lies over it, or back ([PadHost.takes]). [byPad]: a button of it did that, so the ring is there at once. */
    fun turn(byPad: Boolean) {
        if (open) {
            if (byPad) using = true
            holdFocus()
        } else {
            stopRepeat()
            stick = 0
        }
        changed()
    }

    /**
     * Holds Android's focus while no field has it. The first arrow key in touch mode is otherwise used up by giving the
     * focus to some view, and that view would then answer the keys as well.
     */
    private val sink = View(activity).apply {
        isFocusable = true
        isFocusableInTouchMode = true
        defaultFocusHighlightEnabled = false
        importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
    }

    /** The window's callback with the gamepad taken out of it. The two methods with a body in the interface are not passed on by "by". */
    private class Hook(private val to: Window.Callback, private val nav: PadNav) : Window.Callback by to {
        override fun dispatchKeyEvent(e: KeyEvent): Boolean = nav.onKey(e) || to.dispatchKeyEvent(e)
        override fun dispatchGenericMotionEvent(e: MotionEvent): Boolean = nav.onMotion(e) || to.dispatchGenericMotionEvent(e)
        override fun dispatchTouchEvent(e: MotionEvent): Boolean { nav.onTouch(e); return to.dispatchTouchEvent(e) }
        override fun onWindowFocusChanged(hasFocus: Boolean) { nav.onFocus(hasFocus); to.onWindowFocusChanged(hasFocus) }
        override fun onProvideKeyboardShortcuts(data: MutableList<android.view.KeyboardShortcutGroup>?, menu: Menu?, deviceId: Int) =
            to.onProvideKeyboardShortcuts(data, menu, deviceId)
        override fun onPointerCaptureChanged(hasCapture: Boolean) = to.onPointerCaptureChanged(hasCapture)
    }

    private fun onFocus(has: Boolean) {
        focused = has
        if (!has) stopRepeat()
        changed()
    }

    private fun onTouch(e: MotionEvent) {
        if (e.actionMasked != MotionEvent.ACTION_DOWN || !using) return
        using = false
        stopRepeat()
        changed()
    }

    /** The gamepad is used. True = it was already (else the ring has just come up, and this press only showed it). */
    private fun wake(): Boolean {
        if (using) return true
        using = true
        changed()
        return false
    }

    /** The ring or the strip comes or goes. */
    private fun changed() {
        stale = true
        if (showing) follow() else ring.hide()
        fitStrip()
        decor.invalidate()
    }

    // ---- what there is to press

    /** An open list or sheet of this window, else the screen (or the window itself). */
    private fun layer(): View? = (DropDown.layer ?: Sheet.layer)?.takeIf { it.rootView === decor }
    private fun scope(): View? = layer() ?: if (host != null) host.scope() else decor

    private fun stops(): List<Stop> {
        val out = ArrayList<Stop>()
        val scope = scope() as? ViewGroup ?: return out
        for (i in 0 until scope.childCount) collect(scope.getChildAt(i), scope, false, out)
        return out
    }

    private fun collect(v: View, group: View, inside: Boolean, out: ArrayList<Stop>) {
        if (v.visibility != View.VISIBLE || v.width == 0 || v.height == 0 || v === sink) return
        if (v is PadStop) { out += Stop(v, v.padView(), group); return }
        // Upright the bar of destinations is not walked to: LB and RB turn it.
        if (v is NavBar && !v.rail) return
        // A switch in a row that can be pressed is the row's.
        val stop = v.isEnabled && (v is SeekBar || v is EditText || v.hasOnClickListeners() || v is CompoundButton && !inside)
        if (stop) out += Stop(v, frameOf(v), group)
        if (v !is ViewGroup || v is WebView || stop && v.tag is PadAction) return
        // The page that is on its way out is not walked on.
        if (v is PageHost) { v.page?.let { collect(it, group, inside, out) }; return }
        val g = if (v is ScrollView || v is NavBar || v is SectionSide) v else group
        for (i in 0 until v.childCount) collect(v.getChildAt(i), g, inside || stop, out)
    }

    /** The bar a search field stands in, not the bare text. */
    private fun frameOf(v: View): View = if (v is EditText && v.background == null) v.parent as? View ?: v else v

    private val at = IntArray(2)
    private val origin = IntArray(2)
    private fun rectOf(v: View): Rect {
        v.getLocationInWindow(at)
        decor.getLocationInWindow(origin)
        val x = at[0] - origin[0]
        val y = at[1] - origin[1]
        return Rect(x, y, x + (v.width * v.scaleX).toInt(), y + (v.height * v.scaleY).toInt())
    }

    private fun boxOf(s: Stop, groups: ArrayList<View>): PadGeometry.Box {
        val g = groups.indexOfFirst { it === s.group }.let { if (it >= 0) it else { groups += s.group; groups.size - 1 } }
        return rectOf(s.box).let { PadGeometry.Box(it.left, it.top, it.right, it.bottom, g) }
    }

    private fun boxes(all: List<Stop>): List<PadGeometry.Box> = ArrayList<View>().let { groups -> all.map { boxOf(it, groups) } }

    /** What a view is called: its description, else the first text in it. */
    private fun nameOf(v: View): String = v.contentDescription?.toString() ?: textIn(v)
    private fun textIn(v: View): String {
        if (v is EditText) return "field"
        if (v is TextView) return v.text?.toString() ?: ""
        if (v is ViewGroup) for (i in 0 until v.childCount) textIn(v.getChildAt(i)).let { if (it.isNotEmpty()) return it }
        return ""
    }

    // ---- where the ring stands

    /** Something was laid out anew since the ring was last looked at. */
    private var stale = true

    private fun lives(v: View, scope: View): Boolean {
        if (!v.isShown || !v.isEnabled || v.width == 0) return false
        var p: View? = v
        while (p != null && p !== scope) {
            val up = p.parent as? View
            if (up is PageHost && up.page !== p) return false
            p = up
        }
        return p === scope
    }

    /** Before each frame: the ring keeps to its view while pages scroll and move, and finds another when that one is gone. */
    private fun follow() {
        if (!showing) return
        val scope = scope()
        val screen = if (layer() == null) host?.screen() ?: "window" else ""
        if (scope !== scopeNow || screen != screenNow) {
            if (screenNow.isNotEmpty()) spot?.let { spots[screenNow] = it }
            scopeNow = scope
            screenNow = screen
            current = null
            spot = spots[screen]
            stale = true
        }
        if (scope == null) { ring.hide(); fitStrip(); return }
        val now = current
        if (now == null || !lives(now, scope)) {
            if (!stale) return
            stale = false
            val all = stops()
            val was = spot
            val to = if (was == null) first(all) else {
                val bs = boxes(all)
                val same = all.indices.filter { nameOf(all[it].view) == was.name }
                if (same.isNotEmpty()) all[same[PadGeometry.nearest(was.box, same.map { bs[it] })]] else all.getOrNull(PadGeometry.nearest(was.box, bs))
            }
            current = to?.view
            if (to == null) { ring.hide(); fitStrip(); return }
            if (was == null) into(to.view) else ring.jump()
        }
        val v = current ?: return
        val box = if (v is PadStop) v.padView() else frameOf(v)
        val r = rectOf(box)
        spot = Spot(nameOf(v), PadGeometry.Box(r.left, r.top, r.right, r.bottom))
        ring.around(box, r)
        fitStrip()
    }

    private fun first(all: List<Stop>): Stop? {
        if (layer() != null) return all.firstOrNull { it.view.isSelected } ?: all.firstOrNull { it.view.tag === FIRST } ?: all.firstOrNull()
        if (host == null) return all.firstOrNull { it.view is EditText } ?: all.firstOrNull { it.view.tag === FIRST } ?: all.firstOrNull()
        val named = host.first()
        return all.firstOrNull { it.view === named } ?: all.firstOrNull { it.group !is NavBar && it.group !is SectionSide && it.box.width > decor.width * 0.4f }
            ?: all.firstOrNull { it.group !is NavBar } ?: all.firstOrNull()
    }

    private fun stand(v: View) {
        if (current === v) return
        current = v
        decor.invalidate()
    }

    /** Scrolls [v] into sight. */
    private fun into(v: View, smooth: Boolean = true) {
        val box = if (v is PadStop) v.padView() else v
        var p = box.parent
        while (p is ViewGroup) {
            if (p is ScrollView || p is HorizontalScrollView) {
                val r = Rect()
                box.getDrawingRect(r)
                runCatching { p.offsetDescendantRectToMyCoords(box, r) }.onFailure { return }
                val inner = p.getChildAt(0) ?: return
                if (p is ScrollView) {
                    val seen = p.height - p.paddingTop - p.paddingBottom
                    val to = PadGeometry.scrollTo(r.top - p.paddingTop, r.bottom - p.paddingTop, p.scrollY, seen, inner.height - seen, dp(28), dp(120))
                    if (to != p.scrollY) if (smooth) p.smoothScrollTo(0, to) else p.scrollTo(0, to)
                } else if (p is HorizontalScrollView) {
                    val to = PadGeometry.scrollTo(r.left, r.right, p.scrollX, p.width, inner.width - p.width, dp(24), dp(40))
                    if (to != p.scrollX) p.smoothScrollTo(to, 0)
                }
            }
            p = p.parent
        }
    }

    // ---- the keys

    private val held = HashSet<Int>()

    /** Android looks after a window with a web page in it: its keys walk the page's links. */
    private fun web(v: View = decor): Boolean = v.visibility == View.VISIBLE &&
        (v is WebView || v is ViewGroup && (0 until v.childCount).any { web(v.getChildAt(it)) })

    private fun typing(): EditText? = decor.findFocus() as? EditText

    private fun onKey(e: KeyEvent): Boolean {
        if (!open) {
            // The press that closed the panel ends here, not in the game.
            if (e.keyCode !in held) return false
            if (e.action == KeyEvent.ACTION_UP) held -= e.keyCode
            return true
        }
        val pad = KeyEvent.isGamepadButton(e.keyCode) || e.isFromSource(InputDevice.SOURCE_GAMEPAD) || e.isFromSource(InputDevice.SOURCE_JOYSTICK)
        val known = when (e.keyCode) {
            KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_DPAD_DOWN, KeyEvent.KEYCODE_DPAD_LEFT, KeyEvent.KEYCODE_DPAD_RIGHT,
            KeyEvent.KEYCODE_DPAD_CENTER, KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> pad || typing() == null
            KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_Y,
            KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_BUTTON_R1, KeyEvent.KEYCODE_BUTTON_L2, KeyEvent.KEYCODE_BUTTON_R2,
            KeyEvent.KEYCODE_BUTTON_START -> true
            else -> false
        }
        if (!known || web()) return false
        when (e.action) {
            KeyEvent.ACTION_DOWN -> if (e.repeatCount == 0) {
                held += e.keyCode
                PadLook.seen(e.device)
                press(e.keyCode)
            }
            KeyEvent.ACTION_UP -> {
                // Its press went to another window: nothing here.
                if (!held.remove(e.keyCode)) return false
                if (arrow(e.keyCode) == heading) stopRepeat()
            }
        }
        return true
    }

    /** The direction of an arrow key as x + 3 * y, 0 = it is none. */
    private fun arrow(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_DPAD_LEFT -> -1
        KeyEvent.KEYCODE_DPAD_RIGHT -> 1
        KeyEvent.KEYCODE_DPAD_UP -> -3
        KeyEvent.KEYCODE_DPAD_DOWN -> 3
        else -> 0
    }

    private fun press(code: Int) {
        val way = arrow(code)
        if (way != 0) { head(way); return }
        when (code) {
            KeyEvent.KEYCODE_DPAD_CENTER, KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> if (wake()) choose()
            KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B ->
                if ((code == KeyEvent.KEYCODE_BUTTON_B) == PadLook.eastChooses(activity)) { if (wake()) choose() } else { wake(); leave() }
            KeyEvent.KEYCODE_BUTTON_X -> { wake(); own() }
            KeyEvent.KEYCODE_BUTTON_Y -> { wake(); if (plain() && host?.canSearch() == true) host.search() }
            KeyEvent.KEYCODE_BUTTON_START -> { wake(); menu() }
            KeyEvent.KEYCODE_BUTTON_L1 -> { wake(); if (plain()) host?.shoulder(-1) }
            KeyEvent.KEYCODE_BUTTON_R1 -> { wake(); if (plain()) host?.shoulder(1) }
            KeyEvent.KEYCODE_BUTTON_L2 -> trigger(-1)
            KeyEvent.KEYCODE_BUTTON_R2 -> trigger(1)
        }
        stale = true
        decor.invalidate()
    }

    /** The screen itself is in front: no list, no sheet, and it is not on its way into a game. */
    private fun plain(): Boolean = host != null && layer() == null && host.scope() != null

    private var triggeredAt = 0L

    /** Many pads send both a key and an axis for a trigger: one of the two counts. */
    private fun trigger(dir: Int) {
        val now = android.os.SystemClock.uptimeMillis()
        if (now - triggeredAt < TRIGGER_MS) return
        triggeredAt = now
        wake()
        if (plain() && host?.triggers?.isNotEmpty() == true) host.trigger(dir)
    }

    private var leftTrigger = false
    private var rightTrigger = false

    /** The sticks, the triggers and the d-pads that are an axis. */
    private fun onMotion(e: MotionEvent): Boolean {
        if (!open || !e.isFromSource(InputDevice.SOURCE_JOYSTICK) || e.action != MotionEvent.ACTION_MOVE || web()) return false
        val hatX = e.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hatY = e.getAxisValue(MotionEvent.AXIS_HAT_Y)
        val x = if (abs(hatX) > 0.5f) hatX else if (abs(hatY) > 0.5f) 0f else e.getAxisValue(MotionEvent.AXIS_X)
        val y = if (abs(hatY) > 0.5f) hatY else if (abs(hatX) > 0.5f) 0f else e.getAxisValue(MotionEvent.AXIS_Y)
        val far = maxOf(abs(x), abs(y))
        val way = when {
            far < (if (stick != 0) STICK_OFF else STICK_ON) -> 0
            abs(x) > abs(y) -> if (x > 0) 1 else -1
            else -> if (y > 0) 3 else -3
        }
        if (way != stick) {
            stick = way
            if (way != 0) { PadLook.seen(e.device); head(way) } else stopRepeat()
        }
        val l = maxOf(e.getAxisValue(MotionEvent.AXIS_LTRIGGER), e.getAxisValue(MotionEvent.AXIS_BRAKE)) > 0.5f
        val r = maxOf(e.getAxisValue(MotionEvent.AXIS_RTRIGGER), e.getAxisValue(MotionEvent.AXIS_GAS)) > 0.5f
        if (l && !leftTrigger) trigger(-1)
        if (r && !rightTrigger) trigger(1)
        leftTrigger = l
        rightTrigger = r
        return true
    }

    /** Where the stick is pushed, as [arrow] says it. */
    private var stick = 0

    // ---- moving, with a repeat of its own for a held direction

    private var heading = 0
    private var repeats = 0
    private val again = object : Runnable {
        override fun run() {
            if (!showing || heading == 0) return
            repeats++
            step(heading)
            decor.postDelayed(this, REPEAT_MS)
        }
    }

    private fun head(way: Int) {
        stopRepeat()
        heading = way
        if (wake()) step(way)
        decor.postDelayed(again, HOLD_MS)
    }

    private fun stopRepeat() {
        heading = 0
        repeats = 0
        decor.removeCallbacks(again)
    }

    private fun step(way: Int) {
        val dx = if (abs(way) == 1) way else 0
        val dy = way / 3
        typing()?.let { drop(it) }
        follow()
        val v = current
        if (v is PadStop && dx != 0 && v.padArrow(dx)) return
        if (v is SeekBar && dx != 0) { slide(v, dx); return }
        val all = stops()
        val from = all.indexOfFirst { it.view === v }
        if (from < 0) { stale = true; decor.invalidate(); return }
        val i = PadGeometry.next(from, boxes(all), dx, dy)
        if (i < 0) {
            // Nothing further to stand on, but maybe something further to read.
            if (dy != 0) (all[from].group as? ScrollView)?.smoothScrollBy(0, dy * dp(140))
            return
        }
        var to = all[i]
        // A list of places is entered at the place one is at.
        if (to.group !== all[from].group && (to.group is NavBar || to.group is SectionSide))
            all.firstOrNull { it.group === to.group && it.view.isSelected }?.let { to = it }
        stand(to.view)
        into(to.view)
    }

    private fun slide(bar: SeekBar, dx: Int) {
        // A bar held for longer goes faster: some have hundreds of steps.
        bar.keyProgressIncrement = if (repeats > 12) maxOf(1, bar.max / 40) else 1
        val code = if (dx < 0) KeyEvent.KEYCODE_DPAD_LEFT else KeyEvent.KEYCODE_DPAD_RIGHT
        bar.onKeyDown(code, KeyEvent(KeyEvent.ACTION_DOWN, code))
        (bar as? StepBar)?.settle()
    }

    // ---- the buttons

    private fun choose() {
        follow()
        when (val v = current ?: return) {
            is PadStop -> v.padPress()
            is SeekBar -> {}
            is EditText -> {
                v.requestFocus()
                v.setSelection(v.text.length)
                keyboard().showSoftInput(v, 0)
            }
            else -> {
                v.drawableHotspotChanged(v.width / 2f, v.height / 2f)
                v.isPressed = true
                v.postDelayed({ v.isPressed = false }, 120L)
                v.performClick()
            }
        }
    }

    private fun keyboard() = activity.getSystemService(InputMethodManager::class.java)

    private fun drop(field: EditText) {
        keyboard().hideSoftInputFromWindow(field.windowToken, 0)
        sink.requestFocus()
    }

    private fun leave() {
        typing()?.let { drop(it); return }
        if (layer() != null) { if (!DropDown.close()) Sheet.close(); return }
        if (host == null) {
            // What Android's own Back does in this window, and what its owner made of it.
            val t = android.os.SystemClock.uptimeMillis()
            original.dispatchKeyEvent(KeyEvent(t, t, KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_BACK, 0))
            original.dispatchKeyEvent(KeyEvent(t, t, KeyEvent.ACTION_UP, KeyEvent.KEYCODE_BACK, 0))
            return
        }
        if (host.scope() == null) return
        val side = host.side()
        if (side != null && side.isShown) {
            val all = stops()
            val row = all.firstOrNull { it.group === side && it.view.isSelected } ?: all.firstOrNull { it.group === side }
            if (row != null && all.none { it.view === current && it.group === side }) {
                stand(row.view)
                into(row.view)
                return
            }
        }
        if (host.canBack()) host.back()
    }

    private fun own() {
        follow()
        val a = current?.tag as? PadAction ?: if (plain()) host?.action() else null
        a?.run?.invoke()
    }

    private fun hasOwnMenu(v: View?): Boolean = v != null && v !is EditText && v.isLongClickable

    private fun menu() {
        if (!plain()) return
        follow()
        val v = current
        if (v != null && hasOwnMenu(v)) v.performLongClick() else if (host?.hasMenu() == true) host.menu()
    }

    // ---- the ring

    private val ring = Ring()

    private inner class Ring : Drawable() {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = 3 * d }
        private val glow = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = 7 * d }
        private val to = RectF()
        private val from = RectF()
        private val shown = RectF()
        private var radius = 0f
        private var on = false
        private var target: View? = null
        private var share = 1f
        private var anim: ValueAnimator? = null

        fun hide() {
            if (!on) return
            on = false
            target = null
            anim?.cancel()
            invalidateSelf()
        }

        /** The view was replaced where it stood: no slide. */
        fun jump() { target = null }

        fun around(v: View, r: Rect) {
            // A row of a card has its words at its very edge: the ring keeps clear of them.
            val out = if (v.paddingLeft == 0 && v.background == null && v.width > dp(160)) dp(9) else dp(3)
            if (v !== target) {
                val slides = on && target != null
                target = v
                anim?.cancel()
                share = 1f
                if (slides) {
                    from.set(shown)
                    share = 0f
                    anim = ValueAnimator.ofFloat(0f, 1f).apply {
                        duration = SLIDE_MS
                        interpolator = Motion.EASE
                        addUpdateListener { share = it.animatedValue as Float; decor.invalidate() }
                        start()
                    }
                }
                radius = cornerOf(v)
            }
            to.set(r.left - out.toFloat(), r.top - dp(3).toFloat(), r.right + out.toFloat(), r.bottom + dp(3).toFloat())
            val l = from.left + (to.left - from.left) * share
            val t = from.top + (to.top - from.top) * share
            val e = from.right + (to.right - from.right) * share
            val b = from.bottom + (to.bottom - from.bottom) * share
            if (on && shown.left == l && shown.top == t && shown.right == e && shown.bottom == b) return
            on = true
            shown.set(l, t, e, b)
            // Drawn with the frame that is being prepared; the whole window, so nothing of the old place stays.
            setBounds(0, 0, decor.width, decor.height)
            invalidateSelf()
        }

        /** The corners of what is in the ring, from the shapes the launcher draws with. */
        private fun cornerOf(v: View): Float {
            val shape = ((v.foreground as? RippleDrawable)?.findDrawableByLayerId(android.R.id.mask) as? RoundDrawable)
                ?: (v.background as? RoundDrawable)
            return (shape?.radius ?: if (v.height <= dp(46)) v.height / 2f else 18 * d) + 3 * d
        }

        override fun draw(canvas: Canvas) {
            if (!on) return
            val c = radius.coerceAtMost(minOf(shown.width(), shown.height()) / 2f)
            glow.color = Ui.alpha(Ui.ACCENT, 0x40)
            paint.color = Ui.ACCENT
            canvas.drawRoundRect(shown, c, c, glow)
            canvas.drawRoundRect(shown, c, c, paint)
        }

        override fun setAlpha(alpha: Int) {}
        override fun setColorFilter(colorFilter: ColorFilter?) {}
        @Deprecated("Deprecated in Java")
        override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
    }

    // ---- the hints

    /** The strip at the foot of the screen; the screen puts it there. */
    val strip: PadStrip by lazy { PadStrip(activity).apply { visibility = View.GONE } }
    private var bottom = 0

    /** The system's bars: the strip stands clear of them. */
    fun fit(left: Int, right: Int, bottom: Int) {
        this.bottom = bottom
        strip.setPadding(left, 0, right, bottom)
        strip.layoutParams?.let { lp -> val h = dp(PadStrip.HIGH) + bottom; if (lp.height != h) { lp.height = h; strip.layoutParams = lp } }
    }

    /** What the strip takes at the foot, the system's bar included; 0 = it is not there. */
    val stripHeight: Int get() = if (host != null && strip.visibility == View.VISIBLE) dp(PadStrip.HIGH) + bottom else 0

    private fun fitStrip() {
        if (host == null) return
        // A window over the screen takes the focus, not the strip's place under it.
        val on = using && PadLook.hints(activity) && host.scope() != null && (focused || strip.visibility == View.VISIBLE)
        if (on && focused) strip.show(hints())
        val now = if (on) View.VISIBLE else View.GONE
        if (strip.visibility == now) return
        strip.visibility = now
        host.stripChanged()
    }

    /** What each button does right now, the ones that matter most first. */
    private fun hints(): List<Pair<PadLook.Button, String>> {
        val out = ArrayList<Pair<PadLook.Button, String>>()
        val v = current
        val plain = plain()
        if (v is SeekBar) out += PadLook.Button.SIDEWAYS to str(R.string.change)
        else if (v != null) out += PadLook.Button.CHOOSE to str(R.string.pad_choose)
        if (!plain || host?.canBack() == true) out += PadLook.Button.BACK to if (plain && host != null) host.backLabel else str(R.string.back)
        (v?.tag as? PadAction ?: if (plain) host?.action() else null)?.let { out += PadLook.Button.WEST to it.label }
        if (plain && host != null) {
            if (host.canSearch()) out += PadLook.Button.NORTH to str(R.string.pad_search)
            if (hasOwnMenu(v) || host.hasMenu()) out += PadLook.Button.MENU to str(R.string.menu)
            if (host.triggers.isNotEmpty()) out += PadLook.Button.TRIGGERS to host.triggers
            out += PadLook.Button.SHOULDERS to str(R.string.pad_sections)
        }
        return out
    }
}

/** A [SeekBar] that the arrows of a gamepad move as well: [done] is told a moment after the last of them. */
class StepBar(ctx: android.content.Context) : SeekBar(ctx) {
    var done: () -> Unit = {}
    private val tell = Runnable { done() }
    fun settle() {
        removeCallbacks(tell)
        postDelayed(tell, 450L)
    }

    override fun onDetachedFromWindow() {
        if (removeWaiting()) done()
        super.onDetachedFromWindow()
    }

    private fun removeWaiting(): Boolean = (handler?.hasCallbacks(tell) == true).also { removeCallbacks(tell) }
}
