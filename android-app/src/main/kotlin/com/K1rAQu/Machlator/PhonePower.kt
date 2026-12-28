package com.K1rAQu.Machlator

import android.content.Context
import android.content.Intent
import android.os.BatteryManager
import java.io.File
import java.util.Locale

/** What the HUD's watts are made of: reads the battery (and the charger, where the phone lets an app) for [PowerMeter]. Off the UI thread. */
class PhonePower(private val ctx: Context) {
    companion object {
        /** The player's word on the batteries: one for the phone, not a game's. Read from disk: the launcher and the game are two processes. */
        private fun batteriesFile(ctx: Context) = File(ctx.filesDir, "hud_batteries.txt")
        fun batteries(ctx: Context): Int =
            runCatching { batteriesFile(ctx).readText().trim().toInt() }.getOrDefault(PowerMeter.AUTO).takeIf { it in 0..2 } ?: PowerMeter.AUTO
        fun setBatteries(ctx: Context, n: Int) {
            runCatching { batteriesFile(ctx).writeText("$n") }
        }

        val BATTERIES get() = listOf(str(R.string.auto), str(R.string.hud_batteries_one), str(R.string.hud_batteries_two))
        private const val SUPPLIES = "/sys/class/power_supply"
    }

    private val manager = ctx.getSystemService(Context.BATTERY_SERVICE) as BatteryManager
    private val habitsFile = File(ctx.filesDir, "hud_power.txt")
    private val meter = PowerMeter(BatteryHabits.read(runCatching { habitsFile.readText() }.getOrNull()))
    private var savedHabits = meter.habits

    /** The capacity in the maker's own table. Not a public call; without it the batteries are counted as the player says. */
    private val capacity: Double by lazy {
        runCatching {
            val c = Class.forName("com.android.internal.os.PowerProfile")
            c.getMethod("getBatteryCapacity").invoke(c.getConstructor(Context::class.java).newInstance(ctx)) as Double
        }.getOrDefault(0.0)
    }

    private class Supply(val dir: File, val online: File, val volts: File, val amps: File?, val watts: File?)

    private fun number(f: File): Long? = runCatching { f.readText().trim().toLong() }.getOrNull()

    /** The chargers' sides this phone lets an app read: looked for once, most phones refuse. */
    private val chargers: List<Supply> by lazy {
        val names = File(SUPPLIES).list()?.toList() ?: listOf("usb", "dc", "wireless", "ac", "main-charger")
        names.map { File(SUPPLIES, it) }.mapNotNull { d ->
            val type = runCatching { File(d, "type").readText().trim() }.getOrDefault("")
            if (type.equals("Battery", true) || type.equals("BMS", true) || number(File(d, "online")) == null) return@mapNotNull null
            val amps = listOf("input_current_now", "current_now").map { File(d, it) }.firstOrNull { number(it) != null }
            val watts = File(d, "power_now").takeIf { number(it) != null }
            if (watts == null && (amps == null || number(File(d, "voltage_now")) == null)) null
            else Supply(d, File(d, "online"), File(d, "voltage_now"), amps, watts)
        }
    }

    /** One charger feeds the phone; the same input can stand under two names, so they are not added up. */
    private fun input(): Double? = chargers.filter { number(it.online) == 1L }.mapNotNull { s ->
        s.watts?.let { number(it) }?.takeIf { it > 0 }?.let { it / 1e6 } ?: run {
            val a = s.amps?.let { number(it) }?.let { kotlin.math.abs(it) } ?: return@run null
            val v = number(s.volts)?.takeIf { it > 0 } ?: return@run null
            PowerMeter.volts(v) * (if (a >= 30_000) a / 1e6 else a / 1e3)
        }
    }.filter { it in 0.5..300.0 }.maxOrNull()

    private fun current(plugged: Boolean): Long? {
        val v = manager.getLongProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)
        // "Not supported" is the smallest number, of a long or of an int; a nought on the battery is no reading either.
        if (v > Int.MIN_VALUE.toLong() && v < Int.MAX_VALUE.toLong() && (v != 0L || plugged)) return v
        return listOf("battery", "bms").firstNotNullOfOrNull { number(File(SUPPLIES, "$it/current_now")) }
    }

    private var lastKind: PowerKind? = null
    private var told = 0

    /** [battery]: what ACTION_BATTERY_CHANGED said last. */
    fun look(battery: Intent?): PowerShown? {
        if (battery == null) return null
        val plugged = battery.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) != 0
        val scale = battery.getIntExtra(BatteryManager.EXTRA_SCALE, 100).coerceAtLeast(1)
        val level = battery.getIntExtra(BatteryManager.EXTRA_LEVEL, -1).let { if (it < 0) -1 else it * 100 / scale }
        val volts = battery.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0).toLong().takeIf { it > 0 }
            ?: listOf("battery", "bms").firstNotNullOfOrNull { number(File(SUPPLIES, "$it/voltage_now")) } ?: 0L
        val b = BatteryLook(plugged, when (battery.getIntExtra(BatteryManager.EXTRA_STATUS, -1)) {
            BatteryManager.BATTERY_STATUS_CHARGING -> BatteryState.CHARGING
            BatteryManager.BATTERY_STATUS_DISCHARGING -> BatteryState.DISCHARGING
            BatteryManager.BATTERY_STATUS_NOT_CHARGING -> BatteryState.NOT_CHARGING
            BatteryManager.BATTERY_STATUS_FULL -> BatteryState.FULL
            else -> BatteryState.UNKNOWN
        }, level, current(plugged), volts, manager.getLongProperty(BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER).coerceAtLeast(0), capacity,
            if (plugged) input() else null)
        meter.batteries = batteries(ctx)
        val shown = meter.look(b)
        if (meter.habits != savedHabits) {
            savedHabits = meter.habits
            runCatching { habitsFile.writeText(savedHabits.write()) }
        }
        // What it was made of, once for each kind of figure: enough to see from a log why the watts of a phone are wrong.
        if (told < 12 && (told == 0 || (shown != null && shown.kind != lastKind))) {
            told++
            MachlatorJni.nativeLogLine("HUD watts: " + (shown?.let { "%s %.2f W".format(Locale.US, it.kind, it.watts) } ?: "nothing yet") +
                " (current ${b.current ?: "not given"}, voltage ${b.voltage}, ${b.state}, plugged $plugged, $level %, charge ${b.charge}, " +
                "capacity ${"%.0f".format(Locale.US, b.capacity)} mAh, charger ${b.input?.let { "%.1f W".format(Locale.US, it) } ?: "not readable"}, " +
                "batteries ${if (meter.batteries == PowerMeter.AUTO) "auto" else "${meter.batteries}"} -> ${meter.cells(PowerMeter.volts(b.voltage))}, ${meter.habits.write()})")
        }
        if (shown != null) lastKind = shown.kind
        return shown
    }
}

/** The watts as the HUD writes them: a plain figure is the phone's consumption, one with a sign is the battery's. */
fun PowerShown.text(): String = when (kind) {
    PowerKind.USE -> str(R.string.hud_watts, PowerMeter.figure(watts))
    PowerKind.CHARGING -> "+" + str(R.string.hud_watts, PowerMeter.figure(watts))
    PowerKind.HELPING -> "\u2212" + str(R.string.hud_watts, PowerMeter.figure(watts))
    PowerKind.BYPASS -> str(R.string.hud_bypass)
    PowerKind.MAINS -> str(R.string.hud_from_the_charger)
}
