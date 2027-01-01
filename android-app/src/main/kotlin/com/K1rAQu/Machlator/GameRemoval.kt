package com.K1rAQu.Machlator

import android.app.Activity
import android.app.Dialog
import android.content.Context
import android.graphics.BitmapFactory
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.io.File
import java.io.IOException
import java.nio.file.FileVisitResult
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.SimpleFileVisitor
import java.nio.file.attribute.BasicFileAttributes

/**
 * Deleting a game's files from the phone (0.1.73), and the folders of the games' root that hold a game the library
 * does not list ("not in library": a game taken out of the library, whose files stayed).
 *
 * What may be deleted is decided here and nowhere else:
 *  - only the folder of this one game: the folder an installation by Machlator made for it ([GameEntry.installDir]),
 *    the game's own folder directly inside a games root (the player's games placed there by hand), or else the .app;
 *  - never a games root, a folder above one, a top folder of the storage (Download, Documents ...) or the storage
 *    itself, never anything outside the shared storage, never a folder that holds another game of the library;
 *  - the folder is taken by its real path (no link in its place), and the deletion does not follow links inside it:
 *    a link is removed as a link, whatever it points to;
 *  - nothing while a game runs, or while a download or an installation works in that folder.
 * Nothing is deleted without the player choosing it in [RemoveDialog].
 */
object GameRemoval {
    private const val TAG = "MLR_STORE"
    private fun log(s: String) = StoreLog.i(TAG, "removal: $s")

    // ------------------------------------------------------------------ what may be deleted

    /** The storage volume a real path lies on (the phone's storage, a memory card, a USB drive); null off shared storage. */
    fun volumeRoot(canon: String): String? = StoragePaths.volumeRoot(canon)

    private fun canon(f: File): File? = runCatching { f.canonicalFile }.getOrNull()
    private fun inside(child: File, parent: File): Boolean = child.path == parent.path || child.path.startsWith(parent.path + "/")

    /** The folders games are installed into: the built-in one, the player's choice, the folders above store-installed games. */
    fun gameRoots(ctx: Context, library: List<GameEntry> = GameLibrary.load(ctx)): List<File> {
        val out = ArrayList<File>()
        out += DmgInstallUi.builtInInstallDir()
        out += DmgInstallUi.defaultInstallDir(ctx)
        for (e in library) if (e.installDir.isNotEmpty()) File(e.installDir).parentFile?.let { out += it }
        return out.mapNotNull { canon(it) }.distinctBy { it.path }
    }

    /** Null when [dir] may be deleted as the folder of the games whose .app are [own]; else why not, for the player. */
    fun refusal(ctx: Context, dir: File, own: List<File>, library: List<GameEntry>, ownIds: Set<String>): String? {
        if (Files.isSymbolicLink(dir.toPath())) return str(R.string.the_folder_is_a_link)
        val c = canon(dir) ?: return str(R.string.its_real_path_cannot_be_read)
        val parent = dir.absoluteFile.parentFile?.let { canon(it) } ?: return str(R.string.it_has_no_parent_folder)
        if (c.path != File(parent, dir.name).path) return str(R.string.its_path_leads_through_a_link)
        if (!c.isDirectory) return str(R.string.it_is_not_a_folder)
        val root = volumeRoot(c.path) ?: return str(R.string.it_is_not_on_the_shared)
        val depth = c.path.removePrefix(root).trim('/').split('/').count { it.isNotEmpty() }
        if (depth == 0) return str(R.string.it_is_the_storage_itself)
        if (depth == 1 && !c.name.endsWith(".app", ignoreCase = true))
            return str(R.string.it_is_a_top_folder_of)
        val guarded = gameRoots(ctx, library) + listOfNotNull(canon(File(root, "Android")), canon(ctx.filesDir))
        for (g in guarded) if (inside(g, c)) return str(R.string.it_is_or_holds_a_folder, g.path)
        for (o in own) {
            val oc = canon(o) ?: return str(R.string.the_game_s_app_cannot_be)
            if (!inside(oc, c)) return str(R.string.the_game_s_app_is_not)
        }
        for (e in library) {
            if (e.id in ownIds) continue
            val a = canon(File(e.appDir)) ?: continue
            if (inside(a, c)) return str(R.string.it_also_holds_another_game_of, e.name)
        }
        return null
    }

