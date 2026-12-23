package com.K1rAQu.Machlator

import java.util.Locale
import kotlin.math.abs

/** What Android says of charging (BatteryManager.BATTERY_STATUS_*). */
enum class BatteryState { CHARGING, DISCHARGING, NOT_CHARGING, FULL, UNKNOWN }

/** One look at the battery, as the phone gives it: units and signs are the phone's own. No Android here (tests/test_overlay). */
class BatteryLook(
    val plugged: Boolean,
    val state: BatteryState,
    /** Percent; -1 = not known. */
    val level: Int,
    /** The battery's current (µA by the rules, mA on some phones; the sign differs too); null = the phone does not give it. */
    val current: Long?,
    /** The battery's voltage (mV by the rules); 0 = the phone does not give it. */
    val voltage: Long,
    /** What the gauge says is left in the battery (µAh by the rules); 0 = not given. */
    val charge: Long = 0,
    /** The battery's capacity by the maker's own table, mAh; 0 = not known. */
    val capacity: Double = 0.0,
    /** Watts the phone takes from the charger, where it lets an app read them; null on most phones. */
    val input: Double? = null,
)

enum class PowerKind {
    /** The phone's whole consumption. */
    USE,
    /** On the charger: this goes into the battery. What the phone itself uses on top of it, the phone does not say. */
    CHARGING,
    /** On the charger, which is not enough: the battery gives this much as well. */
    HELPING,
    /** On the charger with the battery at rest, though it is not full: bypass charging, or charging held back. */
    BYPASS,
    /** On the charger, the battery full. */
    MAINS,
}

data class PowerShown(val kind: PowerKind, /** Never negative; 0 for [PowerKind.BYPASS] and [PowerKind.MAINS]. */ val watts: Double)

/**
 * What was found out about how this phone reports its battery; kept from one run to the next, since it can be told only
 * while the phone runs on the battery.
 */
data class BatteryHabits(
    /** The current comes in µA (true) or mA (false); null = not known yet. */
    val microAmps: Boolean? = null,
    /** The sign of the current while the battery is being used: -1 by the rules, 1 on some phones, 0 = not known yet. */
    val outSign: Int = 0,
    /** The sign does change with the direction (some phones give no sign at all). */
    val signed: Boolean = false,
) {
    fun write(): String = "unit=${when (microAmps) { true -> "uA"; false -> "mA"; null -> "?" }} out=$outSign signed=$signed"

    companion object {
        fun read(text: String?): BatteryHabits {
            val v = text.orEmpty().trim().split(' ').mapNotNull { p -> p.split('=').takeIf { it.size == 2 }?.let { it[0] to it[1] } }.toMap()
            return BatteryHabits(when (v["unit"]) { "uA" -> true; "mA" -> false; else -> null },
                v["out"]?.toIntOrNull()?.takeIf { it in -1..1 } ?: 0, v["signed"] == "true")
        }
    }
}

/**
 * Watts out of what the phone says of its battery (user, 2026-12-22: also right with two batteries, with bypass charging
 * and on a charger).
 *
 * On the battery, current times voltage is the whole phone. On a charger the same product is only what goes into or out of
 * the battery, so it is called that ([PowerKind]) and not consumption, unless the phone also gives the charger's side.
 *
 * Phones differ in the unit (µA or mA) and in the sign of the current; both show while the phone runs on the battery and
 * are kept ([habits]). With two batteries, or a battery of two cells, many phones report one of them: half the charge and
 * half the power. The gauge's charge against the maker's capacity tells that ([cells]); [batteries] is the player's word.
 */
class PowerMeter(var habits: BatteryHabits = BatteryHabits()) {
    companion object {
        /** [batteries]: found out by itself. */
        const val AUTO = 0

        private const val WINDOW = 3
        /** Of µA: no phone in a game uses this little; of mA: none this much. */
        private const val UNIT_LIMIT = 30_000L
        /** A battery at rest still shows some current, A. */
        private const val REST_AMPS = 0.1
        /** More than this in a single look, and it is not at rest, whatever the mean says. */
        private const val REST_SWING_AMPS = 0.3
        private const val USUAL_VOLTS = 3.85
        /** Above this the voltage is that of two cells in a row, and the product is whole. */
        private const val ONE_CELL_VOLTS = 5.5
        private const val MOST_USE = 60.0
        private const val MOST_CHARGE = 300.0

        fun volts(raw: Long): Double {
            val v = abs(raw).toDouble()
            return when {
                v >= 1e6 && v <= 3e7 -> v / 1e6
                v >= 1000 && v <= 30_000 -> v / 1000
                v >= 2 && v <= 30 -> v
                else -> USUAL_VOLTS
            }
        }

        /** 2 when the gauge knows of about half of what the maker says is in the phone, 1 when of all; 0 = cannot be told. */
        fun cellsByCharge(level: Int, charge: Long, capacity: Double): Int {
            if (level < 20 || charge <= 0 || capacity !in 1000.0..40_000.0) return 0
            val left = if (charge >= UNIT_LIMIT) charge / 1000.0 else charge.toDouble()
            val whole = left * 100 / level
            // Less than a quarter or more than one and a half of it: the figures are of something else.
            return when (capacity / whole) {
                in 1.7..2.5 -> 2
                in 0.65..1.7 -> 1
                else -> 0
            }
        }

        /** "6.4", "18": tenths only where they say something. */
        fun figure(watts: Double): String = if (watts >= 99.95) "%.0f".format(Locale.US, watts) else "%.1f".format(Locale.US, watts)
    }

