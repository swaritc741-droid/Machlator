package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.os.Handler
import android.os.Looper
import android.widget.Toast
import java.io.File

/**
 * A game on its way out. The game's process says so here when the player quits (GameActivity.quitGame): it then has
 * up to twelve seconds to save and end, and the launcher is in front for most of them. Up to 0.3.49 a start asked for
 * in those seconds was refused with "a game is already running or still closing, try again in a few seconds", as often
 * as the button was pressed (user, 2026-12-13). With the mark the launcher knows the process alive is one that is
 * ending, waits for it under a window of its own and then goes on with what was asked.
 *
 * The mark is a file in the app's own storage (both processes see it) holding the time it was made.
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
    fun recent(ctx: Context): Boolean {
        val at = runCatching { file(ctx).readText().trim().toLong() }.getOrNull() ?: return false
        return System.currentTimeMillis() - at in 0..WINDOW_MS
    }

    /** The launcher's UI thread only: one wait at a time, however often a button is pressed. */
    private var waiting = false

    /**
     * True when a game's process is alive. One that is closing is waited for under a window ("Closing the previous
     * game") and [then] runs when it is gone; any other gets the word that a game is running. False: nothing runs,
     * the caller goes on by itself.
     */
    fun holdsUp(activity: Activity, ui: UiKit, then: () -> Unit): Boolean {
        if (!GameRemoval.gameRunning(activity)) return false
        if (waiting) return true
        if (!recent(activity)) {
            Toast.makeText(activity, str(R.string.a_game_is_already_running_return), Toast.LENGTH_LONG).show()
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
                if (android.os.SystemClock.elapsedRealtime() > until && !recent(activity)) {
                    over = true
                    waiting = false
                    runCatching { dialog.dismiss() }
                    Toast.makeText(activity, str(R.string.the_game_is_still_running_return), Toast.LENGTH_LONG).show()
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
