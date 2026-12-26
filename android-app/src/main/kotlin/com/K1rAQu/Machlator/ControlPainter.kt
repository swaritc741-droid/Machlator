package com.K1rAQu.Machlator

import android.content.Context
import android.graphics.Canvas
import android.graphics.CornerPathEffect
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.view.View
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin

/**
 * How the on-screen controls look: one painter for the game (ControlsView), the editor and the previews of the
 * editor's palette.
 *
 * At rest a control is dark glass with a hairline rim and a light label, so the picture shows through and nothing
 * shouts. Touched, it fills with the accent (or with its own colour, when the player gave it one) and gets a soft
 * halo; a latched button (tap on / tap off) keeps a tinted body and an accent rim. Small marks tell the kinds apart
 * without words: a dot for a latch, chevrons for turbo, crosshair ticks for a button that aims, dots for a macro.
 * Service buttons (gear, keyboard, hide, next layout) are bare icons until they are touched.
 */
class ControlPainter {
    /** Pixels in a layout unit. */
    var unit = 1f
    /** The editor: areas (touchpads, floating-stick zones) are outlined and named, nothing is hidden. */
    var editing = false
    /**
     * A layout as a small picture: what tells one from another has to be seen at a glance, so controls and areas are filled,
     * and a label smaller than [leastText] pixels is left out.
     */
    var preview = false
    var leastText = 0f
    /** The shift layer is on: buttons with an alternative show its name. */
    var layerOn = false

    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
    }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { typeface = Ui.MEDIUM; textAlign = Paint.Align.CENTER }
    private val subText = Paint(Paint.ANTI_ALIAS_FLAG).apply { typeface = Ui.REGULAR; textAlign = Paint.Align.CENTER }
    private val rect = RectF()
    private val inner = RectF()
    private val path = Path()
    private var dash: DashPathEffect? = null  // for a unit of dashUnit
    private var dashUnit = 0f
    private var round: CornerPathEffect? = null  // for corners of roundBy
    private var roundBy = 0f
    private var am = 1f  // the opacity of the control being drawn

    companion object {
        private const val GLASS = 0xFF0C0E13.toInt()
        private const val WHITE = 0xFFFFFFFF.toInt()
        private val ARM_X = floatArrayOf(0f, 0f, -1f, 1f)
        private val ARM_Y = floatArrayOf(-1f, 1f, 0f, 0f)

        /** The arrow of a mouse pointer: its tip at ([x], [y]), [h] tall. */
        fun pointerPath(p: Path, x: Float, y: Float, h: Float) {
            p.reset()
            p.moveTo(x, y)
            p.lineTo(x, y + h * 0.86f)
            p.lineTo(x + h * 0.20f, y + h * 0.68f)
            p.lineTo(x + h * 0.33f, y + h)
            p.lineTo(x + h * 0.47f, y + h * 0.94f)
            p.lineTo(x + h * 0.34f, y + h * 0.63f)
            p.lineTo(x + h * 0.60f, y + h * 0.61f)
            p.close()
        }
    }

    private fun c(color: Int, alpha: Int): Int = Ui.alpha(color, (alpha * am).toInt().coerceIn(0, 255))

    /** What a touched control lights up with: the accent; in the console look white, so a press only brightens the outline. */
    private fun accentOf(el: ControlElement): Int = if (el.console) WHITE else if (el.color == ControlColors.NEUTRAL) ControlColors.ACCENT else el.color
    private fun rimOf(el: ControlElement, alpha: Int): Int =
        if (el.color == ControlColors.NEUTRAL) c(WHITE, alpha * 2 / 3) else c(el.color, alpha)

    private fun hairline(): Float = max((if (preview) 0.6f else 0.34f) * unit, 1.5f)

    /** Draws one control. [active]: ControlsEngine.active; [radius]: ControlsEngine.stickRadius for a stick. */
    fun draw(canvas: Canvas, it: ControlsEngine.Item, active: Boolean, radius: Float) {
        am = (it.el.alpha / 100f).let { a -> if (editing) max(a, 0.45f) else a }
        when {
            it.isTouchpad -> drawTouchpad(canvas, it)
            it.isDpad -> drawDpad(canvas, it)
            it.isStick -> drawStick(canvas, it, radius)
            it.isService -> drawService(canvas, it, active)
            else -> drawButton(canvas, it, active)
        }
        am = 1f
    }

    // ---------------------------------------------------------------- buttons

    private fun cornerRadius(it: ControlsEngine.Item): Float {
        val m = min(it.hw, it.hh)
        return when (it.el.shape) {
            ControlElement.Shape.CIRCLE, ControlElement.Shape.PILL -> m
            ControlElement.Shape.ROUNDED -> m * (if (it.el.console) 0.6f else 0.42f)
            ControlElement.Shape.TRIGGER -> m * 0.42f
            ControlElement.Shape.SQUARE -> m * 0.14f
        }
    }

    /** The control's outline: a circle keeps to a circle (the smaller half size), other shapes fill their box. */
    private fun shapeRect(it: ControlsEngine.Item) {
        if (it.el.shape == ControlElement.Shape.CIRCLE) {
            val r = min(it.hw, it.hh)
            rect.set(it.cx - r, it.cy - r, it.cx + r, it.cy + r)
        } else {
            rect.set(it.cx - it.hw, it.cy - it.hh, it.cx + it.hw, it.cy + it.hh)
        }
    }

    private val domed = FloatArray(8)

    /** A rounded box; a TRIGGER has a domed top (radius half its width) and small lower corners (0.17). */
    private fun drawOutline(canvas: Canvas, it: ControlsEngine.Item, box: RectF, r: Float, paint: Paint) {
        if (it.el.shape != ControlElement.Shape.TRIGGER) return canvas.drawRoundRect(box, r, r, paint)
        val top = box.width() * 0.5f
        val low = box.width() * 0.17f
        for (i in 0 until 4) { domed[i] = top; domed[4 + i] = low }
        path.reset()
        path.addRoundRect(box, domed, Path.Direction.CW)
        canvas.drawPath(path, paint)
    }

    private fun drawBody(canvas: Canvas, it: ControlsEngine.Item, active: Boolean): Int {
        val el = it.el
        val accent = accentOf(el)
        val r = cornerRadius(it)
        shapeRect(it)
        val touched = it.pressed || it.running
        if (touched) {
            // The halo: a wide soft ring just outside the rim.
            val g = 0.8f * unit
            inner.set(rect.left - g, rect.top - g, rect.right + g, rect.bottom + g)
            stroke.strokeWidth = 1.3f * unit
            stroke.color = c(accent, 0x44)
            drawOutline(canvas, it, inner, r + g, stroke)
        }
        fill.color = when {
            touched -> c(accent, if (el.console) 0x59 else 0xEB)
            active -> c(accent, 0x4D)
            preview -> if (el.color == ControlColors.NEUTRAL) c(WHITE, 0x2B) else c(el.color, 0x66)
            else -> c(GLASS, if (el.console) 0x2E else 0x73)
        }
        drawOutline(canvas, it, rect, r, fill)
        stroke.strokeWidth = if (active && !touched) 0.55f * unit else hairline()
        stroke.color = if (active) c(accent, 0xFF) else rimOf(el, if (preview) 0xD0 else if (el.console) 0xDC else 0x7A)
        drawOutline(canvas, it, rect, r, stroke)
        return when {
            touched && !el.console -> Ui.alpha(Ui.onColor(accent), (255 * am).toInt())
            el.color == ControlColors.NEUTRAL || el.console -> c(ControlColors.NEUTRAL, 0xF2)
            else -> c(el.color, 0xFF)
        }
    }

    private fun drawLabel(canvas: Canvas, it: ControlsEngine.Item, label: String, sub: String, fg: Int, lift: Float) {
        val m = min(it.hw, it.hh)
        var size = if (preview) m * 0.95f else (m * 0.6f).coerceIn(2.1f * unit, 5f * unit)
        text.textSize = size
        val maxW = (if (it.el.shape == ControlElement.Shape.CIRCLE) m else it.hw) * 1.66f
        val tw = text.measureText(label)
        if (tw > maxW && tw > 0f) {
            size *= maxW / tw
            text.textSize = size
        }
        if (size < leastText) return
        text.color = fg
        val cy = it.cy - lift
        val showSub = !preview && sub.isNotEmpty() && sub != label && m >= 4.2f * unit
        if (!showSub) {
            canvas.drawText(label, it.cx, cy - (text.ascent() + text.descent()) / 2f, text)
        } else {
            subText.textSize = size * 0.6f
            subText.color = Ui.alpha(fg, ((fg ushr 24) * 0.66f).toInt())
            val th = text.descent() - text.ascent()
            val sh = subText.descent() - subText.ascent()
            val top = cy - (th + sh) / 2f
            canvas.drawText(label, it.cx, top - text.ascent(), text)
            canvas.drawText(sub, it.cx, top + th - subText.ascent(), subText)
        }
    }

    /** The pictures on the view, menu, L3 and R3 buttons of the console look (an empty label), drawn: fonts differ per device. */
    private fun drawPadIcon(canvas: Canvas, it: ControlsEngine.Item, code: Int, fg: Int) {
        val r = min(it.hw, it.hh)
        val x = it.cx
        val y = it.cy
        stroke.color = fg
        stroke.strokeWidth = max(r * 0.075f, 1.5f)
        fill.color = fg
        when (code) {
            PadButtons.MENU -> for (i in -1..1) canvas.drawLine(x - r * 0.48f, y + i * r * 0.26f, x + r * 0.48f, y + i * r * 0.26f, stroke)
            PadButtons.OPTIONS -> {
                // Two windows: the back one shows its top and left edge, the front one is whole.
                path.reset()
                path.moveTo(x - r * 0.15f, y - r * 0.31f); path.lineTo(x - r * 0.51f, y - r * 0.31f); path.lineTo(x - r * 0.51f, y + r * 0.15f)
                canvas.drawPath(path, stroke)
                canvas.drawRect(x - r * 0.14f, y - r * 0.12f, x + r * 0.58f, y + r * 0.36f, stroke)
            }
            PadButtons.L3, PadButtons.R3 -> {
                // An arrow pressing down on a stick top (a bar on two legs) that carries the letter.
                path.reset()
                path.moveTo(x - r * 0.16f, y - r * 0.58f); path.lineTo(x + r * 0.16f, y - r * 0.58f); path.lineTo(x + r * 0.16f, y - r * 0.45f)
                path.lineTo(x + r * 0.36f, y - r * 0.45f); path.lineTo(x, y - r * 0.2f); path.lineTo(x - r * 0.36f, y - r * 0.45f)
                path.lineTo(x - r * 0.16f, y - r * 0.45f); path.close()
                canvas.drawPath(path, fill)
                inner.set(x - r * 0.6f, y - r * 0.12f, x + r * 0.6f, y + r * 0.12f)
                canvas.drawRoundRect(inner, r * 0.1f, r * 0.1f, stroke)
                canvas.drawLine(x - r * 0.45f, y + r * 0.12f, x - r * 0.45f, y + r * 0.58f, stroke)
                canvas.drawLine(x + r * 0.45f, y + r * 0.12f, x + r * 0.45f, y + r * 0.58f, stroke)
                text.textSize = r * 0.42f
                text.color = fg
                canvas.drawText(if (code == PadButtons.L3) "L" else "R", x, y + r * 0.4f - (text.ascent() + text.descent()) / 2f, text)
            }
        }
    }

    private fun drawButton(canvas: Canvas, it: ControlsEngine.Item, active: Boolean) {
        val el = it.el
        val fg = drawBody(canvas, it, active)
        val m = min(it.hw, it.hh)
        if (el.console && el.bind == ControlElement.Bind.PAD_BUTTON && el.label.isEmpty()) {
            drawPadIcon(canvas, it, el.codes.firstOrNull() ?: -1, fg)
            return
        }
        val alt = el.alt
        val showAlt = layerOn && alt != null && el.bind != ControlElement.Bind.MACRO
        val label = if (showAlt) alt.name else el.shownLabel
        val marked = !preview && (el.press != ControlElement.Press.HOLD || el.bind == ControlElement.Bind.MACRO || it.isWheel)
        // The mark sits under the label, so the label moves up a little to keep the pair centred.
        drawLabel(canvas, it, label, if (showAlt) "" else el.shownSub, fg, if (marked && m >= 3.4f * unit) m * 0.08f else 0f)
        val my = it.cy + m * 0.66f
        val ms = (m * 0.1f).coerceIn(0.35f * unit, 0.7f * unit)
        stroke.strokeWidth = max(0.3f * unit, 1.3f)
        stroke.color = fg
        fill.color = fg
        when {
            !marked -> {}
            it.isWheel -> {
                // A radial menu: a ring of dots, one per choice.
                val n = el.steps.size.coerceIn(1, 12)
                val rr = m + 1.1f * unit
                for (i in 0 until n) {
                    val a = (i * 2.0 * PI / n - PI / 2.0).toFloat()
                    fill.color = if (it.pressed) c(accentOf(el), 0xFF) else rimOf(el, 0xB0)
                    canvas.drawCircle(it.cx + cos(a) * rr, it.cy + sin(a) * rr, 0.42f * unit, fill)
                }
            }
            el.bind == ControlElement.Bind.MACRO && !el.chord -> for (i in -1..1) canvas.drawCircle(it.cx + i * ms * 2.6f, my, ms * 0.8f, fill)
            el.press == ControlElement.Press.TOGGLE -> {
                // A latch: hollow while off, filled while on.
                if (it.latched) canvas.drawCircle(it.cx, my, ms, fill) else canvas.drawCircle(it.cx, my, ms, stroke)
            }
            el.press == ControlElement.Press.TURBO -> for (i in 0..1) {
                val x = it.cx + (i - 0.5f) * ms * 2.2f
                path.reset()
                path.moveTo(x - ms * 0.6f, my - ms)
                path.lineTo(x + ms * 0.6f, my)
                path.lineTo(x - ms * 0.6f, my + ms)
                canvas.drawPath(path, stroke)
            }
        }
        if (el.aim) {
            // A button that aims: crosshair ticks outside the rim.
            shapeRect(it)
            val g = 0.7f * unit
            val l = 1.3f * unit
            stroke.strokeWidth = hairline()
            stroke.color = if (active) c(accentOf(el), 0xFF) else rimOf(el, 0xC8)
            canvas.drawLine(it.cx, rect.top - g, it.cx, rect.top - g - l, stroke)
            canvas.drawLine(it.cx, rect.bottom + g, it.cx, rect.bottom + g + l, stroke)
            canvas.drawLine(rect.left - g, it.cy, rect.left - g - l, it.cy, stroke)
            canvas.drawLine(rect.right + g, it.cy, rect.right + g + l, it.cy, stroke)
        }
    }

    /**
     * The open ring of a radial menu, drawn over every other control: a sector per choice, the one under the finger
     * filled.
     */
    fun drawWheelRing(canvas: Canvas, it: ControlsEngine.Item) {
        val el = it.el
        val n = el.steps.size
        if (!it.isWheel || !it.pressed || n == 0) return
        am = 1f
        val m = min(it.hw, it.hh)
        val r0 = m * 1.25f
        val r1 = max(m * 2.9f, 15f * unit)
        val step = 360f / n
        rect.set(it.cx - r1, it.cy - r1, it.cx + r1, it.cy + r1)
        inner.set(it.cx - r0, it.cy - r0, it.cx + r0, it.cy + r0)
        val accent = accentOf(el)
        for (i in 0 until n) {
            val start = -90f + (i - 0.5f) * step
            val gap = if (n > 1) 1.2f else 0f
            path.reset()
            path.arcTo(rect, start + gap, step - 2f * gap, true)
            path.arcTo(inner, start + step - gap, -(step - 2f * gap), false)
            path.close()
            val on = i == it.sector
            fill.color = if (on) Ui.alpha(accent, 0xE6) else Ui.alpha(GLASS, 0xC4)
            canvas.drawPath(path, fill)
            stroke.strokeWidth = hairline()
            stroke.color = if (on) accent else Ui.alpha(WHITE, 0x40)
            canvas.drawPath(path, stroke)
            val a = ((-90f + i * step) * PI / 180.0).toFloat()
            val rm = (r0 + r1) / 2f
            val name = el.steps[i].name
            text.textSize = ((r1 - r0) * 0.34f).coerceIn(2.2f * unit, 4.4f * unit)
            val maxW = (r1 - r0) * 0.9f
            val tw = text.measureText(name)
            if (tw > maxW && tw > 0f) text.textSize *= maxW / tw
            text.color = if (on) Ui.onColor(accent) else Ui.alpha(ControlColors.NEUTRAL, 0xF2)
            canvas.drawText(name, it.cx + cos(a) * rm, it.cy + sin(a) * rm - (text.ascent() + text.descent()) / 2f, text)
        }
    }

    // ---------------------------------------------------------------- service buttons

    private fun drawService(canvas: Canvas, it: ControlsEngine.Item, active: Boolean) {
        val el = it.el
        val r = cornerRadius(it)
        shapeRect(it)
        val accent = accentOf(el)
        if (it.pressed) {
            fill.color = c(accent, 0xEB)
            canvas.drawRoundRect(rect, r, r, fill)
        } else if (editing || active) {
            fill.color = c(GLASS, 0x73)
            canvas.drawRoundRect(rect, r, r, fill)
            stroke.strokeWidth = hairline()
            stroke.color = if (active) c(accent, 0xFF) else rimOf(el, 0x7A)
            canvas.drawRoundRect(rect, r, r, stroke)
        } else {
            // Bare: only a faint disc keeps the icon readable over a bright picture.
            fill.color = c(GLASS, 0x33)
            canvas.drawRoundRect(rect, r, r, fill)
        }
        val fg = when {
            it.pressed -> Ui.onColor(accent)
            el.color == ControlColors.NEUTRAL -> c(WHITE, if (editing || active) 0xE6 else 0xA6)
            else -> c(el.color, 0xE6)
        }
        stroke.strokeWidth = max(0.38f * unit, 1.6f)
        stroke.color = fg
        fill.color = fg
        when (el.bind) {
            ControlElement.Bind.KEYBOARD -> drawKeyboard(canvas, it)
            ControlElement.Bind.HIDE_CONTROLS -> drawEye(canvas, it, active)
            ControlElement.Bind.SWITCH_LAYOUT -> drawLayers(canvas, it)
            ControlElement.Bind.POINTER_MODE -> drawPointer(canvas, it, active)
            else -> drawGear(canvas, it)
        }
    }

    /** Settings gear: an eight-tooth outline with a hub, drawn (no glyph: fonts differ per device). */
    private fun drawGear(canvas: Canvas, c: ControlsEngine.Item) {
        val ro = min(c.hw, c.hh) * 0.6f
        val ri = ro * 0.72f
        val teeth = 8
        val step = (2.0 * PI / teeth).toFloat()
        path.reset()
        for (i in 0 until teeth) {
            for (j in 0..3) {
                val a = i * step + step * (if (j == 0) -0.30f else if (j == 1) -0.17f else if (j == 2) 0.17f else 0.30f)
                val r = if (j == 0 || j == 3) ri else ro
                val x = c.cx + cos(a) * r
                val y = c.cy + sin(a) * r
                if (i == 0 && j == 0) path.moveTo(x, y) else path.lineTo(x, y)
            }
        }
        path.close()
        canvas.drawPath(path, stroke)
        canvas.drawCircle(c.cx, c.cy, ro * 0.30f, stroke)
    }

    /** Keyboard: a rounded body with two rows of keys and a space bar. */
    private fun drawKeyboard(canvas: Canvas, c: ControlsEngine.Item) {
        val w = min(c.hw, c.hh) * 1.2f
        val h = w * 0.66f
        rect.set(c.cx - w / 2f, c.cy - h / 2f, c.cx + w / 2f, c.cy + h / 2f)
        canvas.drawRoundRect(rect, h * 0.18f, h * 0.18f, stroke)
        val k = w * 0.07f  // half a key
        for (row in 0..1) {
            val y = c.cy - h * 0.22f + row * h * 0.24f
            for (i in 0..4) {
                val x = c.cx - w * 0.32f + i * w * 0.16f
                canvas.drawRect(x - k, y - k * 0.8f, x + k, y + k * 0.8f, fill)
            }
        }
        val sy = c.cy + h * 0.26f
        canvas.drawRect(c.cx - w * 0.24f, sy - k * 0.8f, c.cx + w * 0.24f, sy + k * 0.8f, fill)
    }

    /** Hide the controls: an eye; struck through while they are hidden. */
    private fun drawEye(canvas: Canvas, c: ControlsEngine.Item, hidden: Boolean) {
        val w = min(c.hw, c.hh) * 0.66f
        val h = w * 0.58f
        path.reset()
        path.moveTo(c.cx - w, c.cy)
        path.quadTo(c.cx, c.cy - h * 2f, c.cx + w, c.cy)
        path.quadTo(c.cx, c.cy + h * 2f, c.cx - w, c.cy)
        path.close()
        canvas.drawPath(path, stroke)
        canvas.drawCircle(c.cx, c.cy, w * 0.28f, fill)
        if (hidden) canvas.drawLine(c.cx - w * 0.8f, c.cy + w * 0.8f, c.cx + w * 0.8f, c.cy - w * 0.8f, stroke)
    }

    /** Touch / mouse: the mouse pointer, filled while the finger steers one. */
    private fun drawPointer(canvas: Canvas, c: ControlsEngine.Item, mouse: Boolean) {
        val h = min(c.hw, c.hh) * 1.25f
        pointerPath(path, c.cx - h * 0.28f, c.cy - h * 0.5f, h)
        if (mouse) canvas.drawPath(path, fill)
        canvas.drawPath(path, stroke)
    }

    /** The next layout: two sheets, one behind the other. */
    private fun drawLayers(canvas: Canvas, c: ControlsEngine.Item) {
        val s = min(c.hw, c.hh) * 0.42f
        val o = s * 0.42f
        rect.set(c.cx - s + o, c.cy - s - o, c.cx + s + o, c.cy + s - o)
        canvas.drawRoundRect(rect, s * 0.3f, s * 0.3f, stroke)
        rect.set(c.cx - s - o, c.cy - s + o, c.cx + s - o, c.cy + s + o)
        fill.color = Ui.alpha(GLASS, 0xFF)
        val keep = stroke.color
        canvas.drawRoundRect(rect, s * 0.3f, s * 0.3f, fill)
        stroke.color = keep
        canvas.drawRoundRect(rect, s * 0.3f, s * 0.3f, stroke)
    }

    // ---------------------------------------------------------------- sticks, d-pads, touchpads

    private fun drawZone(canvas: Canvas, it: ControlsEngine.Item, name: String) {
        rect.set(it.cx - it.hw, it.cy - it.hh, it.cx + it.hw, it.cy + it.hh)
        stroke.strokeWidth = hairline()
        stroke.color = rimOf(it.el, 0x8C)
        if (dash == null || dashUnit != unit) {
            dash = DashPathEffect(floatArrayOf(1.6f * unit, 1.2f * unit), 0f)
            dashUnit = unit
        }
        stroke.pathEffect = dash
        canvas.drawRoundRect(rect, 2.4f * unit, 2.4f * unit, stroke)
        stroke.pathEffect = null
        fill.color = c(accentOf(it.el), 0x12)
        canvas.drawRoundRect(rect, 2.4f * unit, 2.4f * unit, fill)
        if (name.isNotEmpty()) {
            subText.textSize = min(2.8f * unit, it.hh * 0.5f)
            subText.color = c(ControlColors.NEUTRAL, 0xC0)
            canvas.drawText(name, it.cx, it.cy - it.hh + subText.textSize * 1.5f, subText)
        }
    }

    /** An area in a small picture: a tinted field, named when there is room for the word. */
    private fun drawField(canvas: Canvas, it: ControlsEngine.Item, color: Int, name: String) {
        val r = 4f * unit
        val e = 1.2f * unit
        rect.set(it.cx - it.hw + e, it.cy - it.hh + e, it.cx + it.hw - e, it.cy + it.hh - e)
        val quiet = color == WHITE
        fill.color = c(color, if (quiet) 0x10 else 0x24)
        canvas.drawRoundRect(rect, r, r, fill)
        stroke.strokeWidth = hairline()
        stroke.color = c(color, if (quiet) 0x30 else 0x59)
        canvas.drawRoundRect(rect, r, r, stroke)
        text.textSize = max(leastText, 5.4f * unit)
        if (name.isEmpty() || text.measureText(name) > rect.width() * 0.5f) return
        text.color = c(WHITE, 0xB8)
        canvas.drawText(name, it.cx, it.cy - it.hh * 0.4f, text)
    }

    private fun drawTouchpad(canvas: Canvas, it: ControlsEngine.Item) {
        if (preview) {
            drawField(canvas, it, accentOf(it.el), it.el.shownLabel)
            return
        }
        if (editing) {
            drawZone(canvas, it, it.el.shownLabel)
            return
        }
        // In the game the camera area is four faint corners: it tells where it is and stays out of the picture.
        val l = min(3.2f * unit, min(it.hw, it.hh) * 0.5f)
        val r = 1.6f * unit
        stroke.strokeWidth = hairline()
        stroke.color = c(if (it.el.color == ControlColors.NEUTRAL) WHITE else it.el.color, if (it.pressed) 0x80 else 0x30)
        val x0 = it.cx - it.hw
        val x1 = it.cx + it.hw
        val y0 = it.cy - it.hh
        val y1 = it.cy + it.hh
        for (i in 0..1) {
            val x = if (i == 0) x0 else x1
            val sx = if (i == 0) 1f else -1f
            for (j in 0..1) {
                val y = if (j == 0) y0 else y1
                val sy = if (j == 0) 1f else -1f
                path.reset()
                path.moveTo(x, y + sy * l)
                path.lineTo(x, y + sy * r)
                path.quadTo(x, y, x + sx * r, y)
                path.lineTo(x + sx * l, y)
                canvas.drawPath(path, stroke)
            }
        }
    }

    private fun drawStick(canvas: Canvas, s: ControlsEngine.Item, radius: Float) {
        val el = s.el
        val held = s.pointer >= 0
        val accent = accentOf(el)
        if (s.isFloating && editing) drawZone(canvas, s, str(R.string.stick_area))
        // A floating stick rests faint in the middle of its area and comes up under the thumb.
        val quiet = if (s.isFloating && !held && !editing && !preview) 0.45f else 1f
        if (preview && s.isFloating) drawField(canvas, s, WHITE, "")
        val keep = am
        am *= quiet
        val ox = if (held) s.ox else s.cx
        val oy = if (held) s.oy else s.cy
        fill.color = if (preview) c(WHITE, 0x1A) else c(GLASS, if (el.console) 0x0F else 0x52)
        canvas.drawCircle(ox, oy, radius, fill)
        val atEdge = s.edgeHeld != null
        stroke.strokeWidth = if (atEdge) 0.7f * unit else hairline()
        stroke.color = if (atEdge) c(accent, 0xFF) else rimOf(el, if (held) 0xD0 else if (el.console) 0x38 else 0x70)
        canvas.drawCircle(ox, oy, radius, stroke)
        if (el.console && el.edge != null) {
            // The run arc above the ring: the knob pushed up into it holds the edge action.
            stroke.strokeWidth = 0.5f * unit
            stroke.color = if (atEdge) c(accent, 0xFF) else c(WHITE, 0xE6)
            val ra = radius * 1.083f
            rect.set(ox - ra, oy - ra, ox + ra, oy + ra)
            canvas.drawArc(rect, -126f, 72f, false, stroke)
        }
        val knob = radius * (if (el.console) 0.285f else 0.42f)
        val kx = ox + s.nx * (radius - knob * 0.45f)
        val ky = oy - s.ny * (radius - knob * 0.45f)
        if (held) {
            stroke.strokeWidth = 1.1f * unit
            stroke.color = c(accent, 0x40)
            canvas.drawCircle(kx, ky, knob + 0.7f * unit, stroke)
        }
        fill.color = if (held) c(accent, if (el.console) 0x59 else 0xEB) else if (preview) c(WHITE, 0x2B) else c(GLASS, if (el.console) 0x30 else 0x99)
        canvas.drawCircle(kx, ky, knob, fill)
        stroke.strokeWidth = hairline()
        stroke.color = if (held) c(accent, 0xFF) else rimOf(el, if (el.console) 0xDC else 0xB4)
        canvas.drawCircle(kx, ky, knob, stroke)
        if (el.label.isNotEmpty() && (editing || !held)) {
            text.textSize = (knob * 0.5f).coerceIn(1.8f * unit, 3.4f * unit)
            text.color = if (el.color == ControlColors.NEUTRAL) c(ControlColors.NEUTRAL, 0xE6) else c(el.color, 0xFF)
            val maxW = knob * 1.7f
            val tw = text.measureText(el.label)
            if (tw > maxW && tw > 0f) text.textSize *= maxW / tw
            if (text.textSize >= leastText) canvas.drawText(el.label, kx, ky - (text.ascent() + text.descent()) / 2f, text)
        }
        am = keep
    }

    private fun armOn(d: ControlsEngine.Item, arm: Int): Boolean = when (arm) {
        0 -> d.ny > 0.5f
        1 -> d.ny < -0.5f
        2 -> d.nx < -0.5f
        else -> d.nx > 0.5f
    }

    /** A d-pad: one cross; the arm (or two, on a diagonal) under the finger fills with the accent. */
    private fun drawDpad(canvas: Canvas, d: ControlsEngine.Item) {
        val el = d.el
        val accent = accentOf(el)
        val r = min(d.hw, d.hh)
        val a = r * 0.36f  // half the width of an arm
        path.reset()
        path.moveTo(d.cx - a, d.cy - r); path.lineTo(d.cx + a, d.cy - r); path.lineTo(d.cx + a, d.cy - a)
        path.lineTo(d.cx + r, d.cy - a); path.lineTo(d.cx + r, d.cy + a); path.lineTo(d.cx + a, d.cy + a)
        path.lineTo(d.cx + a, d.cy + r); path.lineTo(d.cx - a, d.cy + r); path.lineTo(d.cx - a, d.cy + a)
        path.lineTo(d.cx - r, d.cy + a); path.lineTo(d.cx - r, d.cy - a); path.lineTo(d.cx - a, d.cy - a)
        path.close()
        if (round == null || roundBy != a * (if (el.console) 0.9f else 0.5f)) {
            roundBy = a * (if (el.console) 0.9f else 0.5f)
            round = CornerPathEffect(roundBy)
        }
        fill.pathEffect = round
        stroke.pathEffect = round
        fill.color = if (preview) c(WHITE, 0x2B) else c(GLASS, if (el.console) 0x2E else 0x73)
        canvas.drawPath(path, fill)
        fill.pathEffect = null
        // Arms: up, down, left, right, each by its direction on screen.
        for (arm in 0..3) {
            if (!armOn(d, arm)) continue
            val ux = ARM_X[arm]
            val uy = ARM_Y[arm]
            fill.color = c(accent, if (el.console) 0x59 else 0xEB)
            val x0 = d.cx + ux * a
            val y0 = d.cy + uy * a
            val x1 = d.cx + ux * r
            val y1 = d.cy + uy * r
            rect.set(minOf(x0, x1) - abs(uy) * a, minOf(y0, y1) - abs(ux) * a, maxOf(x0, x1) + abs(uy) * a, maxOf(y0, y1) + abs(ux) * a)
            canvas.drawRoundRect(rect, a * 0.5f, a * 0.5f, fill)
        }
        stroke.strokeWidth = hairline()
        stroke.color = rimOf(el, if (d.pointer >= 0) 0xD0 else if (el.console) 0xDC else 0x7A)
        canvas.drawPath(path, stroke)
        stroke.pathEffect = null
        if (el.console) return  // the console look has no arrows
        // The arrow of each arm.
        val t = a * 0.46f
        for (arm in 0..3) {
            val ux = ARM_X[arm]
            val uy = ARM_Y[arm]
            val on = armOn(d, arm)
            val mx = d.cx + ux * (r + a) / 2f
            val my = d.cy + uy * (r + a) / 2f
            path.reset()
            path.moveTo(mx + ux * t, my + uy * t)
            path.lineTo(mx - ux * t * 0.6f + uy * t, my - uy * t * 0.6f + ux * t)
            path.lineTo(mx - ux * t * 0.6f - uy * t, my - uy * t * 0.6f - ux * t)
            path.close()
            fill.color = if (on) Ui.alpha(Ui.onColor(accent), (255 * am).toInt())
            else if (el.color == ControlColors.NEUTRAL) c(ControlColors.NEUTRAL, 0xD0) else c(el.color, 0xE6)
            canvas.drawPath(path, fill)
        }
    }
}

/** A control drawn alone at rest: the picture of a kind in the editor's palette. */
class ControlPreviewView(ctx: Context, element: ControlElement) : View(ctx) {
    private val painter = ControlPainter()
    private val item = ControlsEngine.Item(element.copy().apply {
        // An area is shown as a small outlined box, whatever its real size.
        if (isZone) {
            hw = 15f
            hh = 9f
        }
    })

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return
        val e = item.el
        // The unit that fits the control into the tile, but no larger than the size it has on a phone's screen.
        val u = min(min(w * 0.42f / e.hw, h * 0.40f / e.hh), h / 13f)
        painter.unit = u
        painter.editing = e.kind == ControlElement.Kind.TOUCHPAD
        item.cx = w / 2f
        item.cy = h / 2f
        item.ox = item.cx
        item.oy = item.cy
        item.hw = e.hw * u
        item.hh = e.hh * u
        val radius = if (item.isFloating) min(item.hw, item.hh) * 0.8f else min(item.hw, item.hh)
        if (item.isFloating) {
            // The zone's dashed box with the stick inside it.
            painter.editing = true
        }
        painter.draw(canvas, item, false, radius)
    }
}