    /** The player's word: 1, 2 or [AUTO]. */
    var batteries = AUTO

    /** How many of the gauge's batteries the phone has, as found; 0 = not told yet, counted as one. */
    var cellsFound = 0
        private set

    private var plugged: Boolean? = null
    /** Watts into the battery (negative: out of it), and the charger's watts, of the last looks. */
    private val into = ArrayDeque<Double>()
    private val amps = ArrayDeque<Double>()
    private val inputs = ArrayDeque<Double>()
    /** Looks in a row on the battery with the same sign / with a current that can only be mA. */
    private var sameSign = 0
    private var lastSign = 0
    private var small = 0

    fun cells(volts: Double): Int = when {
        volts > ONE_CELL_VOLTS -> 1
        batteries != AUTO -> batteries
        else -> cellsFound.coerceAtLeast(1)
    }

    /** What the HUD is to say after this look; null = nothing yet, or the phone does not give enough. */
    fun look(b: BatteryLook): PowerShown? {
        val before = plugged
        plugged = b.plugged
        if (before != null && before != b.plugged) {
            into.clear(); amps.clear(); inputs.clear()
            sameSign = 0; lastSign = 0; small = 0
            return null  // the gauge still has the current of before
        }
        val raw = b.current ?: return null
        if (cellsFound == 0) cellsFound = cellsByCharge(b.level, b.charge, b.capacity)
        learn(b, raw)
        val a = ampsOf(b, raw) ?: return null
        val volts = volts(b.voltage)
        val signedAmps = if (goesIn(b, raw)) a else -a
        val n = cells(volts)
        keep(into, signedAmps * volts * n)
        keep(amps, signedAmps * n)
        if (b.plugged && b.input != null) keep(inputs, b.input) else inputs.clear()
        val watts = into.average()
        if (!b.plugged) return PowerShown(PowerKind.USE, -watts).takeIf { it.watts > 0.05 && it.watts <= MOST_USE }
        // The charger gives the phone its share and the battery the rest, or both feed the phone.
        if (inputs.isNotEmpty()) {
            val use = inputs.average() - watts
            if (use in 0.5..MOST_USE) return PowerShown(PowerKind.USE, use)
        }
        // A charger that is just enough: the battery takes and gives by turns, and the mean passes through nought. Called
        // bypass up to 0.5.60 (log of 2026-12-22: 1548 mA out, 910 mA in, 580 mA in).
        val rests = abs(amps.average()) < REST_AMPS && amps.all { abs(it) < REST_SWING_AMPS }
        return when {
            rests -> PowerShown(if (b.state == BatteryState.FULL || b.level >= 100) PowerKind.MAINS else PowerKind.BYPASS, 0.0)
            watts > 0 -> PowerShown(PowerKind.CHARGING, watts).takeIf { watts <= MOST_CHARGE }
            else -> PowerShown(PowerKind.HELPING, -watts).takeIf { -watts <= MOST_USE }
        }
    }

    private fun keep(list: ArrayDeque<Double>, v: Double) {
        list.addLast(v)
        while (list.size > WINDOW) list.removeFirst()
    }

    private fun learn(b: BatteryLook, raw: Long) {
        if (abs(raw) >= UNIT_LIMIT) {
            if (habits.microAmps != true) habits = habits.copy(microAmps = true)
        } else if (!b.plugged && habits.microAmps == null && abs(raw) >= 50) {
            // Right after the plug is pulled a gauge can still say next to nothing: three times in a row, then it is mA.
            if (++small >= 3) habits = habits.copy(microAmps = false)
        }
        if (raw == 0L) return
        val sign = if (raw < 0) -1 else 1
        if (b.plugged) {
            if (habits.outSign == 1 && sign == -1 && !habits.signed) habits = habits.copy(signed = true)
            return
        }
        sameSign = if (sign == lastSign) sameSign + 1 else 1
        lastSign = sign
        // No phone gives a minus that means nothing, so one with a minus here has signs.
        if (sameSign >= 3 && habits.outSign != sign) habits = habits.copy(outSign = sign, signed = sign == -1)
    }

    /** The size of the current, A; null while its unit cannot be told. */
    private fun ampsOf(b: BatteryLook, raw: Long): Double? {
        val v = abs(raw).toDouble()
        return when (habits.microAmps) {
            true -> v / 1e6
            false -> v / 1e3
            // On a charger a small number is a battery at rest in µA, or a real current in mA: Android's word decides.
            null -> if (!b.plugged) (if (v == 0.0) 0.0 else null)
                else if (b.state == BatteryState.CHARGING && v in 300.0..12_000.0) v / 1e3 else v / 1e6
        }
    }

    private fun goesIn(b: BatteryLook, raw: Long): Boolean = when {
        !b.plugged -> false
        habits.signed && habits.outSign != 0 -> (if (raw < 0) -1 else 1) != habits.outSign
        else -> b.state == BatteryState.CHARGING || b.state == BatteryState.FULL
    }
}
