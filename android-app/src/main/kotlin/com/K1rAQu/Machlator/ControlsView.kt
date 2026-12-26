package com.K1rAQu.Machlator

import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PointF
import android.graphics.Rect
import android.graphics.RectF
import android.os.Build
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min

/**
 * The on-screen controls of a game: one view that draws and runs whatever a [ControlProfile] describes.
 *
 * What fingers do is ControlsEngine (no Android in it): this view hands it the touches and the time, draws its items
 * with ControlPainter and passes its output on: a layout of the virtual controller feeds the runtime's GCController
 * (MachlatorJni.nativeSetGamepadState); keys and the mouse go out as AppKit events (nativeKey / nativeMouse*). A
 * keyboard-and-mouse layout has, like a mouse, two states picked by what the game does with its cursor
 * (nativeGetCursorMode):
 *  - gameplay (cursor locked): a swipe on the free part of the screen, or inside the layout's camera area, turns the
 *    camera (mouse deltas);
 *  - menus (cursor free): a finger is the cursor: tap = click, drag = drag with the left button, two fingers = wheel; or,
 *    in the mouse mode (LiveSettings.pointerMouse), it steers a pointer of its own ([pointerView]).
 * A layout may mix both kinds of controls; the kind of the profile decides only that free-screen behaviour.
 *
 * Editor ([editing] = true): touches no longer reach the game. One finger selects and drags a control (it lines up
 * with the screen's middle, with other controls and with a grid), the handle at its corner or a pinch changes its
 * size; a finger that stays on a control begins to gather several, which then move and scale as one; one that stays on
 * an empty place asks for something to put there. ControlsEditor adds, changes and removes controls. Every change is
 * written into the profile's elements; the owner saves the profiles.
 *
 * [offline]: the launcher's editor, with no game and no runtime in the process: nothing is sent.
 */
class ControlsView(ctx: Context, private val offline: Boolean = false) : View(ctx), ControlSink {
    private companion object {
        const val FADE_MS = 350L
        const val POLL_MS = 150L
        const val NUDGE_MS = 500L
        const val TICK_MS = 8L
        /** The editor's grid, layout units. */
        const val GRID_UNITS = 1f
        /** How long a finger stays before it means something else than a tap. */
        const val HOLD_MS = 380L
    }

    val engine = ControlsEngine(this)
    private val painter = ControlPainter()

    var profile: ControlProfile? = null
        set(v) {
            field = v
            chosen = emptyList()
            gathering = false
            engine.setProfile(v)
            applyLayout()
            poll()
            onSelectionChanged?.invoke(chosen)
        }

    /** The profile's elements changed (added, removed, restyled, reset): build the items again. */
    fun rebuild() {
        val were = chosen.map { it.el }
        engine.rebuild()
        chosen = were.mapNotNull { e -> engine.items.firstOrNull { it.el === e } }
        if (chosen.isEmpty()) gathering = false
        applyLayout()
        onSelectionChanged?.invoke(chosen)
    }

    /** A control's size, look or binding changed in the editor: lay out and draw again (the selection stays). */
    fun elementChanged() = applyLayout()

    /** Controls drawn and active. Off: only the gear and the keyboard button are left (a controller, or a keyboard and mouse, plays). */
    var controlsEnabled = true
        set(v) {
            if (field == v) return
            field = v
            engine.reset()
            engine.enabled = v
            wake()
            placeViews()
            invalidate()
        }

    /** The gear was tapped: GameActivity opens the settings panel. */
    var onGearTap: (() -> Unit)? = null

    /** The keyboard button was tapped: GameActivity shows or hides the Android keyboard. */
    var onKeyboardTap: (() -> Unit)? = null

    /** The "next layout" button was tapped: GameActivity puts the game's next layout on screen. */
    var onSwitchLayout: (() -> Unit)? = null

    /** The touch / mouse button was tapped: GameActivity switches the setting. */
    var onPointerMode: (() -> Unit)? = null

    /** Look sensitivity, percent (LiveSettings.lookSens). */
    var lookSens: Int
        get() = engine.lookSens
        set(v) { engine.lookSens = v }

    /** A free cursor: a pointer the finger steers instead of a cursor under the finger (LiveSettings.pointerMouse). */
    var pointerMouse: Boolean
        get() = engine.pointerMouse
        set(v) {
            if (engine.pointerMouse == v) return
            engine.pointerMouse = v
            placeViews()
            invalidate()
        }

    /** Who takes the virtual controller's state: the game's controller, or the mouse and keys made of it (PadRouter). */
    var padOutput = PadOutput { buttons, lx, ly, rx, ry, lt, rt -> MachlatorJni.nativeSetGamepadState(buttons, lx, ly, rx, ry, lt, rt) }

    /** Speed of that pointer, percent (LiveSettings.pointerSpeed). */
    var pointerSpeed: Int
        get() = engine.pointerSpeed
        set(v) { engine.pointerSpeed = v }

