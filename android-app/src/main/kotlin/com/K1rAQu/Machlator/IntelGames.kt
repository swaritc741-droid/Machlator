package com.K1rAQu.Machlator

import android.app.Activity
import android.app.Service
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.os.Binder
import android.os.IBinder
import android.os.Parcel
import android.os.Process
import android.view.View
import android.widget.LinearLayout
import java.io.File
import java.io.IOException
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import kotlin.math.exp
import kotlin.math.ln
import kotlin.math.roundToInt

/**
 * Games built only for Intel Macs. The runtime translates their code (runtime/x86, libocerz.so); nothing of that is in a
 * process with a game for Apple silicon. One switch, on by default since 0.6.62: without it the launcher says of such a
 * game that it needs an arm64 build. What the switch changes is decided by [MachO.Info.runs] and [StoreListing.state].
 */
object IntelGames {
    private const val KEY = "intel_games"
    private const val KEY_SPEED = "intel_speed"

    private fun prefs(ctx: Context) = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)

    /** Before anything of the process asks ([MachlatorApp]). */
    fun load(ctx: Context) {
        MachO.intelRuns = prefs(ctx).getBoolean(KEY, true)
    }

    fun set(ctx: Context, on: Boolean) {
        MachO.intelRuns = on
        prefs(ctx).edit().putBoolean(KEY, on).apply()
    }

    /**
     * The folder with the libraries that were a part of macOS for Intel programs (GNU's C++ library), out of the APK. The
     * files of another build of the app are not reused.
     */
    fun libraries(ctx: Context): String {
        val all = File(ctx.filesDir, "x86")
        val build = runCatching { ctx.packageManager.getPackageInfo(ctx.packageName, 0).lastUpdateTime }.getOrDefault(0L)
        val dir = File(all, build.toString())
        for (name in ctx.assets.list("x86").orEmpty()) {
            val file = File(dir, name)
            if (file.exists()) continue
            all.listFiles()?.filter { it != dir }?.forEach { it.deleteRecursively() }
            dir.mkdirs()
            val part = File(dir, "$name.part")
            ctx.assets.open("x86/$name").use { from -> part.outputStream().use { from.copyTo(it) } }
            if (!part.renameTo(file)) {
                part.delete()
                throw IOException("cannot rename ${part.name}")
            }
        }
        return dir.path
    }

    /** The last result of [measure], as it is kept: "" for none. */
    fun lastSpeed(ctx: Context): String = prefs(ctx).getString(KEY_SPEED, "").orEmpty()

    /** One task of the speed test: how fast the translated code is against the phone's own, 1 = as fast. */
    class Speed(val name: String, val ordered: Double, val loose: Double)

    fun parse(kept: String): List<Speed> = kept.lines().mapNotNull { l ->
        val p = l.split('\t')
        if (p.size == 3) Speed(p[0], p[1].toDoubleOrNull() ?: return@mapNotNull null, p[2].toDoubleOrNull() ?: return@mapNotNull null) else null
    }

    fun average(of: List<Double>): Double = if (of.isEmpty()) 0.0 else exp(of.sumOf { ln(it.coerceAtLeast(1e-6)) } / of.size)

    /**
     * Runs the test twice, with loads and stores in order (as games run) and without, each time in a new process, and
     * keeps the result. Takes some twenty seconds; not on the UI thread. An error is thrown with what went wrong.
     */
    fun measure(ctx: Context): String {
        val program = File(ctx.filesDir, "speed/speed_intel")
        program.parentFile?.mkdirs()
        ctx.assets.open("speed/speed_intel").use { from -> program.outputStream().use { from.copyTo(it) } }
        val runs = listOf(0, 1).map { order -> rows(once(ctx, program.absolutePath, order)) }
        val kept = runs[0].keys.filter { it in runs[1] }.joinToString("\n") { "$it\t${runs[0][it]}\t${runs[1][it]}" }
        if (kept.isEmpty()) error("no result")
        prefs(ctx).edit().putString(KEY_SPEED, kept).apply()
        return kept
    }

    /** What speed_test.hpp answers: name, own nanoseconds, translated ones, whether both came to the same. */
    private fun rows(text: String): Map<String, Double> {
        StoreLog.i("MLR_X86", "speed test:\n$text")
        val out = LinkedHashMap<String, Double>()
        for (l in text.lines()) {
            val p = l.split('\t')
            if (p.size != 4) continue
            val own = p[1].toDoubleOrNull() ?: continue
            val translated = p[2].toDoubleOrNull() ?: continue
            if (p[3] != "1") error("${p[0]}: another result than the phone's own code")
            if (own > 0 && translated > 0) out[p[0]] = own / translated
        }
        if (out.isEmpty()) error(text.trim().ifEmpty { "no answer" })
        return out
    }

    private fun once(ctx: Context, program: String, order: Int): String {
        val app = ctx.applicationContext
        val bound = CountDownLatch(1)
        val gone = CountDownLatch(1)
        var binder: IBinder? = null
        val link = object : ServiceConnection {
            override fun onServiceConnected(name: ComponentName, service: IBinder) {
                binder = service
                bound.countDown()
            }

            override fun onServiceDisconnected(name: ComponentName) = Unit
        }
        if (!app.bindService(Intent(app, SpeedTestService::class.java), link, Context.BIND_AUTO_CREATE or Context.BIND_IMPORTANT)) error("the service did not start")
        val data = Parcel.obtain()
        val reply = Parcel.obtain()
        try {
            if (!bound.await(15, TimeUnit.SECONDS)) error("the service did not start")
            val to = binder ?: error("the service did not start")
            to.linkToDeath({ gone.countDown() }, 0)
            data.writeString(program)
            data.writeInt(order)
            to.transact(SpeedTestService.RUN, data, reply, 0)
            reply.readException()
            return reply.readString().orEmpty()
        } finally {
            data.recycle()
            reply.recycle()
            app.unbindService(link)
            if (binder != null) gone.await(5, TimeUnit.SECONDS)  // the next run needs a process of its own
        }
    }
}

