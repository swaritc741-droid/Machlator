package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.view.View
import android.widget.LinearLayout
import java.io.File

/** The logs of a game's page ([LogPanel]), and under them the row that deletes this game's logs. */
class GameLogs(private val activity: Activity, private val ui: UiKit, private val game: GameEntry) {
    companion object {
        const val REQ_EXPORT_LOG = 1003
    }

    internal val panel = LogPanel(activity, ui, ::all, str(R.string.the_tail_of_the_log_appears), "Machlator log") { f ->
        activity.startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "text/plain"
            putExtra(Intent.EXTRA_TITLE, f.name)
        }, REQ_EXPORT_LOG)
    }

    /** The log that is shown and shared; a start sets its own. */
    var selected: File?
        get() = panel.selected
        set(f) { panel.selected = f }

    fun dir(): File = LogStorage.getLogsDir(activity)

    /** The newest first; the last start's log too when it went to another folder (no access to the game's then). */
    private fun all(): List<File> {
        val here = dir().listFiles { f -> f.isFile && f.name.endsWith(".log") && !StoreLog.isLogName(f.name) }?.toList().orEmpty()
        val last = LogStorage.gamePrefs(activity).getString(LogStorage.KEY_LAST_LOG, null)?.let { File(it) }
            ?.takeIf { l -> l.isFile && here.none { it.path == l.path } }
        return (here + listOfNotNull(last)).sortedByDescending { it.lastModified() }
    }

    fun view(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(0, ui.px(4), 0, ui.px(4))
        addView(panel.view())
        // This game's logs and shader dumps (LogCleanup); every game's: the launcher's settings.
        addView(LogPanel.cleanup(activity, ui, game, some = all().isNotEmpty()) { panel.load(latest = true) })
    }

    /** Shows the newest log ([latest]) or keeps the one picked. Nothing while the logs were never opened. */
    fun load(latest: Boolean) = panel.load(latest)

    /** The screen hands its picker results over; true when the request was ours. */
    fun onResult(requestCode: Int, uri: Uri): Boolean {
        if (requestCode != REQ_EXPORT_LOG) return false
        panel.exportTo(uri)
        return true
    }
}