    /**
     * The pointer of the mouse mode. A view of its own, the size of the arrow, moved by its translation: the controls are
     * not drawn again for every step of the finger, and their opacity and fading do not touch it.
     */
    val pointerView = PointerView(ctx)

    /**
     * Sticks under a finger, for the same reason: this view is as large as the screen, and a held stick changes with every step
     * of the finger. Up to 0.5.89 all controls were drawn again, over the whole screen, for each. Only a stick that touches no
     * other control goes there (ControlsEngine.liesClear), so the picture is the same; the others are drawn here.
     */
    val stickViews = List(2) { StickView(ctx, engine, painter) }

    private fun placeSticks() {
        val on = active && !editing && visibility == VISIBLE && width > 0
        var n = 0
        for (it in engine.items) {
            if (!it.isStick) continue
            val apart = on && n < stickViews.size && stickViews[n].parent != null && engine.liesClear(it)
            if (apart) stickViews[n++].show(it, left, top)
            if (it.apart != apart) {
                it.apart = apart
                invalidate()
            }
        }
        for (i in n until stickViews.size) stickViews[i].hide()
    }

    override fun setAlpha(alpha: Float) {
        super.setAlpha(alpha)
        for (v in stickViews) v.alpha = alpha
    }

    private var cursorHidden = false

    /** Puts the views of held sticks and the pointer where the engine has them; no pointer when the mouse mode is not at work. */
    private fun placeViews() {
        placeSticks()
        val on = active && controlsEnabled && !editing && engine.steering && visibility == VISIBLE && width > 0
        if (!on) {
            if (pointerView.visibility != INVISIBLE) pointerView.visibility = INVISIBLE
            return
        }
        pointerView.setUnit(min(width, height) / 100f)
        pointerView.held = engine.mouseHeld
        val (x, y) = engine.pointerOnView()
        pointerView.placeTip(x + left, y + top)
        // The game hid the cursor (it draws its own, or wants none): ours stays, faint, so the finger knows where it is.
        pointerView.alpha = if (cursorHidden) 0.35f else 1f
        if (pointerView.visibility != VISIBLE) pointerView.visibility = VISIBLE
    }

    override fun onVisibilityChanged(changedView: View, visibility: Int) {
        super.onVisibilityChanged(changedView, visibility)
        placeViews()
    }

    /** Size of every control, 0.6..1.4 of the layout's (LiveSettings.padScale). */
    var scale = 1f
        set(v) {
            val s = v.coerceIn(0.5f, 1.6f)
            if (field == s) return
            field = s
            applyLayout()
        }

    /** Vibration when a control takes a press: 0 off, 1 light, 2 strong (LiveSettings.padHaptics). */
    var hapticLevel = 1

    /**
     * Maps a point of this view to the game picture (0..1, origin top-left). GameActivity sets it from the surface's
     * place on screen (the picture can have bars); without it the whole view is the picture.
     */
    var toGame: ((Float, Float) -> PointF)? = null
        set(v) {
            field = v
            engine.toGame = v?.let { f -> { x: Float, y: Float -> f(x, y).let { p -> p.x to p.y } } }
        }

    /** The gyroscope's settings (LiveSettings.gyro*). */
    fun setGyro(mode: Int, sens: Int, sensY: Int, invertX: Boolean, invertY: Boolean) {
        engine.gyroMode = mode
        engine.gyroSens = sens
        engine.gyroSensY = sensY
        engine.gyroInvertX = invertX
        engine.gyroInvertY = invertY
        if (mode == ControlsEngine.GYRO_OFF) engine.gyro(0f, 0f, 0f)
    }

    /** The phone turned (GyroAim): aiming, when the gyroscope is on and the layout says it works now. */
    fun gyro(yawRight: Float, pitchUp: Float, dt: Float) {
        if (!active || editing) return
        engine.gyro(yawRight, pitchUp, dt)
    }

    // ---------------------------------------------------------------- what the engine sends

    override fun key(code: Int, down: Boolean) { if (!offline) MachlatorJni.nativeKey(code, down) }
    override fun mouseButton(button: Int, down: Boolean) { if (!offline) MachlatorJni.nativeMouseButton(button, down) }
    override fun mouseMove(dx: Float, dy: Float) { if (!offline) MachlatorJni.nativeMouseMove(dx, dy) }
    override fun mouseMoveTo(nx: Float, ny: Float) { if (!offline) MachlatorJni.nativeMouseMoveTo(nx, ny) }
    override fun mousePointer(nx: Float, ny: Float, dnx: Float, dny: Float) { if (!offline) MachlatorJni.nativeMousePointer(nx, ny, dnx, dny) }
    override fun mouseScroll(dx: Float, dy: Float) { if (!offline) MachlatorJni.nativeMouseScroll(dx, dy) }
    override fun pad(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) {
        if (!offline) padOutput.state(buttons, lx, ly, rx, ry, lt, rt)
    }