/** The speed test in a process of its own (":speed"): the translator is started once in a process and stays as it was started. */
class SpeedTestService : Service() {
    private val binder = object : Binder() {
        override fun onTransact(code: Int, data: Parcel, reply: Parcel?, flags: Int): Boolean {
            if (code != RUN) return super.onTransact(code, data, reply, flags)
            val answer = MachlatorJni.nativeSpeedTest(data.readString().orEmpty(), data.readInt())
            reply?.writeNoException()
            reply?.writeString(answer)
            return true
        }
    }

    override fun onBind(intent: Intent?): IBinder = binder

    override fun onDestroy() {
        super.onDestroy()
        Process.killProcess(Process.myPid())
    }

    companion object {
        const val RUN = IBinder.FIRST_CALL_TRANSACTION
    }
}

/** Settings, games for Intel Macs: the switch, and how fast translated code is on this phone. */
class IntelPage(private val activity: Activity, private val ui: UiKit, /** The switch was turned. */ private val onSwitch: () -> Unit) {
    fun summary(): String = str(if (MachO.intelRuns) R.string.on else R.string.off_2)

    fun fill(col: LinearLayout) {
        col.addView(ui.rows(ui.toggle(str(R.string.intel_switch), str(R.string.intel_switch_note), MachO.intelRuns) {
            IntelGames.set(activity, it)
            onSwitch()
        }.first), ui.panelLp())
        col.addView(ui.section(str(R.string.intel_speed)))
        val box = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        col.addView(box, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        showSpeed(box, "")
    }

    private fun showSpeed(box: LinearLayout, remark: String) {
        box.removeAllViews()
        val rows = arrayListOf<View>(if (running) ui.action(str(R.string.intel_speed_measure), str(R.string.intel_speed_running), onClick = null)
            else ui.action(str(R.string.intel_speed_measure), remark.ifEmpty { str(R.string.intel_speed_note) }, str(R.string.intel_speed_start)) { measure(box) })
        val last = IntelGames.parse(IntelGames.lastSpeed(activity))
        fun line(name: String, a: Double, b: Double) = ui.stat(name, "${(a * 100).roundToInt()} %  ·  ${(b * 100).roundToInt()} %", Ui.TEXT)
        if (last.isNotEmpty() && !running) {
            rows += line(str(R.string.intel_speed_average), IntelGames.average(last.map { it.ordered }), IntelGames.average(last.map { it.loose }))
            for (s in last) rows += line(label(s.name), s.ordered, s.loose)
        }
        box.addView(ui.rows(*rows.toTypedArray()), ui.panelLp())
        if (last.isNotEmpty() && !running) box.addView(ui.note(str(R.string.intel_speed_legend)))
    }

    private fun measure(box: LinearLayout) {
        if (running) return
        running = true
        showSpeed(box, "")
        val app = activity.applicationContext
        Thread({
            val failed = runCatching { IntelGames.measure(app) }.exceptionOrNull()
            if (failed != null) StoreLog.i("MLR_X86", "the speed test ended early: $failed")
            running = false
            activity.runOnUiThread {
                if (!activity.isDestroyed) showSpeed(box, failed?.let { str(R.string.intel_speed_failed, it.message ?: it.toString()) }.orEmpty())
            }
        }, "mlr-speed-test").start()
    }

    /** The tasks as speed_tests.inl names them. */
    private fun label(name: String): String = when (name) {
        "whole numbers" -> str(R.string.intel_task_numbers)
        "sorting" -> str(R.string.intel_task_sorting)
        "objects" -> str(R.string.intel_task_objects)
        "floating point" -> str(R.string.intel_task_float)
        "vectors" -> str(R.string.intel_task_vectors)
        "double precision" -> str(R.string.intel_task_double)
        "unpacking" -> str(R.string.intel_task_unpacking)
        "calls" -> str(R.string.intel_task_calls)
        "locks" -> str(R.string.intel_task_locks)
        "many small functions" -> str(R.string.intel_task_small)
        "system functions" -> str(R.string.intel_task_system)
        "calls back" -> str(R.string.intel_task_back)
        else -> name
    }

    private companion object {
        @Volatile
        var running = false
    }
}