    /** What deleting a game of the library deletes: its folder, or only its .app; with the reason when it is only the .app. */
    class Target(val dir: File?, val onlyApp: Boolean, val why: String?)

    fun targetFor(ctx: Context, e: GameEntry, library: List<GameEntry> = GameLibrary.load(ctx)): Target {
        val app = File(e.appDir)
        if (!app.isDirectory) return Target(null, false, str(R.string.the_game_s_files_are_not, e.appDir))
        val ids = GameLibrary.goesWith(ctx, e, library).toSet()
        var why: String? = null
        // The folder Machlator's installation made for it.
        if (e.installDir.isNotEmpty()) {
            val d = File(e.installDir)
            why = refusal(ctx, d, listOf(app), library, ids)
            if (why == null) return Target(canon(d), false, null)
            log("${e.id}: the installation's folder ${e.installDir} is not deleted whole: $why")
        }
        // A game the player put into a games root: its own folder there.
        val holder = canon(File(e.dataRoot))
        val roots = gameRoots(ctx, library)
        if (holder != null && roots.any { holder.parentFile?.path == it.path }) {
            val r = refusal(ctx, holder, listOf(app), library, ids)
            if (r == null) return Target(holder, false, null)
            why = why ?: r
        } else if (why == null) {
            why = str(R.string.the_folder_above_it_is_not, e.dataRoot)
        }
        val r = refusal(ctx, app, listOf(app), library, ids)
        return if (r == null) Target(canon(app), true, why) else Target(null, false, r)
    }

    /** Why the files of [dir] cannot be deleted right now (a game runs, a download or installation works there); null if they can. */
    fun busy(ctx: Context, dir: File?): String? {
        if (gameRunning(ctx)) return str(R.string.a_game_is_running_close_it)
        return workingIn(ctx, dir)
    }

    /** Why [dir] is in use by a download, an installation or a deletion; null when none works there. */
    fun workingIn(ctx: Context, dir: File?): String? {
        val c = dir?.let { canon(it) } ?: return null
        fun overlaps(p: String): Boolean { val o = canon(File(p)) ?: return false; return inside(o, c) || inside(c, o) }
        StoreJob.jobs.firstOrNull { overlaps(it.dest) }?.let {
            return if (it.state == StoreJob.State.RUNNING || it.state == StoreJob.State.PREPARING)
                str(R.string.a_download_into_this_folder_is, it.name)
            else str(R.string.the_downloads_list_holds_a_download, it.name)
        }
        DmgInstallJob.busyFolders(ctx).firstOrNull { overlaps(it.path) }?.let {
            return str(R.string.an_installation_from_a_disk_image)
        }
        jobs.keys.firstOrNull { overlaps(it) }?.let { return str(R.string.this_folder_is_being_deleted_already) }
        return null
    }

    fun gameRunning(ctx: Context): Boolean = runCatching {
        (ctx.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager).runningAppProcesses.orEmpty()
            .any { it.processName.endsWith(":game") }
    }.getOrDefault(false)

    // ------------------------------------------------------------------ walking and deleting (links are never followed)

    class Size(val bytes: Long, val files: Long)

    fun size(dir: File, cancelled: () -> Boolean = { false }): Size {
        var bytes = 0L
        var files = 0L
        runCatching {
            Files.walkFileTree(dir.toPath(), object : SimpleFileVisitor<Path>() {
                override fun preVisitDirectory(d: Path, a: BasicFileAttributes) =
                    if (cancelled()) FileVisitResult.TERMINATE else FileVisitResult.CONTINUE
                override fun visitFile(f: Path, a: BasicFileAttributes): FileVisitResult {
                    bytes += a.size(); files++
                    return FileVisitResult.CONTINUE
                }
                override fun visitFileFailed(f: Path, e: IOException) = FileVisitResult.CONTINUE
            })
        }
        return Size(bytes, files)
    }