    override fun service(bind: ControlElement.Bind) {
        when (bind) {
            ControlElement.Bind.SETTINGS -> onGearTap?.invoke()
            ControlElement.Bind.KEYBOARD -> onKeyboardTap?.invoke()
            ControlElement.Bind.SWITCH_LAYOUT -> onSwitchLayout?.invoke()
            ControlElement.Bind.POINTER_MODE -> onPointerMode?.invoke()
            else -> {}
        }
    }

    private val vibrator: Vibrator? by lazy {
        val v = if (Build.VERSION.SDK_INT >= 31) {
            (context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager)?.defaultVibrator
        } else {
            @Suppress("DEPRECATION")
            context.getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
        }
        v?.takeIf { it.hasVibrator() }
    }

    /** A short tick of the phone's vibrator, the way a key of the system keyboard answers. */
    override fun haptic() {
        if (hapticLevel <= 0 || editing) return
        val v = vibrator ?: return
        try {
            v.vibrate(VibrationEffect.createPredefined(
                if (hapticLevel >= 2) VibrationEffect.EFFECT_CLICK else VibrationEffect.EFFECT_TICK))
        } catch (_: RuntimeException) {
            // A vibrator the system took away: the press still counts.
        }
    }

    // ---------------------------------------------------------------- layout

    private fun applyLayout() {
        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return
        engine.layout(w, h, scale)
        painter.unit = engine.unit
        // Edge swipes over the controls must reach them, not Android's back gesture.
        val m = 4 * engine.unit
        systemGestureExclusionRects = engine.items.filter { !it.isService && !it.isTouchpad }.take(24).map {
            Rect((it.cx - it.hw - m).toInt(), (it.cy - it.hh - m).toInt(), (it.cx + it.hw + m).toInt(), (it.cy + it.hh + m).toInt())
        }
        placeViews()
        invalidate()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        applyLayout()
    }

    // ---------------------------------------------------------------- mode (gameplay / menu) of a keyboard-and-mouse layout

    private var lastNudgeMs = 0L

    /** This view is on screen with a running game: its touches are the game's, and [poller] runs. */
    var active = false
        set(v) {
            if (field == v) return
            field = v
            engine.reset()
            poll()
            placeViews()
        }

    /** The mouse mode: the game moved its cursor itself, the pointer follows it before the next finger's move counts. */
    private fun followGameCursor() {
        // Controls out of sight (a connected mouse is in use): what the game does with its cursor is KeyboardMouse's to take.
        if (!engine.steering || !controlsEnabled) return
        val at = MachlatorJni.nativeTakeCursorWarp()
        if (at != -1L) engine.pointerWarped(Float.fromBits((at ushr 32).toInt()), Float.fromBits(at.toInt()))
    }

    /**
     * Starts [poller], or stops it: a controller's layout asks the game for nothing, and nobody sees the cursor of a game
     * in the background. Until 0.5.89 it ran for those as well.
     */
    private fun poll() {
        removeCallbacks(poller)
        if (active && engine.isKbm && windowVisibility == VISIBLE) post(poller)
    }

    override fun onWindowVisibilityChanged(visibility: Int) {
        super.onWindowVisibilityChanged(visibility)
        if (visibility == VISIBLE) poll() else removeCallbacks(poller)
    }

    /** The game's cursor mode, and the moves by nothing that make the game look at it. */
    private val poller = object : Runnable {
        override fun run() {
            followGameCursor()
            val menu = MachlatorJni.nativeGetCursorMode() != 2
            if (menu != engine.menuMode) {
                engine.changeMode(menu)
                invalidate()
            }
            if (engine.steering) cursorHidden = MachlatorJni.nativeIsCursorHidden()
            // The game re-checks its cursor lock when the mouse moves. While nothing touches the screen, a zero
            // move now and then lets it say when a menu opened or closed by itself (cut-scene, load).
            val now = SystemClock.uptimeMillis()
            if (controlsEnabled && !editing && engine.pointerCount == 0 && now - lastNudgeMs >= NUDGE_MS) {
                lastNudgeMs = now
                MachlatorJni.nativeMouseMove(0f, 0f)
            }
            placeViews()
            postDelayed(this, POLL_MS)
        }
    }

    // ---------------------------------------------------------------- time: turbo, macros, sticks that move the mouse

    private var ticking = false
    private var drawnLook = 0L

    /** After a touch or a tick: a finger that turns the camera moves many times a frame and changes nothing drawn here. */
    private fun redrawIfChanged() {
        if (editing || engine.look() != drawnLook) invalidate()
    }

    private val ticker = object : Runnable {
        override fun run() {
            ticking = false
            if (!active || editing) return
            engine.tick(SystemClock.uptimeMillis())
            placeViews()
            redrawIfChanged()
            schedule()
        }
    }

    private fun schedule() {
        if (ticking || !engine.busy) return
        ticking = true
        postDelayed(ticker, TICK_MS)
    }

    // ---------------------------------------------------------------- auto-hide / opacity

    /** Milliseconds without a touch before the controls fade out (0 = always visible). */
    var autoHideMs = 5000L
        set(v) {
            field = v
            wake()
        }

