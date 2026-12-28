package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.provider.DocumentsContract
import android.widget.Toast
import java.io.ByteArrayOutputStream
import java.io.File

/**
 * NSOpenPanel, a Mac program's "choose a file / a folder": the system's own picker over the game's screen
 * (runtime/frameworks/frameworks_app_extra.inl, set_file_panel_sink). The program gets the path of what was chosen, not
 * a copy and not a content:// address: it opens the file itself, and such files may be larger than what is free.
 *
 * The picker puts the game's screen in the background, where Android may take the screen away and make it again: what is
 * asked lives here, beside the process, and the answer comes to whichever screen is there ([result]).
 */
object FilePanels {
    /** The request code of the picker, for GameActivity.onActivityResult. */
    const val REQUEST = 1020
    private const val DOCUMENTS = "com.android.externalstorage.documents"
    private const val LOST_MS = 1500L

    private class Ask(val id: Int, val files: Boolean, val folders: Boolean, val multiple: Boolean, val text: String, val start: String) {
        var folder = !files    // which of the two pickers was opened
        var out = false        // the picker was opened
        var covered = false    // ... and has covered the game's screen
    }

    private val main = Handler(Looper.getMainLooper())
    // All of these on the main thread.
    private var ask: Ask? = null
    private var front: Activity? = null
    private var kind: AlertDialog? = null       // "a file or a folder?"
    private var kindOwner: Activity? = null

    /** Before nativeRunGame: the runtime's panels come here. */
    fun attach() = MachlatorJni.nativeSetFilePanelSink(true)

    /** Called by the runtime, on the game's main thread as a rule. One panel at a time: the runtime sees to it. */
    fun open(id: Int, files: Boolean, folders: Boolean, multiple: Boolean, text: String, start: String): Boolean {
        main.post {
            ask = Ask(id, files, folders, multiple, text.trim(), start)
            front?.let { show(it) }  // a screen in the background asks when it is back (resumed)
        }
        return true
    }

    fun resumed(activity: Activity) {
        front = activity
        val a = ask ?: return
        if (!a.out) {
            show(activity)
        } else if (a.covered) {
            // The answer comes before this call. None did: the player came back another way (the notification, the
            // launcher), and the picker is gone.
            main.postDelayed({ if (ask === a && front != null) finish(a, emptyList(), "the picker went away without an answer") }, LOST_MS)
        }
    }

    fun paused(activity: Activity) {
        if (front === activity) front = null
        ask?.let { if (it.out) it.covered = true }
    }

    fun destroyed(activity: Activity) {
        if (kindOwner !== activity) return
        kind?.setOnCancelListener(null)
        kind?.dismiss()
        kind = null
        kindOwner = null
        front?.let { if (ask?.out == false) show(it) }
    }

    private fun show(activity: Activity) {
        val a = ask ?: return
        if (a.out || kind != null) return
        if (!a.files || !a.folders) return pick(activity, a, folder = !a.files)
        // The system has one picker for files and another for folders.
        val closed = { kind = null; kindOwner = null }
        kindOwner = activity
        kind = AlertDialog.Builder(activity)
            .setTitle(a.text.ifEmpty { str(R.string.the_game_asks) })
            .setItems(arrayOf(str(R.string.choose_a_file), str(R.string.choose_a_folder))) { _, which ->
                closed()
                pick(activity, a, folder = which == 1)
            }
            .setNegativeButton(str(R.string.cancel)) { d, _ -> d.cancel() }
            .setOnCancelListener {
                closed()
                finish(a, emptyList(), "cancelled")
            }
            .show()
    }

    private fun pick(activity: Activity, a: Ask, folder: Boolean) {
        val intent = if (folder) Intent(Intent.ACTION_OPEN_DOCUMENT_TREE) else Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"  // .keys, .nsp and the like have no type of their own
            putExtra(Intent.EXTRA_ALLOW_MULTIPLE, a.multiple)
            putExtra(Intent.EXTRA_LOCAL_ONLY, true)
        }
        StoragePaths.documentId(a.start)?.let {
            intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, DocumentsContract.buildDocumentUri(DOCUMENTS, it))
        }
        a.folder = folder
        a.out = true
        a.covered = false
        try {
            activity.startActivityForResult(intent, REQUEST)
            // What the program asks for: the picker itself has no place for it.
            if (a.text.isNotEmpty()) Toast.makeText(activity.applicationContext, a.text, Toast.LENGTH_LONG).show()
        } catch (e: Exception) {
            finish(a, emptyList(), "the system's picker did not open: $e")
        }
    }

    /** GameActivity.onActivityResult; true when the answer was the picker's. */
    fun result(activity: Activity, request: Int, code: Int, data: Intent?): Boolean {
        if (request != REQUEST) return false
        val a = ask?.takeIf { it.out } ?: return true  // of a game that ended meanwhile
        val chosen = if (code != Activity.RESULT_OK || data == null) emptyList() else
            data.clipData?.let { c -> (0 until c.itemCount).mapNotNull { c.getItemAt(it).uri } }?.takeIf { it.isNotEmpty() }
                ?: listOfNotNull(data.data)
        if (chosen.isEmpty()) {
            finish(a, emptyList(), "cancelled")
            return true
        }
        ask = null
        // A USB drive may take its time to answer: not on the screen's thread.
        Thread({
            val paths = ArrayList<String>()
            val refused = ArrayList<String>()
            for (uri in chosen) {
                val found = runCatching { place(activity, uri, a.folder) }.getOrElse { StorageVolumes.Found(null, it.toString()) }
                found.path?.let { paths += it } ?: run { refused += found.report.ifEmpty { uri.toString() } }
            }
            answer(a, paths, if (refused.isEmpty()) "" else "no path for " + refused.joinToString("; ").replace('\n', ' '))
            if (refused.isNotEmpty()) main.post { tell(activity, a.folder, refused) }
        }, "mlr-file-panel").start()
        return true
    }

    private fun place(activity: Activity, uri: Uri, folder: Boolean): StorageVolumes.Found {
        if (folder) return StorageVolumes.ofTree(activity, uri)
        val path = StorageVolumes.ofDocument(activity, uri) ?: return StorageVolumes.Found(null, uri.toString())
        val f = File(path)
        return if (f.isFile && f.canRead()) StorageVolumes.Found(path, "") else StorageVolumes.Found(null, "$path ($uri)")
    }

    private fun finish(a: Ask, paths: List<String>, note: String) {
        if (ask === a) ask = null
        answer(a, paths, note)
    }

    private fun answer(a: Ask, paths: List<String>, note: String) {
        val bytes = ByteArrayOutputStream()
        for (p in paths) {
            bytes.write(p.toByteArray())
            bytes.write(0)
        }
        MachlatorJni.nativeFilePanelAnswer(a.id, bytes.toByteArray(), note)
    }

    private fun tell(activity: Activity, folder: Boolean, refused: List<String>) {
        val on = front ?: activity
        if (on.isFinishing || on.isDestroyed) return
        AlertDialog.Builder(on)
            .setTitle(str(if (folder) R.string.this_folder_cannot_be_used else R.string.this_file_cannot_be_used))
            .setMessage(str(if (folder) R.string.the_phone_does_not_let_the_2 else R.string.the_game_needs_an_ordinary_file) +
                "\n\n" + refused.joinToString("\n"))
            .setPositiveButton(str(android.R.string.ok), null)
            .show()
    }
}
