package com.K1rAQu.Machlator

import android.animation.ValueAnimator
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Context
import android.os.SystemClock
import android.text.Editable
import android.text.TextUtils
import android.text.TextWatcher
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import android.view.ViewGroup
import android.view.inputmethod.EditorInfo
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * The editor of an on-screen layout, over the running game (GameActivity) or on a screen of the launcher
 * (LayoutEditActivity).
 *
 * The controls themselves are moved and sized with the fingers (ControlsView). Over them floats one small bar, in the place
 * where it covers the fewest controls; it can be dragged anywhere and goes out of sight while something is moved. Its first
 * line is about the layout: leave, undo, redo, the name (its settings), add, done. Its second line is about what is chosen:
 * what it sends, its size, copy, delete, the rest of its properties; for several controls at once what makes sense for them
 * together. The rest is a panel at the side away from the control, in three short pages: what it sends, how it behaves,
 * how it looks. Keys and buttons are picked on a picture of a gamepad, a keyboard and a mouse (ControlPicker).
 *
 * Every change lands in the layout's elements at once and can be undone; [onDone]: the editor is to close, whatever it did
 * is in the layout (leaving without saving has put the old elements back first).
 */
class ControlsEditor(private val activity: Activity, private val onDone: () -> Unit) {
    private val ui = UiKit(activity, touch = true)
    private val picker = ControlPicker(activity, ui)
    private var view: ControlsView? = null
    private var profiles: ControlProfiles? = null
    private val profile: ControlProfile? get() = profiles?.selected
    private val kbm: Boolean get() = profile?.type == ControlProfile.Type.KBM
    private val history = EditHistory()
    /** The layout as it was when the editor opened. */
    private var opened = ""
    private var openedName = ""

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    // ---------------------------------------------------------------- the floating bar

    /** A bar the finger can take anywhere it has no button and carry over the screen. */
    @SuppressLint("ViewConstructor")
    private class Floating(ctx: Context, private val onCarried: () -> Unit) : LinearLayout(ctx) {
        private val slop = ViewConfiguration.get(ctx).scaledTouchSlop
        private var fromX = 0f
        private var fromY = 0f
        private var atX = 0f
        private var atY = 0f
        private var carried = false

        private fun begin(ev: MotionEvent) {
            fromX = ev.rawX
            fromY = ev.rawY
            atX = translationX
            atY = translationY
            carried = false
        }

        private fun far(ev: MotionEvent) = abs(ev.rawX - fromX) > slop || abs(ev.rawY - fromY) > slop

        override fun onInterceptTouchEvent(ev: MotionEvent): Boolean {
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> begin(ev)
                MotionEvent.ACTION_MOVE -> if (far(ev)) carried = true
            }
            return carried
        }

