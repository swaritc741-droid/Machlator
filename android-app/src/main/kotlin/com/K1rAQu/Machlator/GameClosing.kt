package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.os.Handler
import android.os.Looper
import java.io.File

/**
 * A game on its way out. The game's process says so here when the player quits (GameActivity.quitGame): it then has
 * up to twelve seconds to save and end, and the launcher is in front for most of them. Up to 0.3.49 a start asked for
 * in those seconds was refused with "a game is already running or still closing, try again in a few seconds", as often
 * as the button was pressed (user, 2026-12-13). With the mark the launcher knows the process alive is one that is
 * ending, waits for it under a window of its own and then goes on with what was asked.
 *
 * The mark is a file in the app's own storage (both processes see it) holding the time it was made. A game that ends by
 * itself or falls leaves none; the kernel then says whether its process is on the way out ([leaving]): one of 5 GB is
 * taken down for seconds. A process that neither ends nor shows a game (up to 0.5.96 nothing could be started until the
 * app was stopped in the phone's settings, user, 2026-12-24) can be closed from here.
 */
object GameClosing {
    private const val FILE = "game_closing"
    /** quitGame's own limit (the game's time to save and the timer behind it) and a little more. */
    private const val WINDOW_MS = 16_000L
    private const val POLL_MS = 200L

    private fun file(ctx: Context) = File(ctx.filesDir, FILE)

    /** Called in the game's process as its way out begins. */
    fun mark(ctx: Context) {
        runCatching { file(ctx).writeText(System.currentTimeMillis().toString()) }
    }

    /** A game said less than [WINDOW_MS] ago that it is closing. */
    fun recent(ctx: Context): Boolean = System.currentTimeMillis() - lastAt(ctx) in 0..WINDOW_MS

    /** When a game last said that it is closing, 0 for never. */
    fun lastAt(ctx: Context): Long = runCatching { file(ctx).readText().trim().toLong() }.getOrNull() ?: 0L

    /** The game's process, 0 when there is none. */
    private fun pid(ctx: Context): Int = runCatching {
        (ctx.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager).runningAppProcesses.orEmpty()
            .firstOrNull { it.processName.endsWith(":game") }?.pid
    }.getOrNull() ?: 0

    /** The process [pid] has been told to die or is being taken down by the kernel: it only has to be waited for. */
    private fun leaving(pid: Int): Boolean {
        val stat = runCatching { File("/proc/$pid/stat").readText() }.getOrNull() ?: return !File("/proc/$pid").exists()
        val status = runCatching { File("/proc/$pid/status").readText() }.getOrDefault("")
        return ProcessEnd.leaving(stat, status)
    }

    private const val CLOSED = "game_closed"

    /** The game of process [pid] was closed by the player from the launcher: its screen, made again by Android, ends. */
    fun closedByPlayer(ctx: Context, pid: Int): Boolean =
        runCatching { File(ctx.filesDir, CLOSED).readText().trim().toInt() }.getOrNull() == pid

    /** Called as a game's process begins: a record of its own number is of an earlier process that had it. */
    fun forgetClosed(ctx: Context) {
        if (closedByPlayer(ctx, android.os.Process.myPid())) runCatching { File(ctx.filesDir, CLOSED).delete() }
    }

    /** Over the launcher: a game's process is there and nothing says that it is ending. "Close it" ends it at once. */
    private fun askToClose(activity: Activity, ui: UiKit, text: Int, then: () -> Unit) {
        val box = ui.panel()
        box.addView(ui.header("", str(R.string.a_game_is_still_open)))
        box.addView(ui.body(str(text), Ui.MUTED, 13.5f))
        box.addView(ui.body(str(R.string.closing_it_here_loses), Ui.MUTED, 13.5f))
        lateinit var dialog: android.app.Dialog
        box.addView(ui.primary(str(R.string.close_the_game), Ui.DANGER) {
            dialog.dismiss()
            val pid = pid(activity)
            if (pid != 0) {
                runCatching { File(activity.filesDir, CLOSED).writeText(pid.toString()) }
                mark(activity)
                android.os.Process.killProcess(pid)  // of the same app: allowed
            }
            if (!holdsUp(activity, ui, then)) then()
        }, ui.full(android.view.View(activity), 16))
        box.addView(ui.ghost(str(R.string.cancel), Ui.MUTED) { dialog.dismiss() }, ui.full(android.view.View(activity), 8))
        dialog = ui.dialog(activity, box)
        dialog.show()
    }

    /** The launcher's UI thread only: one wait at a time, however often a button is pressed. */
    private var waiting = false

    /**
     * True when a game's process is alive. One that is closing is waited for under a window ("Closing the previous
     * game") and [then] runs when it is gone; for any other the player is asked whether to close it. False: nothing
     * runs, the caller goes on by itself.
     */
    fun holdsUp(activity: Activity, ui: UiKit, then: () -> Unit): Boolean {
        if (!GameRemoval.gameRunning(activity)) return false
        if (waiting) return true
        if (!recent(activity) && !leaving(pid(activity))) {
            askToClose(activity, ui, R.string.a_game_is_already_running_return, then)
            return true
        }
        waiting = true
        val handler = Handler(Looper.getMainLooper())
        var over = false
        val dialog = ui.busyDialog(activity, str(R.string.closing_the_previous_game),
            str(R.string.it_is_saving_on_its_way)) { over = true; waiting = false }
        dialog.setOnDismissListener { over = true; waiting = false }
        val until = android.os.SystemClock.elapsedRealtime() + WINDOW_MS
        val poll = object : Runnable {
            override fun run() {
                if (over) return
                if (activity.isFinishing || activity.isDestroyed) { over = true; waiting = false; return }
                if (!GameRemoval.gameRunning(activity)) {
                    over = true
                    waiting = false
                    runCatching { dialog.dismiss() }
                    then()
                    return
                }
                // A game that uploads its saves on the way out says every few seconds that it is still at it.
                if (android.os.SystemClock.elapsedRealtime() > until && !recent(activity) && !leaving(pid(activity))) {
                    over = true
                    waiting = false
                    runCatching { dialog.dismiss() }
                    askToClose(activity, ui, R.string.the_game_is_still_running_return, then)
                    return
                }
                handler.postDelayed(this, POLL_MS)
            }
        }
        dialog.show()
        handler.postDelayed(poll, POLL_MS)
        return true
    }
}