    /** Opacity of the visible controls, 0.2..1. */
    var baseAlpha = 0.8f
        set(v) {
            field = v.coerceIn(0.2f, 1f)
            if (!faded) alpha = field
        }

    // A faded view still works: the first touch acts and brings the picture back.
    private var faded = false
    private val fadeOut = Runnable {
        if (editing) return@Runnable
        faded = true
        animate().alpha(0f).setDuration(FADE_MS).start()
    }

    init {
        isClickable = true
        alpha = baseAlpha
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        wake()
        poll()
    }

    override fun onDetachedFromWindow() {
        removeCallbacks(fadeOut)
        removeCallbacks(poller)
        removeCallbacks(ticker)
        ticking = false
        super.onDetachedFromWindow()
    }

    /** The window lost the focus (a system dialog, the notification shade): no "up" may come for what is held. */
    override fun onWindowFocusChanged(hasWindowFocus: Boolean) {
        super.onWindowFocusChanged(hasWindowFocus)
        if (!hasWindowFocus && !editing) reset()
    }

    /** Shows the controls now and restarts the auto-hide countdown (it only runs while no finger is down). */
    fun wake() {
        removeCallbacks(fadeOut)
        if (faded) {
            faded = false
            animate().cancel()
        }
        alpha = if (editing) 1f else baseAlpha
        if (!editing && autoHideMs > 0 && engine.pointerCount == 0) postDelayed(fadeOut, autoHideMs)
    }

    // ---------------------------------------------------------------- touches of the game

    private val fingers = Array(11) { IntArray(it) }  // by how many there are: a move comes many times a frame