    /**
     * Deletes [dir] and everything in it, links as links (their targets are never visited). [progress] gets the bytes
     * deleted so far. Returns how many entries could not be deleted.
     */
    fun deleteTree(dir: File, progress: (Long) -> Unit = {}): Int {
        if (!dir.exists() && !Files.isSymbolicLink(dir.toPath())) return 0
        var failed = 0
        var done = 0L
        var last = 0L
        runCatching {
            Files.walkFileTree(dir.toPath(), object : SimpleFileVisitor<Path>() {
                override fun visitFile(f: Path, a: BasicFileAttributes): FileVisitResult {
                    try { Files.delete(f); done += a.size() } catch (_: IOException) { failed++ }
                    val now = System.nanoTime()
                    if (now - last > 100_000_000L) { last = now; progress(done) }
                    return FileVisitResult.CONTINUE
                }
                override fun visitFileFailed(f: Path, e: IOException): FileVisitResult { failed++; return FileVisitResult.CONTINUE }
                override fun postVisitDirectory(d: Path, e: IOException?): FileVisitResult {
                    try { Files.delete(d) } catch (_: IOException) { failed++ }
                    return FileVisitResult.CONTINUE
                }
            })
        }.onFailure { failed++ }
        progress(done)
        return failed
    }

    // ------------------------------------------------------------------ deletions at work (they outlive the screens)

    /**
     * A deletion at work. [entryId]: the library entry it came from (the Games tab shows the deletion on that game's
     * card); [icon]: the game's picture, read before the deletion takes Machlator's data for it away.
     */
    class Job(val name: String, val path: String, val total: Long, val entryId: String? = null,
              val icon: android.graphics.Bitmap? = null) {
        @Volatile var done = 0L
        val share: Float get() = if (total > 0) (done.toDouble() / total).coerceIn(0.0, 1.0).toFloat() else 0f
    }

    @Volatile var jobs: Map<String, Job> = emptyMap(); private set
    /** What the player should read after a deletion ended. */
    @Volatile var notice: String? = null
    /** Called on any thread when a deletion advanced or ended. */
    @Volatile var listener: (() -> Unit)? = null

    /**
     * Deletes [dir] (already checked with [refusal] and [busy]) on its own thread. [before] runs first on that thread
     * (taking the game out of the library, deleting Machlator's data for it).
     */
    fun start(name: String, dir: File, total: Long, entryId: String? = null, icon: android.graphics.Bitmap? = null,
              before: () -> Unit) {
        val job = Job(name, dir.path, total, entryId, icon)
        synchronized(this) { jobs = jobs + (dir.path to job) }
        listener?.invoke()
        Thread({
            var failed = 0
            try {
                before()
                log("deleting $name: ${dir.path} (${total / (1024 * 1024)} MiB)")
                failed = deleteTree(dir) { d -> job.done = d; listener?.invoke() }
                log("deleted $name: ${dir.path}" + if (failed > 0) ", $failed entries could not be deleted" else "")
            } catch (t: Throwable) {
                failed++
                log("deleting $name stopped: $t")
            }
            notice = if (failed == 0) str(R.string.deleted, name)
            else str(R.string.deleted_but_files_or_folders_could, name, failed, dir.path)
            synchronized(this) { jobs = jobs - dir.path }
            listener?.invoke()
        }, "mlr-game-delete").start()
    }

    // ------------------------------------------------------------------ games the library does not list

    /** A folder of a games root that holds a game (.app) the library does not list. */
    class Leftover(val dir: File, val bundles: List<MacBundle>, val size: Size) {
        val name: String get() = bundles.firstOrNull()?.name ?: dir.name
    }

    /** Looks at the folders of every games root (off the UI thread). Never deletes or changes anything. */
    fun leftovers(ctx: Context): List<Leftover> {
        val library = GameLibrary.load(ctx)
        val listed = library.mapNotNull { canon(File(it.appDir))?.path }.toSet()
        val out = ArrayList<Leftover>()
        for (root in gameRoots(ctx, library)) {
            val children = root.listFiles() ?: continue
            for (c in children.sortedBy { it.name.lowercase() }) {
                if (!c.isDirectory || c.name.startsWith(".") || Files.isSymbolicLink(c.toPath())) continue
                if (out.any { it.dir.path == c.path }) continue
                val bundles = runCatching { MacBundles.scan(c, 3) }.getOrDefault(emptyList())
                if (bundles.isEmpty()) continue
                if (bundles.any { b -> canon(b.appDir)?.path in listed }) continue
                // A download or an installation at work there shows itself in its own card.
                if (workingIn(ctx, c) != null) continue
                out += Leftover(c, bundles, size(c))
            }
        }
        return out
    }