        @SuppressLint("ClickableViewAccessibility")
        override fun onTouchEvent(ev: MotionEvent): Boolean {
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> begin(ev)
                MotionEvent.ACTION_MOVE -> {
                    if (far(ev)) carried = true
                    if (carried) {
                        slide?.cancel()
                        moveTo(atX + ev.rawX - fromX, atY + ev.rawY - fromY)
                    }
                }
                MotionEvent.ACTION_UP -> if (carried) onCarried()
            }
            return true
        }

        /** Its way to another place: apart from animate(), which fades the bar in and out at the same time. */
        private var slide: ValueAnimator? = null

        fun moveTo(x: Float, y: Float) {
            val p = parent as? View ?: return
            translationX = x.coerceIn(0f, (p.width - width).toFloat().coerceAtLeast(0f))
            translationY = y.coerceIn(0f, (p.height - height).toFloat().coerceAtLeast(0f))
        }

        fun goTo(x: Float, y: Float, animate: Boolean) {
            slide?.cancel()
            if (!animate) return moveTo(x, y)
            val x0 = translationX
            val y0 = translationY
            slide = ValueAnimator.ofFloat(0f, 1f).apply {
                duration = Motion.PAGE_MS
                interpolator = Motion.EASE
                addUpdateListener { a -> (a.animatedValue as Float).let { k -> moveTo(x0 + (x - x0) * k, y0 + (y - y0) * k) } }
                start()
            }
        }
    }

    private fun icon(icon: Icon, name: String, color: Int = Ui.TEXT, filled: Boolean = false, onClick: () -> Unit): View =
        ui.iconButton(icon, color, filled, onClick).apply { contentDescription = name }

    private val undoBtn = icon(Icon.UNDO, str(R.string.undo)) { undo() }
    private val redoBtn = icon(Icon.REDO, str(R.string.redo)) { redo() }
    private val nameText = TextView(activity).apply {
        setTextColor(Ui.TEXT)
        textSize = 15f
        typeface = Ui.BOLD
        maxLines = 1
        ellipsize = TextUtils.TruncateAt.END
    }
    private val second = FrameLayout(activity)
    private var sizeText: TextView? = null

    private val bar = Floating(activity) { placed = true }.apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.alpha(Ui.SURFACE, 0xF5), Ui.LINE, dp(1).toFloat(), dp(24).toFloat())
        setPadding(dp(6), dp(6), dp(6), dp(6))
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            fun square(v: View, left: Int = 0) = addView(v, LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(left) })
            square(icon(Icon.CLOSE, str(R.string.close)) { back() })
            square(undoBtn)
            square(redoBtn)
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER
                setPadding(dp(8), 0, dp(4), 0)
                addView(nameText, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                addView(ImageView(activity).apply { setImageDrawable(IconDrawable(Icon.DOWN, Ui.MUTED)) },
                    LinearLayout.LayoutParams(dp(16), dp(16)).apply { leftMargin = dp(5) })
                ui.tappable(this, 14f)
                setOnClickListener { openLayout() }
            }, LinearLayout.LayoutParams(0, dp(44), 1f))
            square(icon(Icon.PLUS, str(R.string.add), Ui.ACCENT, filled = true) { openAdd() }, 6)
            addView(ui.primary(str(R.string.done)) { onDone() }.apply {
                textSize = 14.5f
                minHeight = 0
                minimumHeight = 0
                minWidth = 0
                minimumWidth = 0
                setPadding(dp(18), 0, dp(18), 0)
            }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(44)).apply { leftMargin = dp(6) })
        })
        addView(second, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(56)).apply { topMargin = dp(2) })
    }

    /** The bar stands where the player (or a first look for a free place) put it. */
    private var placed = false

    /** The width of the screen lying on its side: the game screen builds this editor while it may still stand upright. */
    private fun longSidePx(): Int = activity.resources.displayMetrics.let { maxOf(it.widthPixels, it.heightPixels) }

    /** The bar goes where it covers the fewest controls: when it opens, and when it lies on what is chosen. */
    private fun settleBar(animate: Boolean) {
        val v = view ?: return
        if (bar.width == 0 || root.width == 0) return
        val hw = bar.width / 2f
        val hh = bar.height / 2f
        val chosen = v.chosen.filter { !it.el.isZone }.map { ControlSnap.Box(it.cx, it.cy, it.hw, it.hh) }
        val x = bar.translationX + hw
        val y = bar.translationY + hh
        if (placed && chosen.none { abs(it.cx - x) < it.hw + hw && abs(it.cy - y) < it.hh + hh }) {
            bar.moveTo(bar.translationX, bar.translationY)
            return
        }
        // What is chosen weighs more than all the rest: the bar must not lie on it.
        val taken = v.boxes() + List(12) { chosen }.flatten()
        val (fx, fy) = ControlPlace.free(if (placed) x else root.width / 2f, if (placed) y else root.height * 0.42f, hw + dp(6), hh + dp(6),
            taken, root.width.toFloat(), root.height.toFloat(), dp(8).toFloat())
        placed = true
        bar.goTo(fx - hw, fy - hh, animate)
    }

    private fun showBar(on: Boolean) {
        if (on) bar.visibility = View.VISIBLE
        bar.animate().alpha(if (on) 1f else 0f).setDuration(120L).withEndAction { if (!on) bar.visibility = View.INVISIBLE }.start()
    }

    // ---------------------------------------------------------------- the panel at the side

    private enum class Tab(val title: Int) { ACTION(R.string.action), FEEL(R.string.behaviour), LOOK(R.string.look) }
    private var tab = Tab.ACTION
    private var panelFor: ControlElement? = null
    private var panelSide = Gravity.END

    private val content = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(18), dp(6), dp(18), dp(18))
    }
    private val scroll = ScrollView(activity).apply {
        isVerticalScrollBarEnabled = false
        isVerticalFadingEdgeEnabled = true
        addView(content)
    }
    private val head = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(12), dp(8), dp(8), dp(6))
    }
    private val panel = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.alpha(Ui.SURFACE, 0xFA), Ui.LINE, dp(1).toFloat(), dp(26).toFloat())
        outlineProvider = object : android.view.ViewOutlineProvider() {
            override fun getOutline(view: View, outline: android.graphics.Outline) = outline.setRoundRect(0, 0, view.width, view.height, dp(26).toFloat())
        }
        clipToOutline = true
        isClickable = true
        visibility = View.GONE
        addView(head)
        addView(scroll, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
    }

    /** Over the whole screen; only the bar and the panel take touches, the rest goes to the controls underneath. */
    val root: FrameLayout = FrameLayout(activity).apply {
        visibility = View.GONE
        addView(bar, FrameLayout.LayoutParams(minOf(dp(452), (longSidePx() * 0.66f).toInt()), FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.START))
        addView(panel, panelParams(Gravity.END))
        addOnLayoutChangeListener { _, l, t, r, b, ol, ot, or, ob ->
            if (r - l != or - ol || b - t != ob - ot) post { placed = false; settleBar(animate = false) }
        }
    }

    val isShown: Boolean get() = root.visibility == View.VISIBLE

    private fun panelParams(side: Int) = FrameLayout.LayoutParams(minOf(dp(372), (longSidePx() * 0.46f).toInt()).coerceAtLeast(dp(276)),
        FrameLayout.LayoutParams.MATCH_PARENT, side or Gravity.TOP).apply { setMargins(dp(8), dp(8), dp(8), dp(8)) }

    private fun openPanel(el: ControlElement, at: Tab? = null) {
        val tabs = tabsOf(el)
        if (at != null) tab = at
        if (tab !in tabs) tab = tabs.first()
        val wasOpen = panelFor != null
        panelFor = el
        // At the side away from the control, so that it stays in sight while it changes.
        val item = view?.engine?.items?.firstOrNull { it.el === el }
        val side = if (item != null && item.cx > (view?.width ?: 0) / 2f) Gravity.START else Gravity.END
        val lp = panelParams(side)
        val moves = !wasOpen || panelSide != side
        panelSide = side
        panel.layoutParams = lp
        panel.visibility = View.VISIBLE
        showBar(false)
        fillPanel(keepScroll = false)
        if (!moves) return
        panel.animate().cancel()
        panel.translationX = (lp.width + dp(16)).toFloat() * if (side == Gravity.START) -1f else 1f
        panel.animate().translationX(0f).setDuration(Motion.PAGE_MS).setInterpolator(Motion.EASE).withEndAction(null).start()
    }

    private fun closePanel() {
        if (panelFor == null) return
        panelFor = null
        hideKeyboard()
        panel.animate().translationX((panel.width + dp(16)).toFloat() * if (panelSide == Gravity.START) -1f else 1f).setDuration(180L)
            .withEndAction { panel.visibility = View.GONE }.start()
        showBar(true)
        shownFor = null
        showSelection(view?.chosen ?: emptyList())
        settleBar(animate = false)
    }

    private fun hideKeyboard() {
        val imm = activity.getSystemService(Activity.INPUT_METHOD_SERVICE) as android.view.inputmethod.InputMethodManager
        imm.hideSoftInputFromWindow(root.windowToken, 0)
    }

    private fun tabsOf(el: ControlElement): List<Tab> = when {
        el.isService -> listOf(Tab.LOOK)
        el.kind == ControlElement.Kind.STICK || el.kind == ControlElement.Kind.TOUCHPAD || holds(el) || el.bind == ControlElement.Bind.LAYER -> Tab.values().toList()
        else -> listOf(Tab.ACTION, Tab.LOOK)
    }

    private fun fillPanel(keepScroll: Boolean = true) {
        val el = panelFor ?: return
        val y = if (keepScroll) scroll.scrollY else 0
        val tabs = tabsOf(el)
        if (tab !in tabs) tab = tabs.first()
        head.removeAllViews()
        head.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(ControlPreviewView(activity, el), LinearLayout.LayoutParams(dp(44), dp(44)))
            addView(TextView(activity).apply {
                text = kindName(el)
                setTextColor(Ui.TEXT)
                textSize = 17f
                typeface = Ui.BOLD
                maxLines = 2
                ellipsize = TextUtils.TruncateAt.END
                setPadding(dp(8), 0, dp(4), 0)
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            for ((v, on) in listOf(icon(Icon.UNDO, str(R.string.undo)) { undo() } to history.canUndo, icon(Icon.CHECK, str(R.string.done), Ui.ACCENT, filled = true) { closePanel() } to true)) {
                if (!on) { v.alpha = 0.35f; v.isEnabled = false }
                if (v.contentDescription == str(R.string.undo)) panelUndo = v
                addView(v, LinearLayout.LayoutParams(dp(44), dp(44)))
            }
        })
        if (tabs.size > 1) head.addView(SegmentRow(activity, tabs.map { str(it.title) }, tabs.indexOf(tab)) { i ->
            tab = tabs[i]
            hideKeyboard()
            fillContent(el)
            scroll.scrollTo(0, 0)
        }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(44)).apply { topMargin = dp(6); rightMargin = dp(4) })
        fillContent(el)
        scroll.post { scroll.scrollTo(0, y) }
    }

    private var panelUndo: View? = null

    private fun fillContent(el: ControlElement) {
        content.removeAllViews()
        when (tab) {
            Tab.ACTION -> actionPage(content, el)
            Tab.FEEL -> feelPage(content, el)
            Tab.LOOK -> lookPage(content, el)
        }
    }

    // ---------------------------------------------------------------- undo / redo

    /** Before a change: the state it replaces goes to the undo list. Changes with the same [key] in a row are one step. */
    private fun mark(key: String? = null) {
        val p = profile ?: return
        history.mark(p.elementsText(), key, SystemClock.uptimeMillis())
        paintHistory()
    }

    private fun paintHistory() {
        for ((b, on) in listOf(undoBtn to history.canUndo, redoBtn to history.canRedo, panelUndo to history.canUndo)) {
            b?.isEnabled = on
            b?.alpha = if (on) 1f else 0.35f
        }
    }

    private fun restore(state: String?) {
        val p = profile ?: return
        if (state == null || !p.restoreElements(state)) {
            paintHistory()
            return
        }
        // The controls are new objects now: what was chosen and an open panel find theirs again by id.
        val ids = view?.chosen?.map { it.el.id } ?: emptyList()
        val open = panelFor?.id
        panelFor = null
        view?.rebuild()
        view?.selectElements(p.elements.filter { it.id in ids })
        val el = p.elements.firstOrNull { it.id == open }
        if (open != null) {
            if (el != null) { panelFor = el; fillPanel() }
            else { panel.visibility = View.GONE; showBar(true) }
        }
        if (panelFor == null) settleBar(animate = true)
        paintHistory()
    }

    private fun undo() { profile?.let { restore(history.undo(it.elementsText())) } }
    private fun redo() { profile?.let { restore(history.redo(it.elementsText())) } }

    /** A change of one control: undo point, the change, a redraw. */
    private fun change(key: String? = null, block: () -> Unit) {
        mark(key)
        block()
        view?.elementChanged()
        shownFor = null
    }

    /** The same, then the panel is built again (the change decides which rows there are) and the bar's line too. */
    private fun changeAndRebuild(block: () -> Unit) {
        change(null, block)
        if (panelFor != null) scroll.post { fillPanel() } else showSelection(view?.chosen ?: emptyList())
    }

    // ---------------------------------------------------------------- names

    private fun kindName(el: ControlElement): String = when {
        el.bind == ControlElement.Bind.KEYBOARD -> str(R.string.keyboard_button)
        el.bind == ControlElement.Bind.SETTINGS -> str(R.string.settings_button)
        el.bind == ControlElement.Bind.HIDE_CONTROLS -> str(R.string.hide_the_controls)
        el.bind == ControlElement.Bind.SWITCH_LAYOUT -> str(R.string.next_layout)
        el.bind == ControlElement.Bind.POINTER_MODE -> str(R.string.touch_mouse)
        el.kind == ControlElement.Kind.TOUCHPAD -> str(R.string.touch_camera)
        el.kind == ControlElement.Kind.WHEEL -> str(R.string.radial_menu)
        el.kind == ControlElement.Kind.DPAD -> str(R.string.d_pad)
        el.kind == ControlElement.Kind.STICK -> if (el.floating) str(R.string.floating_stick) else str(R.string.stick)
        el.bind == ControlElement.Bind.MACRO -> if (el.chord) str(R.string.chord) else str(R.string.macro)
        el.bind == ControlElement.Bind.LAYER -> str(R.string.shift_layer)
        el.aim -> str(R.string.fire_and_aim)
        el.press == ControlElement.Press.TOGGLE -> str(R.string.toggle_button)
        el.press == ControlElement.Press.TURBO -> str(R.string.turbo_button)
        else -> str(R.string.button)
    }

    /** What a control sends, in words: "RT", "WASD", "Q, E", "Left stick of the gamepad". */
    private fun sends(el: ControlElement): String = when (el.bind) {
        ControlElement.Bind.PAD_DPAD -> str(R.string.d_pad_of_the_gamepad_2)
        ControlElement.Bind.PAD_STICK_LEFT -> str(R.string.left_stick_of_the_gamepad_2)
        ControlElement.Bind.PAD_STICK_RIGHT -> str(R.string.right_stick_of_the_gamepad_2)
        ControlElement.Bind.MOUSE_STICK -> str(R.string.mouse_movement_2)
        ControlElement.Bind.WHEEL_UP -> str(R.string.mouse_wheel_up)
        ControlElement.Bind.WHEEL_DOWN -> str(R.string.mouse_wheel_down)
        ControlElement.Bind.RIGHT_CLICK_NEXT -> str(R.string.menus_the_next_tap_is_a)
        ControlElement.Bind.MACRO, ControlElement.Bind.RADIAL -> el.steps.joinToString(if (el.chord) " + " else listComma()) { it.name }
        ControlElement.Bind.LAYER -> str(R.string.shift_layer_other_buttons_send_their)
        ControlElement.Bind.PAD_BUTTON -> PadButtons.sign(el.codes.firstOrNull() ?: -1)
        else -> ControlTemplates.autoLabel(el.bind, el.codes)
    }

    // ---------------------------------------------------------------- the bar's second line

    private var shownFor: List<ControlElement>? = null
    private var shownGathering = false

    private fun showSelection(items: List<ControlsEngine.Item>) {
        val els = items.map { it.el }
        val gathering = view?.gathering == true
        paintSize(items)
        // An open panel follows: another control's page, or none.
        val open = panelFor
        if (open != null) {
            val one = els.singleOrNull()
            if (one == null || gathering) closePanel()
            else if (one !== open) openPanel(one)
            return
        }
        if (gathering == shownGathering && shownFor?.let { it.size == els.size && it.indices.all { i -> it[i] === els[i] } } == true) return
        shownFor = els
        shownGathering = gathering
        second.removeAllViews()
        sizeText = null
        second.addView(when (els.size) {
            0 -> TextView(activity).apply {
                text = str(R.string.layout_editor_hint)
                setTextColor(Ui.MUTED)
                textSize = 12.5f
                gravity = Gravity.CENTER
                setLineSpacing(0f, 1.08f)
                setPadding(dp(12), 0, dp(12), dp(2))
            }
            1 -> if (gathering) severalLine(els) else oneLine(els[0])
            else -> severalLine(els)
        }, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        paintSize(items)
    }

    private fun paintSize(items: List<ControlsEngine.Item>) {
        val el = items.singleOrNull()?.el ?: return
        sizeText?.text = "${(el.hw * 2).roundToInt()}"
    }

    private fun words(title: String, quiet: String): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_VERTICAL
        for ((s, main) in listOf(title to true, quiet to false)) if (s.isNotEmpty()) addView(TextView(activity).apply {
            text = s
            setTextColor(if (main) Ui.TEXT else Ui.MUTED)
            textSize = if (main) 14.5f else 12f
            typeface = if (main) Ui.MEDIUM else Ui.REGULAR
            maxLines = 1
            ellipsize = TextUtils.TruncateAt.END
        })
    }

    /** A button that goes on while it is held: sizes in steps. */
    @SuppressLint("ClickableViewAccessibility")
    private fun again(v: View, act: () -> Unit): View = v.apply {
        val more = object : Runnable {
            override fun run() {
                act()
                postDelayed(this, 70L)
            }
        }
        setOnClickListener { act() }
        setOnTouchListener { _, ev ->
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> postDelayed(more, 400L)
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> removeCallbacks(more)
            }
            false
        }
        addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) {}
            override fun onViewDetachedFromWindow(v: View) { v.removeCallbacks(more) }
        })
    }

    private fun line(): LinearLayout = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
    }

    private fun LinearLayout.square(v: View, w: Int = 42) = addView(v, LinearLayout.LayoutParams(dp(w), dp(44)))

    private fun oneLine(el: ControlElement): View = line().apply {
        addView(line().apply {
            setPadding(dp(4), 0, dp(6), 0)
            background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(16).toFloat())
            addView(ControlPreviewView(activity, el), LinearLayout.LayoutParams(dp(42), dp(42)))
            val kind = kindName(el)
            val name = el.shownLabel.ifEmpty { ControlTemplates.autoLabel(el.bind, el.codes) }.ifEmpty { kind }
            val what = if (el.isService) "" else sends(el)
            addView(words(name, if (what.isEmpty() || what == name) kind.takeIf { it != name } ?: "" else what),
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f).apply { leftMargin = dp(6) })
            ui.tappable(this, 16f)
            setOnClickListener { openBinding(el) }
        }, LinearLayout.LayoutParams(0, dp(50), 1f).apply { rightMargin = dp(4) })
        square(again(icon(Icon.MINUS, str(R.string.hud_menu_size) + " −") {}) { view?.stepSize(-1) }, 40)
        sizeText = TextView(activity).apply {
            setTextColor(Ui.TEXT)
            textSize = 14.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.CENTER
        }
        addView(sizeText, LinearLayout.LayoutParams(dp(28), dp(44)))
        square(again(icon(Icon.PLUS, str(R.string.hud_menu_size) + " +") {}) { view?.stepSize(1) }, 40)
        if (!el.isFixed) {
            square(icon(Icon.COPY, str(R.string.duplicate)) { duplicate() })
            square(icon(Icon.TRASH, str(R.string.delete), Ui.DANGER) { delete() })
        }
        square(icon(Icon.SETTINGS, str(R.string.properties)) { openPanel(el) })
    }

    private fun severalLine(els: List<ControlElement>): View = line().apply {
        addView(words(str(R.string.chosen_n, els.size), str(R.string.tap_more_controls)),
            LinearLayout.LayoutParams(0, dp(50), 1f).apply { leftMargin = dp(12); rightMargin = dp(4) })
        square(again(icon(Icon.MINUS, str(R.string.hud_menu_size) + " −") {}) { view?.stepSize(-1) })
        square(again(icon(Icon.PLUS, str(R.string.hud_menu_size) + " +") {}) { view?.stepSize(1) })
        square(icon(Icon.MIRROR, str(R.string.mirror)) { view?.align(ControlsView.Align.MIRROR); settleBar(animate = true) })
        square(icon(Icon.COPY, str(R.string.duplicate)) { duplicate() })
        square(icon(Icon.TRASH, str(R.string.delete), Ui.DANGER) { delete() })
        square(icon(Icon.CLOSE, str(R.string.close), Ui.MUTED) { view?.selectElement(null) })
    }

    // ---------------------------------------------------------------- add, copy, delete

    private var palettePage = 0

    /** What to add. ([x], [y]): where a finger asked for it; without it the free place nearest to the middle is taken. */
    private fun openAdd(x: Float = Float.NaN, y: Float = Float.NaN) = picker.palette(kbm, palettePage, { palettePage = it }) { add(it, x, y) }

    private fun add(el: ControlElement, x: Float, y: Float) {
        val p = profile ?: return
        val v = view ?: return
        mark()
        el.apply {
            id = p.newElementId()
            // New controls are on screen in gameplay and in menus alike ("when it is shown" narrows that); only a camera area
            // keeps to gameplay, where the game holds the cursor: in menus the finger is the cursor.
            mode = if (kind == ControlElement.Kind.TOUCHPAD && p.type == ControlProfile.Type.KBM) ControlElement.Mode.GAME else ControlElement.Mode.BOTH
            if (label.isEmpty() && kind != ControlElement.Kind.DPAD && !isService) label = ControlTemplates.autoLabel(bind, codes)
        }
        val asked = !x.isNaN()
        val lies = if (asked || bar.width == 0) emptyList()
            else listOf(ControlSnap.Box(bar.translationX + bar.width / 2f, bar.translationY + bar.height / 2f, bar.width / 2f, bar.height / 2f))
        // An area belongs under the right thumb (the camera) or the left one (a floating stick); a thing beside the bar.
        val at = when {
            asked -> x to y
            el.isZone -> v.width * (if (el.kind == ControlElement.Kind.STICK) 0.25f else 0.75f) to v.height * 0.6f
            else -> v.freePlace(v.width * 0.6f, v.height * 0.5f, el.hw, el.hh, lies)
        }
        p.elements += el
        v.rebuild()
        v.putAt(el, at.first, at.second)
        v.selectElement(el)
        settleBar(animate = true)
    }

    private fun delete() {
        val gone = view?.chosen?.map { it.el }?.filter { !it.isFixed } ?: return
        if (gone.isEmpty()) return
        mark()
        profile?.elements?.removeAll { e -> gone.any { it === e } }
        closePanel()
        view?.selectElement(null)
        view?.rebuild()
    }

    private fun duplicate() {
        val p = profile ?: return
        val v = view ?: return
        val from = v.chosen.map { it.el }.filter { !it.isFixed }
        if (from.isEmpty()) return
        mark()
        val copies = from.map { e ->
            e.copy().also {
                it.id = p.newElementId()
                it.dx += 8f
                it.dy += 8f
                p.elements += it
            }
        }
        v.rebuild()
        if (copies.size == 1) v.selectElement(copies[0]) else v.selectElements(copies)
        if (panelFor == null) settleBar(animate = true)
    }

    // ---------------------------------------------------------------- what a control sends

    /** Changes what a control sends; a name the player did not type follows the new binding. */
    private fun rebind(el: ControlElement, bind: ControlElement.Bind, codes: IntArray) {
        val auto = el.label.isEmpty() || el.label == ControlTemplates.autoLabel(el.bind, el.codes)
        el.bind = bind
        el.codes = codes
        val name = ControlTemplates.autoLabel(bind, codes)
        if (auto) el.label = if (el.kind == ControlElement.Kind.DPAD || el.isService) "" else name
        el.sub = if (bind == ControlElement.Bind.KEY || bind == ControlElement.Bind.MOUSE_BUTTON) name else ""
        if (bind == ControlElement.Bind.MACRO && el.steps.isEmpty()) el.steps += ControlAction.key(MacKeys.E)
    }

    private fun actionOf(el: ControlElement): ControlAction? = when (el.bind) {
        ControlElement.Bind.KEY -> ControlAction.key(el.codes.firstOrNull() ?: 0)
        ControlElement.Bind.MOUSE_BUTTON -> ControlAction.mouse(el.codes.firstOrNull() ?: 0)
        ControlElement.Bind.PAD_BUTTON -> ControlAction.pad(el.codes.firstOrNull() ?: 0)
        ControlElement.Bind.WHEEL_UP -> ControlAction(ControlAction.Type.WHEEL_UP)
        ControlElement.Bind.WHEEL_DOWN -> ControlAction(ControlAction.Type.WHEEL_DOWN)
        else -> null
    }

    private fun send(el: ControlElement, a: ControlAction) = when (a.type) {
        ControlAction.Type.KEY -> rebind(el, ControlElement.Bind.KEY, intArrayOf(a.code))
        ControlAction.Type.MOUSE -> rebind(el, ControlElement.Bind.MOUSE_BUTTON, intArrayOf(a.code))
        ControlAction.Type.PAD -> rebind(el, ControlElement.Bind.PAD_BUTTON, intArrayOf(a.code))
        ControlAction.Type.WHEEL_UP -> rebind(el, ControlElement.Bind.WHEEL_UP, intArrayOf())
        ControlAction.Type.WHEEL_DOWN -> rebind(el, ControlElement.Bind.WHEEL_DOWN, intArrayOf())
    }

    private val wasd = intArrayOf(MacKeys.W, MacKeys.S, MacKeys.A, MacKeys.D)
    private val arrows = intArrayOf(MacKeys.UP, MacKeys.DOWN, MacKeys.LEFT, MacKeys.RIGHT)

    /** Picks what a control sends: a button on the pictures, a stick, a d-pad or an area among its few kinds. */
    private fun openBinding(el: ControlElement) {
        if (el.kind == ControlElement.Kind.WHEEL || el.bind == ControlElement.Bind.MACRO && panelFor == null || el.isFixed) {
            openPanel(el, Tab.ACTION)
            return
        }
        if (el.kind == ControlElement.Kind.BUTTON) {
            picker.button(kbm, actionOf(el), { a -> changeAndRebuild { send(el, a) } }) { k ->
                changeAndRebuild {
                    val made = k.make()
                    if (made.bind == ControlElement.Bind.MACRO) {
                        // What it already presses stays when only the way changes; else what it sent becomes the first press.
                        if (el.bind != ControlElement.Bind.MACRO) { el.steps.clear(); el.steps += actionOf(el)?.let { listOf(it) } ?: made.steps }
                        el.chord = made.chord
                    }
                    rebind(el, made.bind, made.codes)
                }
            }
            return
        }
        fun kind(name: String, bind: ControlElement.Bind, codes: IntArray = intArrayOf()) = ControlKind(name) {
            el.copy().apply { this.bind = bind; this.codes = codes; label = if (kind == ControlElement.Kind.DPAD) "" else ControlTemplates.autoLabel(bind, codes); alpha = 100 }
        }
        val pad = when (el.kind) {
            ControlElement.Kind.DPAD -> listOf(kind(str(R.string.d_pad_of_the_gamepad_2), ControlElement.Bind.PAD_DPAD))
            ControlElement.Kind.TOUCHPAD -> listOf(kind(str(R.string.right_stick_of_the_gamepad_2), ControlElement.Bind.PAD_STICK_RIGHT), kind(str(R.string.left_stick_of_the_gamepad_2), ControlElement.Bind.PAD_STICK_LEFT))
            else -> listOf(kind(str(R.string.left_stick_of_the_gamepad_2), ControlElement.Bind.PAD_STICK_LEFT), kind(str(R.string.right_stick_of_the_gamepad_2), ControlElement.Bind.PAD_STICK_RIGHT))
        }
        val mouse = if (el.kind == ControlElement.Kind.DPAD) emptyList() else listOf(kind(str(R.string.mouse_movement_2), ControlElement.Bind.MOUSE_STICK))
        val keys = if (el.kind == ControlElement.Kind.TOUCHPAD) emptyList() else listOf(
            kind("WASD", ControlElement.Bind.KEYS_STICK, wasd), kind(str(R.string.arrows), ControlElement.Bind.KEYS_STICK, arrows))
        val title = if (el.kind == ControlElement.Kind.TOUCHPAD) str(R.string.the_swipe_turns_the_camera_with) else str(R.string.what_it_sends)
        picker.kinds(title, if (kbm) keys + mouse + pad else pad + keys + mouse) { k ->
            val made = k.make()
            changeAndRebuild { rebind(el, made.bind, made.codes) }
        }
    }

    // ---------------------------------------------------------------- page 1: what it does

    private fun holds(el: ControlElement): Boolean = el.kind == ControlElement.Kind.BUTTON && (el.bind == ControlElement.Bind.KEY ||
        el.bind == ControlElement.Bind.MOUSE_BUTTON || el.bind == ControlElement.Bind.PAD_BUTTON || el.bind == ControlElement.Bind.MACRO && el.chord)

    private fun actionPage(c: LinearLayout, el: ControlElement) {
        if (el.kind != ControlElement.Kind.WHEEL) c.addView(ui.action(
            if (el.kind == ControlElement.Kind.TOUCHPAD) str(R.string.the_swipe_turns_the_camera_with) else str(R.string.what_it_sends), "",
            if (el.bind == ControlElement.Bind.MACRO) kindName(el) else sends(el), valueColor = Ui.ACCENT) { openBinding(el) })
        when (el.bind) {
            ControlElement.Bind.KEYS_STICK -> keysCross(c, el)
            ControlElement.Bind.MACRO, ControlElement.Bind.RADIAL -> stepsPage(c, el)
            ControlElement.Bind.LAYER -> c.addView(ui.body(str(R.string.while_it_is_on_every_button), Ui.MUTED, 13f))
            else -> {}
        }
        if (el.kind == ControlElement.Kind.BUTTON && actionOf(el) != null) {
            c.addView(ui.action(str(R.string.with_the_shift_layer_on_it), "", el.alt?.name ?: str(R.string.nothing)) {
                picker.action(str(R.string.alternative), kbm, el.alt, clear = if (el.alt == null) null else ({ changeAndRebuild { el.alt = null } })) { a -> changeAndRebuild { el.alt = a } }
            })
        }
        if (el.kind == ControlElement.Kind.STICK) {
            c.addView(ui.action(str(R.string.held_at_the_edge_run_stick), "", el.edge?.name ?: str(R.string.nothing)) {
                picker.action(str(R.string.held_at_the_edge), kbm, el.edge, clear = if (el.edge == null) null else ({ changeAndRebuild { el.edge = null } })) { a -> changeAndRebuild { el.edge = a } }
            })
            if (el.edge != null) c.addView(ui.slider(str(R.string.the_edge_starts_at_of_the), 60, 100, el.edgeAt, { "$it" },
                onChange = { v -> change("edge") { el.edgeAt = v } }, step = 2).first)
        }
        if (el.kind == ControlElement.Kind.TOUCHPAD) c.addView(ui.body(str(R.string.buttons_and_sticks_standing_on_the), Ui.MUTED, 13f))
    }

    /** The four keys of a stick or a cross as they lie around it: a touch on a direction changes its key. */
    private fun keysCross(c: LinearLayout, el: ControlElement) {
        val codes = if (el.codes.size >= 4) el.codes else wasd
        fun cell(i: Int): View = ui.ghost("${"↑↓←→"[i]}  ${MacKeys.name(codes[i])}", Ui.TEXT) {
            picker.key("${str(R.string.stick_direction)}: ${"↑↓←→"[i]}", codes[i]) { k ->
                changeAndRebuild { rebind(el, el.bind, codes.copyOf(4).also { it[i] = k }) }
            }
        }.apply { maxLines = 1; ellipsize = TextUtils.TruncateAt.END }
        c.addView(ui.label(str(R.string.stick_direction)))
        for (three in listOf(listOf(-1, 0, -1), listOf(2, 1, 3))) c.addView(ui.row(*three.map { if (it < 0) View(activity) else cell(it) }.toTypedArray(), gap = 6))
    }

    /** The presses of a macro or a chord, the sectors of a radial menu. */
    private fun stepsPage(c: LinearLayout, el: ControlElement) {
        val radial = el.bind == ControlElement.Bind.RADIAL
        c.addView(ui.label(if (radial) str(R.string.sectors_clockwise_from_the_top) else str(R.string.presses)))
        el.steps.forEachIndexed { i, step ->
            c.addView(line().apply {
                background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(14).toFloat())
                setPadding(dp(12), 0, dp(2), 0)
                minimumHeight = dp(48)
                addView(words("${i + 1}.  ${step.name}", if (step.label.isNotEmpty()) step.autoName else ""),
                    LinearLayout.LayoutParams(0, dp(48), 1f))
                if (radial) square(icon(Icon.EDIT, str(R.string.rename), Ui.MUTED) {
                    Sheet.ask(activity, str(R.string.sector, i + 1), step.name) { s -> changeAndRebuild { step.label = if (s == step.autoName) "" else s } }
                }, 38)
                if (i > 0) square(icon(Icon.UP, str(R.string.sooner), Ui.MUTED) { changeAndRebuild { el.steps.add(i - 1, el.steps.removeAt(i)) } }, 38)
                if (el.steps.size > 1) square(icon(Icon.CLOSE, str(R.string.delete), Ui.MUTED) { changeAndRebuild { el.steps.removeAt(i) } }, 38)
                ui.tappable(this, 14f)
                setOnClickListener {
                    picker.action(if (radial) str(R.string.sector, i + 1) else str(R.string.press, i + 1), kbm, step) { a ->
                        changeAndRebuild { el.steps[i] = a.also { it.label = step.label } }
                    }
                }
            }, ui.full(c, 6))
        }
        if (el.steps.size < if (radial) 8 else 12) c.addView(ui.ghost(if (radial) str(R.string.add_a_sector) else str(R.string.add_a_press), Ui.ACCENT) {
            picker.action(if (radial) str(R.string.new_sector) else str(R.string.new_press), kbm, null) { a -> changeAndRebuild { el.steps += a } }
        }, ui.full(c, 8))
        if (radial) {
            c.addView(ui.body(str(R.string.hold_the_button_slide_towards_a), Ui.MUTED, 13f))
            return
        }
        c.addView(ui.toggle(str(R.string.all_together_chord), str(R.string.every_press_is_held_while_the), el.chord) { on -> changeAndRebuild { el.chord = on } }.first)
        if (!el.chord) c.addView(ui.slider(str(R.string.length_of_a_press_and_the), 20, 400, el.stepMs, { "$it" },
            onChange = { v -> change("stepMs") { el.stepMs = v } }, step = 10).first)
    }

    // ---------------------------------------------------------------- page 2: how it behaves

    private fun feelPage(c: LinearLayout, el: ControlElement) {
        if (el.kind == ControlElement.Kind.BUTTON) {
            val modes = listOf(ControlElement.Press.HOLD, ControlElement.Press.TOGGLE) + if (el.bind == ControlElement.Bind.LAYER) emptyList() else listOf(ControlElement.Press.TURBO)
            val names = mapOf(ControlElement.Press.HOLD to R.string.hold, ControlElement.Press.TOGGLE to R.string.toggle, ControlElement.Press.TURBO to R.string.turbo)
            c.addView(ui.label(str(R.string.how_it_is_pressed)))
            c.addView(SegmentRow(activity, modes.map { str(names.getValue(it)) }, modes.indexOf(el.press).coerceAtLeast(0)) { i ->
                changeAndRebuild { el.press = modes[i] }
            }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(44)).apply { topMargin = dp(6) })
            c.addView(ui.body(when (el.press) {
                ControlElement.Press.HOLD -> str(R.string.held_while_the_finger_is_on)
                ControlElement.Press.TOGGLE -> str(R.string.a_tap_presses_and_holds_it)
                ControlElement.Press.TURBO -> str(R.string.pressed_again_and_again_while_the)
            }, Ui.MUTED, 13f))
            if (el.press == ControlElement.Press.TURBO) c.addView(ui.slider(str(R.string.presses_per_second), 2, 30, el.turboHz, { "$it" },
                onChange = { v -> change("turbo") { el.turboHz = v } }).first)
            if (!holds(el)) return
            c.addView(ui.toggle(str(R.string.aim_with_the_same_finger), str(R.string.while_it_is_held_moving_the), el.aim) { on -> changeAndRebuild { el.aim = on } }.first)
            if (el.aim) {
                val looks = listOf(ControlElement.Look.AUTO, ControlElement.Look.MOUSE, ControlElement.Look.STICK_RIGHT)
                c.addView(ui.choice(str(R.string.the_camera_turns_with), "", listOf(str(R.string.auto), str(R.string.mouse), str(R.string.right_stick)),
                    looks.indexOf(el.aimTo).coerceAtLeast(0)) { i -> change { el.aimTo = looks[i] } }.first)
                lookRows(c, el)
            }
            c.addView(ui.toggle(str(R.string.gyroscope_while_it_is_on), str(R.string.tilting_the_phone_aims_while_this), el.gyro) { on -> change { el.gyro = on } }.first)
            return
        }
        if (el.kind == ControlElement.Kind.TOUCHPAD) return lookRows(c, el)
        c.addView(ui.toggle(str(R.string.floating), str(R.string.its_centre_is_where_the_thumb), el.floating) { on ->
            changeAndRebuild {
                el.floating = on
                if (on) {
                    el.hw = el.hw.coerceAtLeast(26f)
                    el.hh = el.hh.coerceAtLeast(26f)
                } else {
                    val r = minOf(el.hw, el.hh).coerceAtMost(16f)
                    el.hw = r
                    el.hh = r
                }
            }
        }.first)
        c.addView(ui.slider(str(R.string.dead_zone_of_the_range), 0, 40, el.dead, { "$it" }, onChange = { v -> change("dead") { el.dead = v } }, step = 2).first)
        if (el.bind != ControlElement.Bind.KEYS_STICK) {
            val curves = listOf(100, 150, 200)
            c.addView(ui.choice(str(R.string.response), str(R.string.smooth_and_precise_make_small_moves), listOf(str(R.string.linear), str(R.string.smooth), str(R.string.precise)),
                curves.indexOfFirst { it >= el.curve }.coerceAtLeast(0)) { i -> change { el.curve = curves[i] } }.first)
        }
        if (el.bind == ControlElement.Bind.MOUSE_STICK) lookRows(c, el)
    }

    /** Camera speed and direction of a control that turns the camera: an aim button, a touchpad, a mouse stick. */
    private fun lookRows(c: LinearLayout, el: ControlElement) {
        c.addView(ui.slider(str(R.string.camera_speed_of_the_look_sensitivity), 20, 300, el.sens, { "$it %" },
            onChange = { v -> change("sens") { el.sens = v } }, step = 10).first)
        c.addView(ui.toggle(str(R.string.invert_up_down), "", el.invertY) { on -> change { el.invertY = on } }.first)
        c.addView(ui.toggle(str(R.string.invert_left_right), "", el.invertX) { on -> change { el.invertX = on } }.first)
    }

    // ---------------------------------------------------------------- page 3: how it looks

    private fun onText(edit: EditText, onChange: (String) -> Unit) {
        edit.isSingleLine = true
        edit.imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_FULLSCREEN
        edit.addTextChangedListener(object : TextWatcher {
            override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
            override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
            override fun afterTextChanged(s: Editable?) { onChange(s?.toString() ?: "") }
        })
    }

    private fun lookPage(c: LinearLayout, el: ControlElement) {
        val about = when (el.bind) {
            ControlElement.Bind.KEYBOARD -> str(R.string.opens_the_android_keyboard_for_the)
            ControlElement.Bind.SETTINGS -> str(R.string.opens_the_settings_in_the_game)
            ControlElement.Bind.HIDE_CONTROLS -> str(R.string.a_tap_hides_every_control_but)
            ControlElement.Bind.SWITCH_LAYOUT -> str(R.string.a_tap_puts_the_game_s)
            ControlElement.Bind.POINTER_MODE -> str(R.string.a_tap_switches_what_a_finger)
            else -> ""
        }
        if (about.isNotEmpty()) c.addView(ui.body(about, Ui.MUTED, 13f))
        val isDpad = el.kind == ControlElement.Kind.DPAD
        val isStick = el.kind == ControlElement.Kind.STICK
        val shaped = el.kind == ControlElement.Kind.BUTTON || el.kind == ControlElement.Kind.WHEEL
        if (!el.isService && !isDpad) {
            c.addView(ui.label(str(R.string.name_on_the_control)))
            c.addView(ui.input(el.shownLabel, mono = false).also { onText(it) { s -> change("label") { el.rename(s) } } }, ui.full(c, 4))
        }

        // ---- size ----
        fun size(v: Float) = (v * 2).roundToInt()
        val max = if (el.isZone) (ControlElement.MAX_ZONE_HALF * 2).toInt() else 80
        if (isDpad || (isStick && !el.floating) || (shaped && el.shape == ControlElement.Shape.CIRCLE)) {
            c.addView(ui.slider(str(R.string.size_of_the_screen_height), 4, max, size(el.hw), { "$it" }, onChange = { v ->
                change("size") { el.hw = v / 2f; el.hh = v / 2f }
            }).first)
        } else {
            c.addView(ui.slider(str(R.string.width_of_the_screen_height), 4, max, size(el.hw), { "$it" }, onChange = { v -> change("width") { el.hw = v / 2f } }).first)
            c.addView(ui.slider(str(R.string.height_of_the_screen_height), 4, max, size(el.hh), { "$it" }, onChange = { v -> change("height") { el.hh = v / 2f } }).first)
        }
        c.addView(ui.slider(str(R.string.opacity), 20, 100, el.alpha, { "$it %" }, onChange = { v -> change("alpha") { el.alpha = v } }, step = 5).first)

        if (shaped) {
            c.addView(ui.label(str(R.string.shape)))
            val shapes = listOf(ControlElement.Shape.CIRCLE to R.string.circle, ControlElement.Shape.ROUNDED to R.string.rounded,
                ControlElement.Shape.SQUARE to R.string.square, ControlElement.Shape.PILL to R.string.pill)
            c.addView(ui.row(*shapes.map { (shape, name) ->
                val on = el.shape == shape
                ControlPreviewView(activity, ControlElement("", ControlElement.Kind.BUTTON, ControlElement.Bind.KEY, hw = if (shape == ControlElement.Shape.CIRCLE) 5f else 7f, hh = 5f, shape = shape)).apply {
                    contentDescription = str(name)
                    background = RoundDrawable(if (on) Ui.ACCENT_SOFT else Ui.SURFACE_HI, if (on) Ui.ACCENT else 0, if (on) dp(2).toFloat() else 0f, dp(14).toFloat())
                    minimumHeight = dp(52)
                    ui.tappable(this, 14f)
                    setOnClickListener { if (!on) changeAndRebuild { el.shape = shape } }
                }
            }.toTypedArray(), gap = 6).apply { for (i in 0 until childCount) getChildAt(i).layoutParams.height = dp(52) })
        }

        // ---- colour ----
        c.addView(ui.label(str(R.string.colour)))
        val palette = ControlColors.PALETTE.map { it.first }
        val hex = ui.input(String.format("#%06X", el.color and 0xFFFFFF))
        var typing = false
        val (swatches, ring) = ui.swatches(palette, palette.indexOf(el.color)) { i ->
            change { el.color = palette[i] }
            typing = true
            hex.setText(String.format("#%06X", el.color and 0xFFFFFF))
            typing = false
        }
        c.addView(swatches, ui.full(c, 6))
        onText(hex) { s ->
            if (typing) return@onText
            val digits = s.trim().removePrefix("#")
            if (digits.length == 6) digits.toIntOrNull(16)?.let { rgb ->
                change("hex") { el.color = rgb or 0xFF000000.toInt() }
                ring(palette.indexOf(el.color))
            }
        }
        c.addView(line().apply {
            addView(ui.body(str(R.string.any_colour_rrggbb), Ui.MUTED, 13f), LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(hex, LinearLayout.LayoutParams(dp(112), LinearLayout.LayoutParams.WRAP_CONTENT))
        }, ui.full(c, 8))

        // ---- where it stands, when it is shown ----
        c.addView(ui.label(str(R.string.place_on_the_screen)))
        c.addView(ui.row(ui.ghost(str(R.string.centre), Ui.TEXT) { view?.align(ControlsView.Align.CENTER_X) },
            ui.ghost(str(R.string.centre_2), Ui.TEXT) { view?.align(ControlsView.Align.CENTER_Y) },
            ui.ghost(str(R.string.mirror), Ui.TEXT) { view?.align(ControlsView.Align.MIRROR) }, gap = 6))
        if (!el.isService && kbm) {
            val modes = listOf(ControlElement.Mode.GAME, ControlElement.Mode.MENU, ControlElement.Mode.BOTH)
            c.addView(ui.choice(str(R.string.when_it_is_shown), str(R.string.in_game_while_the_game_holds), listOf(str(R.string.in_game), str(R.string.in_menus), str(R.string.always)),
                modes.indexOf(el.mode).coerceAtLeast(0)) { i -> change { el.mode = modes[i] } }.first, ui.full(c, 6))
        }
    }

    // ---------------------------------------------------------------- the layout itself

    /** The layout's own settings: its name, what is lined up and shown, back to the template. */
    private fun openLayout() {
        val p = profile ?: return
        val v = view ?: return
        Sheet.open(activity) { bottom ->
            Sheet.frame(activity, LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(22), dp(18), dp(22), dp(14))
                addView(TextView(activity).apply {
                    text = p.name
                    setTextColor(Ui.TEXT)
                    textSize = 20f
                    typeface = Ui.BOLD
                })
                addView(ui.action(str(R.string.rename), "") {
                    Sheet.ask(activity, str(R.string.rename), p.name) { s -> p.name = s; nameText.text = s }
                })
                addView(ui.toggle(str(R.string.line_up_by_itself), str(R.string.line_up_note), v.snap) { on -> v.snap = on }.first)
                if (kbm) {
                    val modes = listOf(ControlElement.Mode.BOTH, ControlElement.Mode.GAME, ControlElement.Mode.MENU)
                    addView(ui.choice(str(R.string.show_for_editing), str(R.string.show_for_editing_note), listOf(str(R.string.all_2), str(R.string.in_game), str(R.string.in_menus)),
                        modes.indexOf(v.editMode)) { i -> v.editMode = modes[i] }.first)
                }
                addView(ui.action(str(R.string.reset_to_template), str(R.string.can_be_undone), color = Ui.DANGER) {
                    Sheet.close()
                    mark()
                    profiles?.reset(p)
                    v.selectElement(null)
                    v.rebuild()
                })
            }, bottom)
        }
    }

    // ---------------------------------------------------------------- show / hide

    fun show(view: ControlsView, profiles: ControlProfiles) {
        this.view = view
        this.profiles = profiles
        history.clear()
        opened = profiles.selected.elementsText()
        openedName = profiles.selected.name
        palettePage = 0
        nameText.text = openedName
        view.editMode = ControlElement.Mode.BOTH
        view.onSelectionChanged = { showSelection(it) }
        view.onBeforeEdit = { key -> mark(key) }
        view.onSelectedTap = { openPanel(it.el) }
        view.onHoldEmpty = { x, y -> openAdd(x, y) }
        view.onDragging = { on ->
            if (panelFor == null) showBar(!on) else if (!on) fillPanel()
            if (!on && panelFor == null) settleBar(animate = false)
        }
        panelFor = null
        panel.animate().cancel()
        panel.visibility = View.GONE
        bar.animate().cancel()
        bar.alpha = 1f
        bar.visibility = View.VISIBLE
        shownFor = null
        showSelection(view.chosen)
        paintHistory()
        root.visibility = View.VISIBLE
        root.bringToFront()
        placed = false
        bar.post { settleBar(animate = false) }
    }

    private val changed: Boolean get() = profile?.let { it.name != openedName || it.elementsText() != opened } ?: false

    /** Back: what is open closes first; leaving a changed layout asks whether to keep the changes. */
    fun back() {
        if (panelFor != null) return closePanel()
        if (view?.chosen?.isNotEmpty() == true && view?.gathering == true) {
            view?.selectElement(null)
            return
        }
        if (!changed) return onDone()
        Sheet.confirm(activity, str(R.string.keep_the_changes), "", yes = str(R.string.save), no = str(R.string.do_not_keep), onNo = {
            profile?.let { p ->
                p.restoreElements(opened)
                p.name = openedName
                view?.rebuild()
            }
            onDone()
        }) { onDone() }
    }

    fun hide() {
        hideKeyboard()
        Sheet.close()
        view?.apply {
            onSelectionChanged = null
            onBeforeEdit = null
            onSelectedTap = null
            onHoldEmpty = null
            onDragging = null
        }
        view = null
        profiles = null
        panelFor = null
        root.visibility = View.GONE
    }
}