    private fun controlTouch(ev: MotionEvent) {
        val now = SystemClock.uptimeMillis()
        followGameCursor()
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                // The touches of this gesture come as the screen reports them, not gathered into one event per display
                // frame: a look or stick move reaches the game up to a frame sooner (until the last finger is up).
                requestUnbufferedDispatch(ev)
                // A first finger: nothing can still be held by an earlier one whose "up" never came.
                engine.syncPointers(IntArray(0), now)
                engine.pointerDown(ev.getPointerId(0), ev.x, ev.y, now)
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                val i = ev.actionIndex
                engine.pointerDown(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
            }
            MotionEvent.ACTION_MOVE -> {
                val n = ev.pointerCount
                val ids = fingers.getOrNull(n) ?: IntArray(n)
                for (i in 0 until n) ids[i] = ev.getPointerId(i)
                engine.syncPointers(ids, now)
                for (i in 0 until ev.pointerCount) engine.pointerMove(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val i = ev.actionIndex
                engine.pointerUp(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
                if (ev.actionMasked == MotionEvent.ACTION_UP) engine.syncPointers(IntArray(0), now)
            }
            MotionEvent.ACTION_CANCEL -> engine.syncPointers(IntArray(0), now)
        }
        placeViews()
        schedule()
    }

    /** Neutral state to the game: keys, buttons, latches and sticks released. */
    fun reset() {
        engine.reset()
        placeViews()
        invalidate()
    }

    // ---------------------------------------------------------------- editor

    /** What is chosen changed: nothing, one control, or several. */
    var onSelectionChanged: ((List<ControlsEngine.Item>) -> Unit)? = null
    /** Something is about to be moved or resized; the key names the gesture (EditHistory: one step per gesture). */
    var onBeforeEdit: ((String) -> Unit)? = null
    /** The chosen control was tapped again without moving it: the editor opens its properties. */
    var onSelectedTap: ((ControlsEngine.Item) -> Unit)? = null
    /** A finger stayed on a place with no control: the editor offers what can be put there. */
    var onHoldEmpty: ((Float, Float) -> Unit)? = null
    /** A finger moves or sizes something (true), or has let go: what lies over the controls gets out of its way. */
    var onDragging: ((Boolean) -> Unit)? = null

    /** What is chosen, the one touched last at the end. */
    var chosen: List<ControlsEngine.Item> = emptyList()
        private set
    val selected: ControlsEngine.Item? get() = chosen.lastOrNull()
    /** Several are being gathered: a tap adds a control or takes it out again. */
    var gathering = false
        private set
    /** Dragged controls line up with the screen's middle, with each other and with a grid. */
    var snap = true
    /** A keyboard-and-mouse layout: only what is on screen in the game, or in menus, is shown for editing (BOTH = all of it). */
    var editMode = ControlElement.Mode.BOTH
        set(v) {
            field = v
            choose(chosen.filter { inView(it) })
        }

    private fun inView(it: ControlsEngine.Item): Boolean =
        editMode == ControlElement.Mode.BOTH || !engine.isKbm || it.isService || it.el.mode == ControlElement.Mode.BOTH || it.el.mode == editMode

    private enum class Gesture { NONE, DRAG, RESIZE, PINCH }
    private var gesture = Gesture.NONE
    private var dragPointer = -1
    private var under: ControlsEngine.Item? = null
    private var before: List<ControlsEngine.Item> = emptyList()
    private var starts: List<ControlSnap.Box> = emptyList()
    private var downX = 0f
    private var downY = 0f
    private var moved = false
    private var held = false
    private var added = false
    /** The first finger is still down and alone: what [hold] waits for. */
    private var touching = false
    private var startHw = 0f
    private var startHh = 0f
    private var pinchStartDist = 0f
    private var pinchDone = 1f
    private var guideX = Float.NaN
    private var guideY = Float.NaN

    var editing = false
        set(v) {
            if (field == v) return
            engine.reset()
            field = v
            painter.editing = v
            removeCallbacks(hold)
            gesture = Gesture.NONE
            dragPointer = -1
            guideX = Float.NaN
            guideY = Float.NaN
            gathering = false
            choose(emptyList())
            wake()
            placeViews()
            invalidate()
        }

    private fun choose(items: List<ControlsEngine.Item>) {
        chosen = items
        if (items.isEmpty()) gathering = false
        onSelectionChanged?.invoke(items)
        invalidate()
    }

    fun selectElement(el: ControlElement?) {
        gathering = false
        choose(engine.items.filter { it.el === el })
    }

    /** Several at once (copies of a group, what was chosen before an undo). */
    fun selectElements(els: List<ControlElement>) {
        gathering = els.size > 1
        choose(engine.items.filter { i -> els.any { it === i.el } })
    }

    /** A circle, a fixed stick, a d-pad: one size for both sides. */
    private fun uniform(item: ControlsEngine.Item): Boolean =
        item.isDpad || (item.isStick && !item.isFloating) || (!item.isStick && !item.isTouchpad && item.el.shape == ControlElement.Shape.CIRCLE)

    private fun resize(item: ControlsEngine.Item, hw: Float, hh: Float, even: Boolean = snap) {
        val u = engine.unit
        val lo = ControlElement.MIN_HALF * u
        val hi = (if (item.el.isZone) ControlElement.MAX_ZONE_HALF else ControlElement.MAX_HALF) * u
        var w = hw.coerceIn(lo, min(hi, width / 2f))
        var h = hh.coerceIn(lo, min(hi, height / 2f))
        if (even) {
            // Sizes in half units: two controls set by eye come out the same.
            w = (Math.round(w / u * 2f) / 2f * u).coerceAtLeast(lo)
            h = (Math.round(h / u * 2f) / 2f * u).coerceAtLeast(lo)
        }
        item.hw = w
        item.hh = if (uniform(item)) w else h
        settle(item)
        onSelectionChanged?.invoke(chosen)
    }

    /** An item's place and size on screen go into its element. */
    private fun settle(item: ControlsEngine.Item) {
        engine.clampInside(item)
        engine.commit(item)
        engine.place(item)
        invalidate()
    }

    /** Several controls grow or shrink as one picture: their sizes and the room between them. */
    private fun scaleTogether(k: Float) {
        val x = (chosen.minOf { it.cx - it.hw } + chosen.maxOf { it.cx + it.hw }) / 2f
        val y = (chosen.minOf { it.cy - it.hh } + chosen.maxOf { it.cy + it.hh }) / 2f
        for (it in chosen) {
            it.hw *= k
            it.hh *= k
            it.cx = x + (it.cx - x) * k
            it.cy = y + (it.cy - y) * k
            settle(it)
        }
        onSelectionChanged?.invoke(chosen)
    }

    /** One step larger ([dir] = 1) or smaller (-1): one control by 1 % of the screen's height, several together. */
    fun stepSize(dir: Int) {
        val one = chosen.singleOrNull()
        if (one == null) {
            if (chosen.isEmpty()) return
            onBeforeEdit?.invoke("size:several")
            scaleTogether(if (dir > 0) 1.05f else 1f / 1.05f)
            return
        }
        onBeforeEdit?.invoke("size:${one.el.id}")
        val now = one.hw * 2f / engine.unit
        val k = (Math.round(now) + dir) / now
        resize(one, one.hw * k, one.hh * k, even = false)
    }

    enum class Align { CENTER_X, CENTER_Y, MIRROR }

    /** What is chosen to the middle of the screen, or to the same place on the other side. */
    fun align(how: Align) {
        if (chosen.isEmpty()) return
        onBeforeEdit?.invoke("align")
        val x = (chosen.minOf { it.cx - it.hw } + chosen.maxOf { it.cx + it.hw }) / 2f
        val y = (chosen.minOf { it.cy - it.hh } + chosen.maxOf { it.cy + it.hh }) / 2f
        for (it in chosen) {
            when (how) {
                Align.CENTER_X -> it.cx += width / 2f - x
                Align.CENTER_Y -> it.cy += height / 2f - y
                Align.MIRROR -> it.cx = width - it.cx
            }
            settle(it)
        }
    }

    /** A free place for a control of [hw] x [hh] units, the nearest to ([x], [y]); [also]: places taken by something else. */
    fun freePlace(x: Float, y: Float, hw: Float, hh: Float, also: List<ControlSnap.Box> = emptyList()): Pair<Float, Float> {
        val u = engine.unit
        val gap = 0.8f * u
        return ControlPlace.free(x, y, hw * u + gap, hh * u + gap, boxes() + also, width.toFloat(), height.toFloat(), 1.5f * u)
    }

    /** The boxes of the controls (not of the areas things may stand on). */
    fun boxes(): List<ControlSnap.Box> = engine.items.filter { !it.el.isZone }.map(::box)

    private fun box(it: ControlsEngine.Item) = ControlSnap.Box(it.cx, it.cy, it.hw, it.hh)

    /** Puts an element (its item is built already) at a point of the screen. */
    fun putAt(el: ControlElement, x: Float, y: Float) {
        val it = engine.items.firstOrNull { it.el === el } ?: return
        it.cx = x
        it.cy = y
        settle(it)
    }

    private fun handleX(s: ControlsEngine.Item) = min(s.cx + s.hw + engine.unit, width - 2.4f * engine.unit)
    private fun handleY(s: ControlsEngine.Item) = min(s.cy + s.hh + engine.unit, height - 2.4f * engine.unit)

    /** The control under a finger in the editor: things before the areas they stand on, the smaller area first. */
    private fun pick(x: Float, y: Float): ControlsEngine.Item? {
        val slack = engine.unit * 1.5f
        // Under a finger that lies on two, the nearer middle is the one meant.
        engine.items.filter { !it.el.isZone && inView(it) && it.hit(x, y, slack) }.minByOrNull { hypot(it.cx - x, it.cy - y) }?.let { return it }
        return engine.items.filter { it.el.isZone && inView(it) && it.hit(x, y, 0f) }.minByOrNull { it.hw * it.hh }
    }

    private val hold = Runnable {
        if (!editing || !touching || moved || gesture == Gesture.PINCH || gesture == Gesture.RESIZE) return@Runnable
        held = true
        performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
        val item = under
        if (item == null || item.el.isZone) {
            gesture = Gesture.NONE
            choose(emptyList())
            onHoldEmpty?.invoke(downX, downY)
        } else if (!gathering) {
            gathering = true
            choose(before.filter { it !== item && !it.el.isZone } + item)
            starts = chosen.map(::box)
        }
    }

    private fun editTouch(ev: MotionEvent) {
        val u = engine.unit
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val x = ev.x
                val y = ev.y
                downX = x
                downY = y
                moved = false
                held = false
                added = false
                before = chosen
                val one = chosen.singleOrNull()
                if (one != null && !gathering && hypot(x - handleX(one), y - handleY(one)) <= 3.6f * u) {
                    gesture = Gesture.RESIZE
                    dragPointer = ev.getPointerId(0)
                    startHw = one.hw
                    startHh = one.hh
                    return
                }
                val item = pick(x, y)
                under = item
                gesture = Gesture.NONE
                dragPointer = -1
                if (gathering) {
                    if (item != null && item !in chosen) {
                        added = true
                        choose(chosen + item)
                    }
                } else if (item !== one) choose(listOfNotNull(item))
                // An area lies under half of the screen: the first touch only chooses it, so that it does not slide away
                // under a finger that meant something else.
                if (item != null && (!item.el.isZone || item in before)) {
                    gesture = Gesture.DRAG
                    dragPointer = ev.getPointerId(0)
                    starts = chosen.map(::box)
                }
                touching = true
                postDelayed(hold, HOLD_MS)
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                touching = false
                removeCallbacks(hold)
                if (chosen.isNotEmpty() && ev.pointerCount == 2) {
                    pinchStartDist = hypot(ev.getX(0) - ev.getX(1), ev.getY(0) - ev.getY(1)).coerceAtLeast(1f)
                    pinchDone = 1f
                    startHw = chosen.last().hw
                    startHh = chosen.last().hh
                    gesture = Gesture.PINCH
                    dragPointer = -1
                    if (!moved) onDragging?.invoke(true)
                    moved = true
                    guideX = Float.NaN
                    guideY = Float.NaN
                    onBeforeEdit?.invoke("pinch:${chosen.last().el.id}")
                }
            }
            MotionEvent.ACTION_MOVE -> when (gesture) {
                Gesture.PINCH -> if (ev.pointerCount >= 2 && chosen.isNotEmpty()) {
                    val k = hypot(ev.getX(0) - ev.getX(1), ev.getY(0) - ev.getY(1)) / pinchStartDist
                    if (chosen.size == 1) resize(chosen[0], startHw * k, startHh * k)
                    else {
                        scaleTogether(k / pinchDone)
                        pinchDone = k
                    }
                }
                Gesture.RESIZE -> {
                    val s = chosen.singleOrNull() ?: return
                    val i = ev.findPointerIndex(dragPointer)
                    if (i < 0) return
                    val dx = ev.getX(i) - downX
                    val dy = ev.getY(i) - downY
                    if (!moved) {
                        if (hypot(dx, dy) < 0.5f * u) return
                        startMoving("resize:${s.el.id}")
                    }
                    // The handle is the box's lower right corner: half the finger's way goes to each half size.
                    if (uniform(s)) resize(s, startHw + (dx + dy) / 2f, startHw + (dx + dy) / 2f)
                    else resize(s, startHw + dx, startHh + dy)
                }
                Gesture.DRAG -> drag(ev)
                Gesture.NONE -> if (hypot(ev.x - downX, ev.y - downY) >= 1.5f * u) touching = false
            }
            MotionEvent.ACTION_POINTER_UP -> {
                // After a pinch the remaining finger does not drag: lift and touch again to move.
                if (gesture == Gesture.PINCH || ev.getPointerId(ev.actionIndex) == dragPointer) {
                    gesture = Gesture.NONE
                    dragPointer = -1
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                touching = false
                removeCallbacks(hold)
                val item = under
                val tapped = ev.actionMasked == MotionEvent.ACTION_UP && !moved && !held && gesture != Gesture.RESIZE
                gesture = Gesture.NONE
                dragPointer = -1
                guideX = Float.NaN
                guideY = Float.NaN
                invalidate()
                if (moved) {
                    for (it in chosen) engine.place(it)
                    onDragging?.invoke(false)
                } else if (tapped && gathering) {
                    if (item == null) choose(emptyList()) else if (!added) choose(chosen.filter { it !== item })
                } else if (tapped && item != null && item in before) onSelectedTap?.invoke(item)
            }
        }
    }