    /** Where Machlator keeps a game's settings and caches, without creating it. */
    fun ownDataDir(ctx: Context, id: String): File = File(File(ctx.filesDir, "games"), GameLibrary.safeId(id))
}

/**
 * The window that removes a game: from the library only, or with its files from the phone; or deletes the files of a
 * game the library does not list. Shows the game, its size on the disk and the folder; deleting files is a choice of
 * its own, marked as not to be undone. Machlator's saves of the game go only with their own box ticked.
 */
class RemoveDialog(private val activity: Activity, private val ui: UiKit, private val onChanged: () -> Unit) {
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    /** A game of the library. */
    fun show(e: GameEntry) = open(e, null)

    /** The files of a game the library does not list. */
    fun show(left: GameRemoval.Leftover) = open(null, left)

    private fun open(e: GameEntry?, left: GameRemoval.Leftover?) {
        val ctx = activity.applicationContext
        val library = GameLibrary.load(ctx)
        val name = e?.name ?: left!!.name
        // A bundle the library does not list: what was filed under its bundle id, or under the key it had beside another
        // bundle of that id ([LibraryIds]) - but never under a key a listed game has now (that game's data).
        val ids = e?.let { GameLibrary.goesWith(ctx, it, library) } ?: left!!.bundles
            .flatMap { listOf(it.bundleId, "${it.bundleId}${LibraryIds.TAG}${LibraryIds.tagOf(it.appDir.absolutePath)}") }
            .distinct().filter { id -> library.none { it.id == id } }
        // What would be deleted, decided once, here.
        val target: GameRemoval.Target = if (e != null) GameRemoval.targetFor(ctx, e, library) else {
            val why = GameRemoval.refusal(ctx, left!!.dir, left.bundles.map { it.appDir }, library, emptySet())
            if (why == null) GameRemoval.Target(left.dir.canonicalFile, false, null) else GameRemoval.Target(null, false, why)
        }
        val hasOwnData = ids.any { GameRemoval.ownDataDir(ctx, it).exists() }
        val hasSaves = ids.any { File(GameRemoval.ownDataDir(ctx, it), "data/home").list()?.isNotEmpty() == true }

        // State of the choices.
        var deleteFiles = left != null || (e!!.installedBy.isNotEmpty() && !NxNativeGames.isOne(e) && target.dir != null && !target.onlyApp)
        var deleteData = left != null && hasOwnData
        var deleteSaves = false
        var size: GameRemoval.Size? = null

        val dialog = Dialog(activity)
        val body = ui.panel()

        // The game: icon, name, what this window does.
        body.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(icon(e?.id, name), LinearLayout.LayoutParams(dp(56), dp(56)))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), 0, 0, 0)
                addView(TextView(activity).apply {
                    text = name
                    setTextColor(Ui.TEXT); textSize = 18f; typeface = Ui.MEDIUM
                    maxLines = 2; ellipsize = android.text.TextUtils.TruncateAt.END
                })
                addView(TextView(activity).apply {
                    text = if (e != null) str(R.string.remove_the_game) else str(R.string.not_in_library)
                    setTextColor(Ui.MUTED); textSize = 13f
                    setPadding(0, dp(2), 0, 0)
                })
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        })

        // Where it is and how much it takes.
        val where = ui.body("", Ui.MUTED, 12.5f).apply { setPadding(0, dp(14), 0, 0); setTextIsSelectable(true) }
        body.addView(where)

        val options = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        body.addView(options, ui.full(View(activity), 12))
        val checks = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        body.addView(checks, ui.full(View(activity), 6))
        val warning = ui.body("", Ui.WARN, 12.5f).apply { setPadding(0, dp(8), 0, 0) }
        body.addView(warning)

        lateinit var action: android.widget.Button
        val buttons = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
        buttons.addView(ui.ghost(str(R.string.cancel), Ui.MUTED) { dialog.dismiss() },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        action = ui.primary("") {}
        buttons.addView(action, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { leftMargin = dp(10) })
        body.addView(buttons, ui.full(View(activity), 16))

        fun render() {
            val dir = target.dir
            val sizeLine = when {
                dir == null -> ""
                size == null -> str(R.string.on_the_disk_counting)
                else -> str(R.string.on_the_disk) + sizeText(size!!.bytes)
            }
            where.text = listOfNotNull(
                sizeLine.takeIf { it.isNotEmpty() },
                dir?.let { str(R.string.folder) + it.path } ?: e?.let { str(R.string.folder) + it.dataRoot },
                if (dir != null && target.onlyApp) str(R.string.only_the_app_is_deleted, target.why) else null,
                if (dir == null && target.why != null) str(R.string.its_files_cannot_be_deleted_here, target.why) else null,
            ).joinToString("\n")

            options.removeAllViews()
            if (e != null && e.isNet) {
                // A game from a PC: only the entry, its cache and the files it wrote on the phone go; the PC's folder
                // is never changed from here.
                options.addView(option(str(R.string.remove_from_library),
                    str(R.string.the_game_stays_on_the_pc),
                    true, Ui.ACCENT, true) {})
            } else if (e != null) {
                options.addView(option(str(R.string.only_from_library),
                    str(R.string.the_game_s_files_stay_on), !deleteFiles, Ui.ACCENT, true) {
                    if (deleteFiles) { deleteFiles = false; deleteData = false; deleteSaves = false }
                    render()
                })
                options.addView(option(str(R.string.delete_the_game_and_its_files),
                    str(R.string.deletes_the_folder_above_from_the), deleteFiles, Ui.DANGER, dir != null) {
                    deleteFiles = true; render()
                }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(8) })
            } else {
                options.addView(ui.body(str(R.string.its_files_are_deleted_from_the), Ui.DANGER, 13f))
            }

            checks.removeAllViews()
            if (deleteFiles && e != null) deleteData = true
            if (e != null || hasOwnData) {
                checks.addView(ui.check(str(R.string.delete_machlator_s_settings_and_shader),
                    if (deleteFiles && e != null) str(R.string.always_deleted_with_the_game_s) else "",
                    deleteData) { v -> deleteData = v; if (!v) deleteSaves = false; render() }.apply { isEnabled = !(deleteFiles && e != null) })
                checks.addView(ui.check(str(R.string.delete_saves_too),
                    if (hasSaves) str(R.string.kept_unless_ticked_they_come_back)
                    else str(R.string.no_saves_found),
                    deleteSaves) { v -> deleteSaves = v; render() }.apply { isEnabled = deleteData && hasSaves })
            }

            // What stops it now.
            val busy = when {
                deleteFiles -> GameRemoval.busy(activity, dir)
                deleteData && GameRemoval.gameRunning(activity) -> str(R.string.a_game_is_running_close_it)
                else -> null
            }
            warning.text = busy ?: ""
            warning.visibility = if (busy == null) View.GONE else View.VISIBLE
            val danger = deleteFiles || deleteSaves
            action.text = when {
                deleteFiles && size != null -> str(R.string.delete_2) + sizeText(size!!.bytes)
                deleteFiles -> str(R.string.delete)
                else -> str(R.string.remove_2)
            }
            action.background = RoundDrawable(if (busy != null) Ui.SURFACE_HI else if (danger) Ui.DANGER else Ui.ACCENT, 0, 0f, dp(18).toFloat())
            action.setTextColor(if (busy != null) Ui.DIM else Ui.onColor(if (danger) Ui.DANGER else Ui.ACCENT))
            action.isEnabled = busy == null && (!deleteFiles || dir != null)
            action.setOnClickListener {
                dialog.dismiss()
                go(e, left, if (deleteFiles) dir else null, size?.bytes ?: 0L, deleteData, deleteSaves, ids)
            }
        }
        render()

        dialog.apply {
            requestWindowFeature(android.view.Window.FEATURE_NO_TITLE)
            setContentView(ScrollView(activity).apply {
                addView(FrameLayout(activity).apply {
                    setPadding(dp(16), dp(16), dp(16), dp(16))
                    addView(body, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
                })
            })
            window?.apply {
                setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
                setGravity(Gravity.CENTER)
            }
            WindowWidths.fit(activity, this, 500)
            setCanceledOnTouchOutside(true)
            show()
        }
        // The size, off the UI thread (tens of thousands of files).
        target.dir?.let { d ->
            if (left != null) { size = left.size; render() }
            else Thread {
                val s = GameRemoval.size(d) { !dialog.isShowing }
                activity.runOnUiThread { if (dialog.isShowing) { size = s; render() } }
            }.start()
        }
    }

    private fun go(e: GameEntry?, left: GameRemoval.Leftover?, dir: File?, bytes: Long, deleteData: Boolean, deleteSaves: Boolean, ids: List<String>) {
        val ctx = activity.applicationContext
        val name = e?.name ?: left!!.name
        val ownData = {
            if (e != null) for (id in ids) GameLibrary.remove(ctx, id, deleteData, deleteSaves)
            else if (deleteData) for (id in ids) GameLibrary.deleteOwnData(ctx, id, deleteSaves)
        }
        if (dir == null) {
            ownData()
            onChanged()
            Toast.makeText(activity, if (e != null) str(R.string.removed_from_the_library_the_game) else str(R.string.done_3), Toast.LENGTH_SHORT).show()
            return
        }
        // The checks again, at the moment of the press.
        val why = GameRemoval.busy(ctx, dir) ?: GameRemoval.refusal(ctx, dir,
            e?.let { listOf(File(it.appDir)) } ?: left!!.bundles.map { it.appDir }, GameLibrary.load(ctx), if (e != null) ids.toSet() else emptySet())
        if (why != null) {
            Toast.makeText(activity, why, Toast.LENGTH_LONG).show()
            return
        }
        // The picture now: the deletion may take Machlator's data for the game (its icon among it) away first.
        val icon = e?.let { GameLibrary.iconFile(activity, it.id) }?.takeIf { it.isFile }
            ?.let { runCatching { BitmapFactory.decodeFile(it.absolutePath) }.getOrNull() }
        GameRemoval.start(name, dir, bytes, e?.id, icon) { ownData() }
        onChanged()
    }

    /** A choice drawn as a card with a round mark; [color] marks it when chosen. */
    private fun option(title: String, desc: String, on: Boolean, color: Int, enabled: Boolean, pick: () -> Unit): View =
        LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = RoundDrawable(if (on) Ui.alpha(color, 0x26) else Ui.SURFACE_HI, if (on) color else 0,
                if (on) dp(1).toFloat() else 0f, dp(16).toFloat())
            setPadding(dp(14), dp(12), dp(14), dp(12))
            alpha = if (enabled) 1f else 0.45f
            addView(View(activity).apply {
                background = RoundDrawable(if (on) color else Color.TRANSPARENT, if (on) color else Ui.DIM, dp(2).toFloat(), dp(9).toFloat())
            }, LinearLayout.LayoutParams(dp(18), dp(18)))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(12), 0, 0, 0)
                addView(TextView(activity).apply {
                    text = title
                    setTextColor(if (on && color == Ui.DANGER) Ui.DANGER else Ui.TEXT); textSize = 14.5f; typeface = Ui.MEDIUM
                })
                addView(TextView(activity).apply {
                    text = desc
                    setTextColor(Ui.MUTED); textSize = 12.5f
                    setPadding(0, dp(2), 0, 0)
                })
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            if (enabled) setOnClickListener { pick() }
        }

    private fun icon(id: String?, name: String): View {
        val f = id?.let { GameLibrary.iconFile(activity, it) }
        val bmp = if (f != null && f.isFile) runCatching { BitmapFactory.decodeFile(f.absolutePath) }.getOrNull() else null
        return FrameLayout(activity).apply {
            background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(14).toFloat())
            if (bmp != null) addView(ImageView(activity).apply {
                setImageBitmap(bmp)
                scaleType = ImageView.ScaleType.FIT_CENTER
                setPadding(dp(6), dp(6), dp(6), dp(6))
            }) else addView(TextView(activity).apply {
                text = name.trim().take(1).uppercase()
                setTextColor(Ui.ACCENT); textSize = 24f; typeface = Ui.BOLD
                gravity = Gravity.CENTER
            }, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        }
    }

    // A deletion at work shows on the game's card in the library (LibraryActivity.pendingCard), tinted red with a bar.
}
