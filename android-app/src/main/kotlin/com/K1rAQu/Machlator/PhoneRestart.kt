package com.K1rAQu.Machlator

import android.app.ActivityManager
import android.content.Context
import android.provider.Settings
import java.io.File

/**
 * A phone that restarts by itself while a game runs (a fault in its own graphics or video driver) leaves no crash report, and
 * the end of the log is lost with it (issue 178). The next start notices it and has its log kept line by line.
 */
object PhoneRestart {
    private const val FILE = "game_run"

    /** Called in the game's process before the game starts. */
    fun check(ctx: Context) {
        runCatching {
            val file = File(ctx.filesDir, FILE)
            val boot = Settings.Global.getInt(ctx.contentResolver, Settings.Global.BOOT_COUNT, 0)
            val at = RunRecord.cutByRestart(runCatching { file.readText() }.getOrNull(), boot, lastEnd(ctx))
            file.writeText(RunRecord.text(boot, System.currentTimeMillis()))
            if (at == null) return
            val day = java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", java.util.Locale.US).format(java.util.Date(at))
            MachlatorJni.nativePhoneRestarted("The phone restarted during the last game, which was started at $day")
        }
    }

    private fun lastEnd(ctx: Context): Long {
        val exits = runCatching {
            (ctx.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager)
                .getHistoricalProcessExitReasons(ctx.packageName, 0, 16)
                .filter { it.processName.endsWith(":game") && it.pid != android.os.Process.myPid() }.maxOfOrNull { it.timestamp }
        }.getOrNull() ?: 0L
        return maxOf(exits, GameClosing.lastAt(ctx))
    }
}