    private fun startMoving(key: String) {
        removeCallbacks(hold)
        moved = true
        onBeforeEdit?.invoke(key)
        onDragging?.invoke(true)
    }

    /** What is chosen follows the finger, all of it by the same way. */
    private fun drag(ev: MotionEvent) {
        val i = ev.findPointerIndex(dragPointer)
        val at = chosen.indexOf(under)
        if (i < 0 || at < 0 || at >= starts.size) return
        var dx = ev.getX(i) - downX
        var dy = ev.getY(i) - downY
        val lead = starts[at]
        if (!moved) {
            if (hypot(dx, dy) < 0.8f * engine.unit) return
            startMoving("move:${chosen[at].el.id}")
        }
        guideX = Float.NaN
        guideY = Float.NaN
        if (snap) {
            // Line up with what is on screen with it; an area lines up with areas, a thing with things.
            val others = engine.items.filter { it !in chosen && inView(it) && it.el.isZone == chosen[at].el.isZone }.map(::box)
            val r = ControlSnap.snap(lead.cx + dx, lead.cy + dy, lead.hw, lead.hh, others, width.toFloat(), height.toFloat(), engine.unit, GRID_UNITS)
            dx = r.cx - lead.cx
            dy = r.cy - lead.cy
            guideX = r.guideX
            guideY = r.guideY
        }
        val (x, y) = ControlPlace.together(starts, dx, dy, width.toFloat(), height.toFloat())
        chosen.forEachIndexed { n, it ->
            val from = starts.getOrNull(n) ?: return@forEachIndexed
            it.cx = from.cx + x
            it.cy = from.cy + y
            engine.clampInside(it)
            engine.commit(it)
            it.ox = it.cx
            it.oy = it.cy
        }
        invalidate()
    }

