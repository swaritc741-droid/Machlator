package com.K1rAQu.Machlator

import android.app.Activity
import android.app.ActivityManager
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import java.io.File

/**
 * The "Saves" panel of a game's screen (2026-12-08): export the game's saves to a .zip anywhere the system's file
 * picker reaches, import one back (the saves it replaces are backed up first, without a button to restore them:
 * 2026-12-08, only export and import stay on the panel). The archive format and every check are in
 * [SaveArchive]; this file is the Android side: the pickers, the threads, the dialogs.
 */
class SavesUi(
    private val activity: Activity,
    private val ui: UiKit,
    private val game: GameEntry,
) {
    companion object {
        const val REQ_EXPORT_SAVES = 1010
        const val REQ_IMPORT_SAVES = 1011

        /** Where the automatic backups taken before an import live (kept when the game's data is cleared). */
        fun backupDir(ctx: Context, id: String): File = File(GameLibrary.dataDir(ctx, id), "save_backups")

        /** True while the game process (":game") of this app runs. */
        fun gameRunning(ctx: Context): Boolean {
            val am = ctx.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
            return am.runningAppProcesses.orEmpty().any { it.processName == ctx.packageName + ":game" }
        }
    }

    private val home get() = GameLibrary.savesDir(activity, game.id)
    private val staging get() = File(GameLibrary.dataDir(activity, game.id), "saves_import")
    private lateinit var info: TextView
    private var importDialog: AlertDialog? = null

    private fun archiveInfo(): SaveArchive.Info {
        val app = runCatching { activity.packageManager.getPackageInfo(activity.packageName, 0).versionName }.getOrNull() ?: "?"
        return SaveArchive.Info(game.bundleId, game.name, game.version, app)
    }

    fun build(): LinearLayout {
        val panel = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            val d = activity.resources.displayMetrics.density
            setPadding(0, (8 * d).toInt(), 0, (14 * d).toInt())
        }
        info = ui.body(str(R.string.counting_3), Ui.TEXT, 15f)
        panel.addView(info)
        panel.addView(ui.row(
            ui.ghost(str(R.string.export_saves), Ui.ACCENT) { startExport() },
            ui.ghost(str(R.string.import_saves), Ui.ACCENT) { startImport() },
        ))
        panel.addView(ui.body(str(R.string.the_saves_and_the_game_s), Ui.MUTED, 13f))
        refresh()
        return panel
    }

    fun refresh() {
        if (!::info.isInitialized) return
        Thread({
            val items = SaveArchive.collect(home)
            val bytes = items.sumOf { it.size }
            activity.runOnUiThread {
                info.text = if (items.isEmpty()) str(R.string.no_saves_yet)
                else filesText(items.size) + countComma() + sizeText(bytes)
            }
        }, "mlr-saves-count").start()
    }

    private fun toast(text: String) = activity.runOnUiThread {
        Toast.makeText(activity.applicationContext, text, Toast.LENGTH_LONG).show()
    }

    private fun startExport() {
        if (SaveArchive.collect(home).isEmpty()) {
            toast(str(R.string.saves_none_to_export))
            return
        }
        activity.startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "application/zip"
            putExtra(Intent.EXTRA_TITLE, SaveArchive.defaultName(game.name))
        }, REQ_EXPORT_SAVES)
    }

    private fun startImport() {
        if (gameRunning(activity)) {
            toast(str(R.string.saves_close_game_first))
            return
        }
        activity.startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }, REQ_IMPORT_SAVES)
    }

    /** MainActivity hands its picker results over; true when the request was one of ours. */
    fun onResult(requestCode: Int, uri: Uri): Boolean {
        when (requestCode) {
            REQ_EXPORT_SAVES -> Thread({ export(uri) }, "mlr-saves-export").start()
            REQ_IMPORT_SAVES -> {
                val guard = SaveImportGuard.begin(game.id)
                if (guard == null) toast(str(R.string.saves_import_running))
                else Thread({ unpackThenAsk(uri, guard) }, "mlr-saves-import").start()
            }
            else -> return false
        }
        return true
    }

    private fun export(uri: Uri) {
        val r = runCatching {
            // "wt": a file chosen to be replaced is emptied first; "w" alone may leave the old archive's tail after
            // the new one, and the zip cannot be read then.
            (runCatching { activity.contentResolver.openOutputStream(uri, "wt") }.getOrNull() ?: activity.contentResolver.openOutputStream(uri))?.use { SaveArchive.export(home, it, archiveInfo()) }
                ?: error("no output stream")
        }
        r.onSuccess { m -> toast(str(R.string.saves_exported) + filesText(m.files.size)) }
        r.onFailure { e -> toast(str(R.string.saves_export_failed, e.message)) }
    }

    private fun dropStaged(guard: SaveImportGuard) {
        try {
            SaveArchive.deleteTree(staging)
        } finally {
            guard.release()
        }
    }

    private fun unpackThenAsk(uri: Uri, guard: SaveImportGuard) {
        val r = runCatching {
            activity.contentResolver.openInputStream(uri)?.use { SaveArchive.unpack(it, staging) } ?: error("cannot open the file")
        }
        val m = r.getOrElse { e ->
            dropStaged(guard)
            toast(str(R.string.saves_not_imported, e.message))
            return
        }
        activity.runOnUiThread {
            // The screen may be gone by now (a large archive takes a while): no window to ask in, nothing is imported.
            if (activity.isFinishing || activity.isDestroyed) {
                Thread({ dropStaged(guard) }, "mlr-saves-drop").start()
                return@runOnUiThread
            }
            val other = m.bundleId != game.bundleId
            val msg = StringBuilder()
            if (other) {
                msg.append(str(R.string.these_saves_are_from_another_game, m.gameTitle, m.bundleId))
            }
            msg.append(filesText(m.files.size) + str(R.string.archive_of_game_they_replace_this, m.created.replace('T', ' '), m.gameVersion))
            var applying = false
            val dialog = AlertDialog.Builder(activity)
                .setTitle(str(R.string.import_saves_2))
                .setMessage(msg.toString())
                .setPositiveButton(if (other) str(R.string.import_anyway) else str(R.string.import_text)) { _, _ ->
                    applying = true
                    Thread({ applyStaged(guard) }, "mlr-saves-apply").start()
                }
                .setNegativeButton(str(R.string.cancel), null)
                .create()
            dialog.setOnDismissListener {  // also after a cancel
                if (importDialog === dialog) importDialog = null
                if (!applying) dropStaged(guard)
            }
            importDialog = dialog
            if (runCatching { dialog.show() }.isFailure) {
                if (importDialog === dialog) importDialog = null
                dropStaged(guard)
            }
        }
    }

    /** The screen is going away with the question unanswered: the staged files are not imported. */
    fun onDestroyed() {
        importDialog?.dismiss()
    }

    /** Backs the current saves up, then moves the staged files in. */
    private fun applyStaged(guard: SaveImportGuard) {
        try {
            if (gameRunning(activity)) {
                SaveArchive.deleteTree(staging)
                toast(str(R.string.saves_not_imported_game_running))
                return
            }
            val r = runCatching {
                SaveArchive.backup(home, backupDir(activity, game.id), archiveInfo())
                SaveArchive.replaceSaves(home, staging)
            }
            r.onSuccess { n -> toast(str(R.string.saves_imported) + filesText(n)) }
            r.onFailure { e -> toast(str(R.string.saves_import_failed, e.message)) }
            SavesDocumentsProvider.notifyRoots(activity)  // the free space under "Machlator" in the Files app
            activity.runOnUiThread { if (!activity.isFinishing && !activity.isDestroyed) refresh() }
        } finally {
            guard.release()
        }
    }
}
