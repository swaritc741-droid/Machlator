package com.K1rAQu.Machlator

import kotlin.math.abs
import kotlin.math.max
import kotlin.math.min

/**
 * What a gyroscope says while it does not turn, taken off its readings. Android does it for the phone's own; a controller's
 * come as they are, and one lying on a table can turn the view by itself (issue 165). It lies still while a second's readings
 * stay together, and their middles over a tenth of a second closer still: a hand trembles, and sways besides.
 */
class GyroRest {
    companion object {
        private const val PART = 0.1f
        private const val PARTS = 10
        /** How far apart single readings of a still one may be, rad/s (3.4 degrees a second: a cheap sensor's noise). */
        const val NOISE = 0.06f
        /** And the middles of its tenths of a second (0.9 degrees). */
        const val SWAY = 0.015f
        /** Turning faster than this is no error of a sensor. */
        const val MOST = 0.35f
        /** After the first time the rest moves no more than this in a second, or a quarter of the way: it changes with warmth. */
        private const val STEP = 0.01f
    }

    /** One axis over the second that runs. */
    private class Axis {
        var rest = 0f
        private var low = 0f
        private var high = 0f
        private var lowPart = 0f
        private var highPart = 0f
        private var part = 0f
        private var sum = 0f

        /** False: too far from the readings before it. */
        fun take(v: Float, first: Boolean): Boolean {
            low = if (first) v else min(low, v)
            high = if (first) v else max(high, v)
            part += v
            return high - low <= NOISE
        }

        /** A tenth of a second is over: [count] readings. */
        fun endPart(count: Int, first: Boolean): Boolean {
            val middle = part / count
            part = 0f
            lowPart = if (first) middle else min(lowPart, middle)
            highPart = if (first) middle else max(highPart, middle)
            sum = if (first) middle else sum + middle
            return highPart - lowPart <= SWAY
        }

        fun middle() = sum / PARTS
        fun clear() {
            part = 0f
        }

        fun settle(whole: Boolean) {
            val way = middle() - rest
            val most = max(STEP, abs(way) / 4)
            rest += if (whole) way else way.coerceIn(-most, most)
        }
    }

    private val yawAxis = Axis()
    private val pitchAxis = Axis()
    private var count = 0
    private var seconds = 0f
    private var parts = 0

    val yaw get() = yawAxis.rest
    val pitch get() = pitchAxis.rest
    /** Found at least once. */
    var known = false
        private set

    /** One reading and the time since the one before; true when the rest was found for the first time. */
    fun reading(y: Float, p: Float, dt: Float): Boolean {
        val first = count == 0 && parts == 0
        val still = yawAxis.take(y, first) and pitchAxis.take(p, first)
        count++
        seconds += dt
        if (!still) return again()
        if (seconds < PART) return false
        val steady = yawAxis.endPart(count, parts == 0) and pitchAxis.endPart(count, parts == 0)
        count = 0
        seconds = 0f
        if (!steady) return again()
        if (++parts < PARTS) return false
        val believed = abs(yawAxis.middle()) <= MOST && abs(pitchAxis.middle()) <= MOST
        val found = believed && !known
        if (believed) {
            yawAxis.settle(found)
            pitchAxis.settle(found)
            known = true
        }
        again()
        return found
    }

    /** It moves, or the second is over: the next one begins. */
    private fun again(): Boolean {
        yawAxis.clear()
        pitchAxis.clear()
        count = 0
        seconds = 0f
        parts = 0
        return false
    }
}

/**
 * Gyroscope aiming with a real controller (LiveSettings.gyroMode): its state goes on to [out] with the turn added to the
 * right stick, as the on-screen controller does it (ControlsEngine.gyro). "With marked buttons" means here: while the left
 * trigger is held, the aim button of nearly every game; the marks belong to the buttons on the screen.
 *
 * Without an Android class: the PC test (tests/test_controls) drives it.
 */
class GyroStick(
    private val out: PadOutput,
    /** The controller plays the game now, not the settings panel. */
    private val plays: () -> Boolean = { true },
) : PadOutput {
    companion object {
        private const val AIM_TRIGGER = 0.3f
        private const val NINTENDO = 0x057e

        /**
         * What a controller's gyroscope says, as the player sees it: turning to the right and tilting its far side up, in
         * the sensor's unit. A controller held in both hands has x to its right, y up and z towards the player, so there
         * is nothing to turn by the display's rotation. Nintendo's come through Android with other axes and three times
         * the speed (SDL found it so by trying).
         */
        fun turnOf(vendorId: Int, x: Float, y: Float, z: Float): Pair<Float, Float> =
            if (vendorId == NINTENDO) -z / 3f to -y / 3f else -y to x
    }

    var mode = ControlsEngine.GYRO_OFF
    var sens = 100
    /** Up and down, in percent of [sens]: many games turn the view more slowly that way. */
    var sensY = 100
    var invertX = false
    var invertY = false

    private var buttons = 0
    private var lx = 0f
    private var ly = 0f
    private var rx = 0f
    private var ry = 0f
    private var lt = 0f
    private var rt = 0f
    private var gx = 0f
    private var gy = 0f

    private fun active(): Boolean =
        plays() && (mode == ControlsEngine.GYRO_ALWAYS || mode == ControlsEngine.GYRO_MARKED && lt >= AIM_TRIGGER)

    override fun state(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) {
        this.buttons = buttons
        this.lx = lx
        this.ly = ly
        this.rx = rx
        this.ry = ry
        this.lt = lt
        this.rt = rt
        if (!active()) {
            gx = 0f
            gy = 0f
        }
        send()
    }

    /** The controller turns: to the right and with its far side up, in rad/s. Zeros when nobody listens any more. */
    fun turn(yawRight: Float, pitchUp: Float) {
        fun part(v: Float, invert: Boolean, speed: Float): Float {
            if (abs(v) < ControlsEngine.GYRO_NOISE) return 0f
            return (v * (if (invert) -1f else 1f) * speed / ControlsEngine.GYRO_FULL_RATE).coerceIn(-1f, 1f)
        }
        val on = active()
        val x = if (on) part(yawRight, invertX, sens / 100f) else 0f
        val y = if (on) part(pitchUp, invertY, sens / 100f * sensY / 100f) else 0f
        if (x == gx && y == gy) return
        gx = x
        gy = y
        send()
    }

    private fun send() = out.state(buttons, lx, ly, (rx + gx).coerceIn(-1f, 1f), (ry + gy).coerceIn(-1f, 1f), lt, rt)
}