    override fun onTouchEvent(ev: MotionEvent): Boolean {
        if (editing) {
            editTouch(ev)
            return true
        }
        controlTouch(ev)
        // The countdown to the fade starts when the last finger leaves.
        wake()
        redrawIfChanged()
        return true
    }

    // ---------------------------------------------------------------- drawing

    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND }
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val rect = RectF()

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val u = engine.unit
        drawnLook = engine.look()
        if (editing && !offline) canvas.drawColor(0x66000000)
        painter.layerOn = engine.layerOn
        // Areas first, so the things standing on them are drawn over their outlines.
        for (pass in 0..1) {
            for (it in engine.items) {
                if ((pass == 0) != it.el.isZone) continue
                if (if (editing) !inView(it) else !engine.shown(it) || it.apart) continue
                painter.draw(canvas, it, !editing && engine.active(it), engine.stickRadius(it))
            }
        }
        if (!editing) {
            for (it in engine.items) if (it.isWheel && it.pressed) painter.drawWheelRing(canvas, it)
            // Menus of a keyboard-and-mouse layout: where the cursor is (the game's own cursor image is not drawn here).
            if (engine.isKbm && engine.menuMode && !engine.steering && engine.cursorX >= 0f && SystemClock.uptimeMillis() < engine.cursorShownUntil) {
                stroke.pathEffect = null
                stroke.strokeWidth = 0.5f * u
                stroke.color = Ui.ACCENT
                canvas.drawCircle(engine.cursorX, engine.cursorY, 3.2f * u, stroke)
                canvas.drawCircle(engine.cursorX, engine.cursorY, 0.8f * u, stroke)
                postInvalidateDelayed(200L)
            }
            return
        }
        // The editor: what is chosen stands in a box of the accent, a single one with its size handle; guide lines while a
        // dragged control is in line with something.
        stroke.pathEffect = null
        stroke.color = Ui.alpha(Ui.ACCENT, 0xB0)
        stroke.strokeWidth = max(0.22f * u, 1f)
        if (!guideX.isNaN()) canvas.drawLine(guideX, 0f, guideX, height.toFloat(), stroke)
        if (!guideY.isNaN()) canvas.drawLine(0f, guideY, width.toFloat(), guideY, stroke)
        val m = 0.9f * u
        for (s in chosen) {
            stroke.color = Ui.ACCENT
            stroke.strokeWidth = 0.5f * u
            rect.set(s.cx - s.hw - m, s.cy - s.hh - m, s.cx + s.hw + m, s.cy + s.hh + m)
            canvas.drawRoundRect(rect, 1.6f * u, 1.6f * u, stroke)
        }
        val s = chosen.singleOrNull() ?: return
        if (gathering) return
        val hx = handleX(s)
        val hy = handleY(s)
        fill.color = Ui.ACCENT
        canvas.drawCircle(hx, hy, 1.9f * u, fill)
        stroke.color = Ui.ON_ACCENT
        stroke.strokeWidth = 0.34f * u
        // Two short strokes: the corner grip.
        canvas.drawLine(hx - 0.7f * u, hy + 0.5f * u, hx + 0.5f * u, hy - 0.7f * u, stroke)
        canvas.drawLine(hx + 0.1f * u, hy + 0.7f * u, hx + 0.7f * u, hy + 0.1f * u, stroke)
    }
}

/** A held stick ([ControlsView.stickViews]): what ControlsView would draw, on the same pixels. */
class StickView(ctx: Context, private val engine: ControlsEngine, private val painter: ControlPainter) : View(ctx) {
    private var item: ControlsEngine.Item? = null
    private var half = 0  // of its side
    private var x0 = 0  // its corner in ControlsView: whole pixels, or the circles would lie between them
    private var y0 = 0
    private val drawn = FloatArray(5)

    init {
        visibility = INVISIBLE
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
    }

    /** [left], [top]: ControlsView's place in the parent of both. */
    fun show(it: ControlsEngine.Item, left: Int, top: Int) {
        val h = ceil(engine.stickReach(it)).toInt() + 1
        if (h != half) {
            half = h
            requestLayout()
        }
        x0 = floor(it.ox).toInt() - h
        y0 = floor(it.oy).toInt() - h
        translationX = (left + x0).toFloat()
        translationY = (top + y0).toFloat()
        val edge = if (it.edgeHeld != null) 1f else 0f
        if (item !== it || drawn[0] != it.nx || drawn[1] != it.ny || drawn[2] != it.ox || drawn[3] != it.oy || drawn[4] != edge) {
            item = it
            drawn[0] = it.nx
            drawn[1] = it.ny
            drawn[2] = it.ox
            drawn[3] = it.oy
            drawn[4] = edge
            invalidate()
        }
        if (visibility != VISIBLE) visibility = VISIBLE
    }

    fun hide() {
        if (item == null) return
        item = null
        visibility = INVISIBLE
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) = setMeasuredDimension(half * 2, half * 2)

    override fun onDraw(canvas: Canvas) {
        val it = item ?: return
        canvas.translate(-x0.toFloat(), -y0.toFloat())
        painter.draw(canvas, it, engine.active(it), engine.stickRadius(it))
    }
}

/** The arrow of the mouse mode ([ControlsView.pointerView]): white with a dark rim, in the accent while a button is held. */
class PointerView(ctx: Context) : View(ctx) {
    private var unit = 0f
    private var h = 0f
    private var rim = 0f
    private val path = Path()
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeJoin = Paint.Join.ROUND
        color = 0xE6101418.toInt()
    }

    var held = false
        set(v) {
            if (field == v) return
            field = v
            invalidate()
        }

    init {
        visibility = INVISIBLE
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
    }

    /** One layout unit (1 % of the screen's short side) in pixels: the arrow is five of them tall. */
    fun setUnit(u: Float) {
        if (u == unit) return
        unit = u
        h = 5f * u
        rim = max(0.5f * u, 2f)
        stroke.strokeWidth = rim
        ControlPainter.pointerPath(path, rim, rim, h)
        requestLayout()
        invalidate()
    }

    /** The arrow's tip to a point of the parent. */
    fun placeTip(x: Float, y: Float) {
        translationX = x - rim
        translationY = y - rim
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) =
        setMeasuredDimension((h * 0.6f + rim * 2f).toInt() + 1, (h + rim * 2f).toInt() + 1)

    override fun onDraw(canvas: Canvas) {
        canvas.drawPath(path, stroke)
        fill.color = if (held) Ui.ACCENT else 0xFFFFFFFF.toInt()
        canvas.drawPath(path, fill)
    }
}
