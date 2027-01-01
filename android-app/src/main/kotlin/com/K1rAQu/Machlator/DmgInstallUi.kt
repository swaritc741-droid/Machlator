package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.net.Uri
import android.os.Environment
import android.os.StatFs
import android.view.WindowManager
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import java.io.File

/**
 * What installing from a disk image did, in the launcher's log (StoreLog). Up to 0.3.98 it wrote nothing of its own: a
 * player's log of 2026-12-15 ended at "storage: ... ok", and the error in the window was known from the window alone.
 */
internal object DmgLog {
    fun i(ctx: Context, line: String) {
        StoreLog.init(ctx)
        StoreLog.i("MLR_STORE", "dmg: $line")
    }

    /** An error with where it came from, and what the drives of [files] look like at that moment. */
    fun failed(ctx: Context, what: String, e: Throwable, vararg files: File) {
        val from = generateSequence(e) { it.cause }.take(4).joinToString("; caused by ") { c ->
            c.toString() + c.stackTrace.filter { it.className.startsWith("com.K1rAQu") }.take(5).joinToString("") { " < ${it.className.substringAfterLast('.')}.${it.methodName}:${it.lineNumber}" }
        }
        i(ctx, "$what failed (${DmgTrouble.of(e)}): $from")
        for (f in files) i(ctx, "   ${f.path}: ${place(f)}")
    }

    /** A file's size and its volume: free room, how it is mounted. */
    fun place(f: File): String = (if (f.isFile) "${f.length()} bytes" else if (f.isDirectory) "a folder" else "not there") +
        ", ${DmgInstallUi.freeBytes(f.parentFile ?: f) shr 20} MiB free, mounted: ${StoragePaths.mountsOf(f.path)}"

    /** The words for an error ([DmgTrouble]) and, below them, its own text. */
    fun words(e: Throwable): String {
        val m = e.message ?: ""
        // Files that differ from the hashes the game's publisher signed: the image may be exact (its own checksum holds)
        // and only changed after signing; the player may install it all the same (Settings).
        val sealOnly = "hashes their publisher signed" in m && "no checksum of its own" !in m
        val said = if (sealOnly) str(R.string.some_files_of_the_game_differ)
        else when (DmgTrouble.of(e)) {
            DmgTrouble.DRIVE -> str(R.string.the_drive_answered_with_an_input)
            DmgTrouble.GONE -> str(R.string.the_file_is_not_there_any)
            DmgTrouble.REFUSED -> str(R.string.the_phone_does_not_let_the)
            DmgTrouble.ROOM -> str(R.string.the_room_ran_out_where_the)
            DmgTrouble.FILE_TOO_LARGE -> str(R.string.the_drive_s_file_system_cannot)
            DmgTrouble.CUT_SHORT -> str(R.string.this_is_not_a_dmg_image)
            DmgTrouble.ENCRYPTED -> str(R.string.the_image_is_encrypted_a_mac)
            DmgTrouble.UNSUPPORTED -> str(R.string.the_image_is_whole_but_this)
            DmgTrouble.DAMAGED -> str(R.string.what_was_read_from_the_image)
            DmgTrouble.MEMORY -> str(R.string.the_app_ran_out_of_memory)
            DmgTrouble.OTHER -> ""
        }
        return listOf(said, e.message ?: e.toString()).filter { it.isNotEmpty() }.joinToString("\n\n")
    }
}

/**
 * The one installation from a disk image that can run at a time, kept outside any screen: the library screen may be
 * left, rotated or rebuilt while the worker thread goes on, and shows the job again when it comes back. If the whole
 * process is ended, the journal (DmgInstaller) holds everything needed to continue: the library screen offers that.
 */
object DmgInstallJob {
    @Volatile var running = false
        private set
    @Volatile var done = 0L
        private set
    @Volatile var total = 0L
        private set
    @Volatile var name = ""
        private set
    /** DmgInstaller.PHASE_VERIFY while the image is being checked (nothing changed yet), then PHASE_UNPACK. */
    @Volatile var phase = DmgInstaller.PHASE_VERIFY
        private set
    /** What ended the last run, if it failed. Cleared when a new run starts or the message is shown. */
    @Volatile var error: String? = null
    /** Something the player should know about an installation that finished (links that could not be made). */
    @Volatile var notice: String? = null
    /** The game's folder of the last run that finished, until the library has taken it in. */
    @Volatile var finished: File? = null
    @Volatile private var stopRequested = false
    /** A pause was asked and the worker has not stopped yet. */
    val pausing: Boolean get() = running && stopRequested
    /** The .app the current (or last) run unpacks into. */
    @Volatile var dest: File? = null
        private set
    /** What the current (or last) run installs. */
    @Volatile var plan: DmgInstaller.Plan? = null
        private set
    /** The name of a cancelled installation while what it unpacked is being deleted; null otherwise. */
    @Volatile var discarding: String? = null

    /** Folders an installation from a disk image works on now or will continue in (a paused one's journal). */
    fun busyFolders(ctx: Context): List<File> {
        val out = ArrayList<File>()
        if (running) dest?.let { out += it }
        if (!running) runCatching { installer(ctx).pending() }.getOrNull()?.let { out += it.dest }
        return out
    }
    /** Called (on any thread) when anything above changes. */
    @Volatile var listener: (() -> Unit)? = null

    fun journalDir(ctx: Context): File = File(ctx.filesDir, "dmg_install")

    fun installer(ctx: Context): DmgInstaller = DmgInstaller(journalDir(ctx)) { ImageRoutes.open(ctx, it) }

    fun requestPause() {
        stopRequested = true
    }

    @Synchronized
    fun start(ctx: Context, plan: DmgInstaller.Plan) {
        if (running) return
        val app = ctx.applicationContext
        running = true
        stopRequested = false
        error = null
        notice = null
        name = plan.dest.name.removeSuffix(".app")
        dest = plan.dest
        this.plan = plan
        done = 0
        total = 0
        Thread({
            val began = System.nanoTime()
            fun seconds() = (System.nanoTime() - began) / 1_000_000_000
            try {
                val installer = installer(app)
                installer.acceptSealMismatch = DmgInstallUi.acceptSealMismatch(app)
                installer.inUse = { GameRemoval.gameRunning(app) }
                val update = plan.replace != DmgInstaller.Replace.NONE
                DmgLog.i(app, "${if (installer.pending() != null) "going on with" else if (update) "updating from" else "installing"} ${plan.image.name} -> ${plan.dest.path}: " +
                    "${plan.files.size} files, ${plan.totalBytes} bytes, the image is ${if (plan.keepImage) "kept" else "used up"}" +
                    (if (plan.forward) ", from its start" else "") +
                    (if (update) ", the installed version goes ${plan.replace.word} the unpacking" else "") +
                    (if (installer.acceptSealMismatch) ", files that differ from the publisher's hashes are accepted (setting)" else ""))
                DmgLog.i(app, "   image: ${DmgLog.place(plan.image)}")
                DmgLog.i(app, "   game: ${DmgLog.place(plan.dest)}")
                var last = 0L
                var noted = 0L
                var noticed = -1
                val outcome = installer.run(plan, { d, t ->
                    done = d
                    total = t
                    phase = installer.phase
                    val now = System.nanoTime()
                    // The phases, and where it stands every half minute: a run that only stands still is seen from that.
                    if (phase != noticed || now - noted > 30_000_000_000L) {
                        noticed = phase
                        noted = now
                        DmgLog.i(app, "${when (phase) {
                            DmgInstaller.PHASE_VERIFY -> "checking the image"
                            DmgInstaller.PHASE_WAIT -> "waiting for the game to be closed"
                            else -> "unpacking"
                        }}: ${d shr 20} of ${t shr 20} MiB, ${seconds()} s")
                    }
                    if (now - last > 300_000_000L) {
                        last = now
                        listener?.invoke()
                    }
                }) { stopRequested }
                DmgLog.i(app, "${plan.dest.name}: $outcome after ${seconds()} s" +
                    (installer.lastVerified?.let { v -> "; checksum of the image ${v.crc ?: "none"}, " +
                        "${v.sealFiles - v.mismatched.size} of ${v.sealFiles} files match their publisher's hashes" } ?: ""))
                if (installer.acceptedMismatch.isNotEmpty()) {
                    DmgLog.i(app, "${plan.dest.name}: installed although ${installer.acceptedMismatch.size} files differ from their " +
                        "publisher's hashes (setting): ${installer.acceptedMismatch.joinToString("; ")}" +
                        (installer.lastVerified?.mismatchNotes?.let { " | $it" } ?: ""))
                }
                if (outcome == DmgInstaller.Outcome.DONE) {
                    if (installer.acceptedMismatch.isNotEmpty()) {
                        val n = installer.acceptedMismatch.size
                        notice = str(R.string.installed_but_file_s_differ_from, n) +
                            installer.acceptedMismatch.take(5).joinToString("\n") { it.substringAfterLast('/') } + (if (n > 5) "\n…" else "")
                    }
                    if (installer.leftOutEmpty.isNotEmpty()) {
                        val n = installer.leftOutEmpty.size
                        DmgLog.i(app, "${plan.dest.name}: $n files empty in the image but signed with contents are left out " +
                            "(a missing file is what a game without that part has): ${installer.leftOutEmpty.joinToString("; ")}")
                        notice = (notice?.let { "$it\n\n" } ?: "") + str(R.string.of_them_are_empty_in_the, n)
                    }
                    if (installer.linksNotMade.isNotEmpty()) {
                        notice = (notice?.let { "$it\n\n" } ?: "") + str(R.string.installed_but_link_s_inside_the, installer.linksNotMade.size) +
                            installer.linksNotMade.take(5).joinToString("\n")
                    }
                    // The game goes into the library here, so that it is there even if no screen is open.
                    val bundle = runCatching { MacBundles.inspect(plan.dest) }.getOrNull()
                    // An updated game keeps what its entry says of who put it there: a folder the player made stays the player's.
                    val listed = update && GameLibrary.load(app).any { it.appDir == plan.dest.absolutePath }
                    val entry = bundle?.let {
                        if (listed) GameLibrary.add(app, it)
                        else GameLibrary.add(app, it, "dmg", plan.dest.absoluteFile.parentFile?.absolutePath ?: "")
                    }
                    if (update) DmgLog.i(app, "${plan.dest.name}: now version ${bundle?.version ?: "?"}" +
                        (installer.oldLeft?.let { "; a part of the old version could not be deleted: ${it.path}" } ?: ""))
                    if (entry != null) GameSizes.forget(app, listOf(entry.id))
                    Finished.add(Finished.Item(entry?.name ?: plan.dest.name.removeSuffix(".app"), entry?.id))
                    finished = plan.dest
                }
            } catch (e: Throwable) {
                DmgLog.failed(app, "installing ${plan.dest.name} after ${seconds()} s, at ${done shr 20} of ${total shr 20} MiB,", e, plan.image, plan.dest)
                error = DmgLog.words(e)
            } finally {
                running = false
                listener?.invoke()
            }
        }, "mlr-dmg-install").start()
        listener?.invoke()
    }
}

/** The library screen's part of installing from a disk image: choosing, confirming, the progress card. */
class DmgInstallUi(
    private val activity: Activity,
    private val ui: UiKit,
    /** Opens the system's folder picker and hands the chosen folder (as a path) to the callback. */
    private val pickFolder: (onPicked: (File) -> Unit) -> Unit,
    private val onLibraryChanged: () -> Unit,
) {
    companion object {
        private const val KEY_INSTALL_DIR = "install_dir"
        private const val KEY_ACCEPT_SEAL = "dmg_accept_seal_mismatch"

        /** Install an image whose files differ from their publisher's hashes, when its own checksum holds (off by default). */
        fun acceptSealMismatch(ctx: Context): Boolean =
            ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getBoolean(KEY_ACCEPT_SEAL, false)

        fun setAcceptSealMismatch(ctx: Context, on: Boolean) {
            ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_ACCEPT_SEAL, on).apply()
        }

        /** Where games are installed unless the player chose otherwise: <shared storage>/Games. */
        fun builtInInstallDir(): File = File(Environment.getExternalStorageDirectory(), "Games")

        /** The folder new games are installed into (launcher setting; each game gets a folder of its own inside). */
        fun defaultInstallDir(ctx: Context): File {
            val saved = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getString(KEY_INSTALL_DIR, null)
            return if (saved.isNullOrBlank()) builtInInstallDir() else File(saved)
        }

        /** [dir] = null: back to the built-in folder. */
        fun setDefaultInstallDir(ctx: Context, dir: File?) {
            ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit().apply {
                if (dir == null) remove(KEY_INSTALL_DIR) else putString(KEY_INSTALL_DIR, dir.absolutePath)
            }.apply()
        }

        /** Null when games can be installed into [dir] (it can be made and written to), else why not. */
        fun folderProblem(dir: File): String? {
            if (StoragePaths.missingVolume(dir.path) != null) return driveAway()
            if (StorageVolumes.readOnly(dir)) return str(R.string.the_drive_is_connected_for_reading)
            if (!dir.isDirectory && !dir.mkdirs()) return str(R.string.the_folder_cannot_be_created)
            val probe = File(dir, ".machlator_write_test")
            return try {
                probe.writeText("x")
                probe.delete()
                null
            } catch (e: Exception) {
                str(R.string.the_app_cannot_write_there) +
                    (e.message?.let { " ($it)" } ?: "")
            }
        }

        fun driveAway(): String = str(R.string.the_drive_is_not_connected)

        /**
         * The storage volume a path lies on ([StoragePaths.volumeRoot]): an image is only used up
         * in place when the game is unpacked onto the same volume; onto another one the game needs its full size there.
         */
        fun volumeOf(f: File): String {
            val p = f.absolutePath.let { if (it == "/sdcard" || it.startsWith("/sdcard/")) "/storage/emulated/0" + it.removePrefix("/sdcard") else it }
            return StoragePaths.volumeRoot(p) ?: ("/" + p.trimStart('/').substringBefore('/'))
        }

        /** Free bytes on the volume of [dir] (asked of its nearest folder that exists). */
        fun freeBytes(dir: File): Long {
            if (StoragePaths.missingVolume(dir.path) != null) return 0L
            var d: File? = dir
            while (d != null && !d.exists()) d = d.parentFile
            return runCatching { StatFs((d ?: Environment.getExternalStorageDirectory()).path).availableBytes }.getOrDefault(0L)
        }
    }

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private fun installer() = DmgInstallJob.installer(activity)
    private fun mib(bytes: Long): String =
        if (bytes >= 1024L * 1024 * 1024) String.format(java.util.Locale.US, str(R.string.size_gb), bytes / 1073741824.0)
        else str(R.string.size_mb, bytes / (1024 * 1024))

    /** The image picked in the system's file picker as a path: it must be a real file, it is cut while it is unpacked. */
    fun documentPath(uri: Uri): String? = StorageVolumes.ofDocument(activity, uri)

    /** Reads the image (off the UI thread) and asks how to install what it holds. */
    fun offer(image: File) {
        if (DmgInstallJob.running || installer().pending() != null) {
            DmgLog.i(activity, "${image.name} not opened: another installation is not finished")
            Toast.makeText(activity, str(R.string.another_installation_is_not_finished_yet), Toast.LENGTH_LONG).show()
            return
        }
        val wait = AlertDialog.Builder(activity)
            .setTitle(str(R.string.reading_the_image))
            .setMessage(image.name)
            .setCancelable(false)
            .show()
        Thread {
            DmgLog.i(activity, "reading ${image.path}: ${DmgLog.place(image)}")
            val began = System.nanoTime()
            val found = runCatching { installer().bundlesIn(image) }
            found.onSuccess { l -> DmgLog.i(activity, "it holds ${l.joinToString { "${it.name} (${it.fileSystem}, ${it.files} files, ${it.bytes} bytes, " +
                "${it.foreignCpu?.let { c -> "only $c" } ?: "arm64"})" }.ifEmpty { "no .app" }}, read in ${(System.nanoTime() - began) / 1_000_000} ms") }
                .onFailure { DmgLog.failed(activity, "reading", it, image) }
            activity.runOnUiThread {
                if (wait.isShowing) wait.dismiss()
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                val list = found.getOrNull()
                when {
                    list == null -> problem(str(R.string.this_image_cannot_be_installed),
                        found.exceptionOrNull()?.let { DmgLog.words(it) } ?: "?")
                    list.isEmpty() -> problem(str(R.string.no_game_in_the_image),
                        str(R.string.holds_no_app_folder_with_contents, image.name))
                    list.size == 1 -> chosen(image, list[0])
                    else -> AlertDialog.Builder(activity)
                        .setTitle(str(R.string.which_one_to_install))
                        .setItems(list.map { "${it.name} · ${mib(it.bytes)}" }.toTypedArray()) { _, i -> chosen(image, list[i]) }
                        .setNegativeButton(str(R.string.cancel), null)
                        .show()
                }
            }
        }.start()
    }

    /**
     * Before anything is asked about the installation: a game with no arm64 program cannot run here, and installing it
     * would use its image up for nothing.
     */
    private fun chosen(image: File, found: DmgInstaller.Found) {
        val cpu = found.foreignCpu ?: return place(image, found)
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.this_game_will_not_run))
            .setMessage(str(R.string.in_this_image_is_built_for, found.name, cpu) + (if ("x86_64" in cpu) "\n\n" + str(R.string.intel_can_be_tried) else ""))
            .setPositiveButton(str(android.R.string.ok), null)
            .setNeutralButton(str(R.string.install_anyway)) { _, _ -> place(image, found) }
            .show()
    }

    private fun problem(title: String, text: String) {
        DmgLog.i(activity, "shown: $title: ${text.replace('\n', ' ')}")
        AlertDialog.Builder(activity).setTitle(title).setMessage(text).setPositiveButton(str(android.R.string.ok), null).show()
    }

    /** A version of the program that is installed where the image's one goes. */
    private class Installed(val version: String, val bytes: Long)

    /**
     * Finds where [found] goes. [into] = the folder games go into, chosen for this installation; null = the launcher's
     * default (Settings). The game gets a folder of its own inside: <folder>/<Name>/<Name>.app, so that its logs, written
     * beside the .app, do not mix with another game's. A program the library has already, wherever it lies, is updated
     * there. Up to 0.5.74 a folder that was taken ended the installation, a newer version of the same program included.
     */
    private fun place(image: File, found: DmgInstaller.Found, into: File? = null) {
        val games = GameLibrary.load(activity)
        // What a store installed is the store's to update.
        fun ours(e: GameEntry) = !e.isNet && (e.installedBy.isEmpty() || e.installedBy == "dmg")
        val base = into ?: defaultInstallDir(activity)
        val usual = File(File(base, found.name.removeSuffix(".app")), found.name)
        val known = if (into != null) null else games.firstOrNull { e ->
            ours(e) && e.bundleId == found.bundleId && File(e.appDir).let { it.name == found.name && it.isDirectory }
        }
        val dest = known?.let { File(it.appDir).absoluteFile } ?: usual
        val holder = dest.parentFile ?: base
        if (!dest.exists()) return confirm(image, found, base, holder, null)
        val stores = games.any { !ours(it) && it.appDir == dest.absolutePath }
        val wait = AlertDialog.Builder(activity)
            .setTitle(str(R.string.reading_the_image))
            .setMessage(image.name)
            .setCancelable(false)
            .show()
        Thread {
            val old = runCatching { MacBundles.inspect(dest) }.getOrNull()?.takeIf { !stores && it.bundleId == found.bundleId }
                ?.let { Installed(it.version, GameRemoval.size(dest).bytes) }
            DmgLog.i(activity, "${dest.path} is there: " + if (old != null) "version ${old.version}, ${old.bytes} bytes; the image has ${found.version}"
                else if (stores) "a store's installation" else "not this program (${found.bundleId})")
            activity.runOnUiThread {
                if (wait.isShowing) wait.dismiss()
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                if (old != null) confirm(image, found, if (known != null) holder else base, holder, old)
                else AlertDialog.Builder(activity)
                    .setTitle(str(R.string.already_there))
                    .setMessage(str(R.string.exists_remove_it_first_add_it, dest.absolutePath))
                    .setPositiveButton(str(android.R.string.ok), null)
                    .setNeutralButton(str(R.string.another_folder)) { _, _ -> elsewhere(image, found) }
                    .show()
            }
        }.start()
    }

    private fun elsewhere(image: File, found: DmgInstaller.Found) = pickFolder { chosen -> place(image, found, chosen) }

    /** Asks how to install into [destParent] (in [base], the folder that has to be there and writable); [old]: the version to replace. */
    private fun confirm(image: File, found: DmgInstaller.Found, base: File, destParent: File, old: Installed?) {
        val title = found.name.removeSuffix(".app")
        val dest = File(destParent, found.name)
        // An image is used up in place: that saves room only when the game lands on the image's own volume. Onto
        // another volume (a memory card) the game needs its full size there, whatever happens to the image.
        val sameVolume = volumeOf(image) == volumeOf(base)
        val free = freeBytes(base)
        val keepNeeds = found.bytes + 256L * 1024 * 1024
        // Using the image up frees the image's own size and no more: a compressed image holds a game larger than
        // itself, and the difference has to be free (DmgInstaller.consumingRoom works out the exact figure).
        val consumeNeeds = if (sameVolume && found.consumeRoom >= 0) found.consumeRoom else keepNeeds
        // An APFS image is not used up until reading APFS has been proven on a real image (DmgInstaller).
        val keepOnly = found.fileSystem == "APFS" && !DmgInstaller.APFS_CONSUMING_VERIFIED

        val pad = dp(24)
        val content = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, dp(8), pad, 0)
        }
        content.addView(TextView(activity).apply {
            text = str(R.string.where_free_there, dest.absolutePath, mib(free))
            textSize = 13.5f
            setLineSpacing(0f, 1.15f)
            setTextIsSelectable(true)
        })
        fun note(text: String, color: Int? = null) = content.addView(TextView(activity).apply {
            this.text = text
            textSize = 12.5f
            setLineSpacing(0f, 1.15f)
            setPadding(0, dp(8), 0, 0)
            if (color != null) setTextColor(color)
        })
        if (old != null) {
            note(str(R.string.installed_in_the_image, old.version.ifEmpty { "?" }, found.version.ifEmpty { "?" }))
            if (AppRelease.newer(old.version, found.version)) note(str(R.string.the_version_in_the_image_is), Ui.WARN)
            note(str(R.string.saves_and_settings_stay_files_you))
        }
        // Links inside the game: shared storage has none, so each becomes a copy of what it points at.
        if (found.links > 0) {
            note(str(R.string.links_inside_the_game_the_phone, found.links))
        }
        if (found.skipped.isNotEmpty()) {
            note(str(R.string.link_s_cannot_be_followed_and, found.skipped.size) +
                found.skipped.take(5).joinToString("\n") + (if (found.skipped.size > 5) "\n…" else ""), Ui.WARN)
        }
        var mode = if (keepOnly || (free >= keepNeeds && free - keepNeeds > 8L * 1024 * 1024 * 1024)) 1 else 0
        if (keepOnly) {
            content.addView(TextView(activity).apply {
                text = str(R.string.this_image_holds_an_apfs_volume, mib(keepNeeds))
                textSize = 13f
                setLineSpacing(0f, 1.15f)
                setPadding(0, dp(12), 0, 0)
            })
        } else {
            val group = android.widget.RadioGroup(activity).apply { setPadding(0, dp(10), 0, 0) }
            val labels = listOf(
                str(R.string.use_the_image_up_while_unpacking, mib(consumeNeeds)),
                str(R.string.keep_the_image_needs_free, mib(keepNeeds)),
            )
            labels.forEachIndexed { i, label ->
                group.addView(android.widget.RadioButton(activity).apply {
                    id = 1000 + i
                    text = label
                    textSize = 13.5f
                })
            }
            group.check(1000 + mode)
            group.setOnCheckedChangeListener { _, id -> mode = id - 1000 }
            content.addView(group)
            if (sameVolume && found.bytes > found.imageBytes + 512L * 1024 * 1024) {
                note(str(R.string.the_image_is_compressed_the_game, mib(found.bytes), mib(found.imageBytes)))
            }
            // What stands between "use the image up" and a lost image: the check made before the first cut.
            if (found.sealed) {
                note(str(R.string.before_an_image_is_used_up))
            } else {
                note(str(R.string.this_game_carries_no_publisher_s), Ui.WARN)
            }
            if (!sameVolume) {
                content.addView(TextView(activity).apply {
                    text = str(R.string.the_image_and_the_game_s)
                    textSize = 12.5f
                    setLineSpacing(0f, 1.15f)
                    setPadding(0, dp(8), 0, 0)
                })
            }
        }
        AlertDialog.Builder(activity)
            .setTitle(str(if (old != null) R.string.update_2 else R.string.install, title, mib(found.bytes)))
            .setView(content)
            .setNeutralButton(str(R.string.another_folder)) { _, _ -> elsewhere(image, found) }
            .setPositiveButton(str(if (old != null) R.string.update_now else R.string.install_2)) { _, _ ->
                val need = if (mode == 0) consumeNeeds else keepNeeds
                val why = folderProblem(base) ?: if (old != null) GameRemoval.workingIn(activity, dest) else null
                if (why != null) {
                    problem(str(R.string.this_folder_cannot_be_used), "${base.absolutePath}: $why")
                } else if (free >= need) {
                    start(image, found, destParent, mode == 1, if (old != null) DmgInstaller.Replace.AFTER else DmgInstaller.Replace.NONE)
                } else if (old != null && free + old.bytes >= need) {
                    AlertDialog.Builder(activity)
                        .setTitle(str(R.string.no_room_for_both_versions))
                        .setMessage(str(R.string.the_image_is_checked_first_then))
                        .setPositiveButton(str(R.string.update_now)) { _, _ -> start(image, found, destParent, mode == 1, DmgInstaller.Replace.BEFORE) }
                        .setNegativeButton(str(R.string.cancel), null)
                        .show()
                } else {
                    problem(str(R.string.not_enough_room), str(R.string.free_needed_choose_another_folder_with, mib(free), mib(need)))
                }
            }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    /** Begins, after a last word where the image will be used up. */
    private fun start(image: File, found: DmgInstaller.Found, destParent: File, keep: Boolean, replace: DmgInstaller.Replace) {
        if (keep) return begin(image, found, destParent, true, replace)
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.the_image_will_be_destroyed))
            .setMessage(str(R.string.is_cut_down_while_the_game, image.name, File(destParent, found.name).absolutePath))
            .setPositiveButton(str(if (replace != DmgInstaller.Replace.NONE) R.string.update_now else R.string.install_2)) { _, _ ->
                begin(image, found, destParent, false, replace)
            }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    private fun begin(image: File, found: DmgInstaller.Found, destParent: File, keep: Boolean, replace: DmgInstaller.Replace) {
        Thread {
            val plan = runCatching {
                destParent.mkdirs()
                installer().plan(image, found.volumePath, destParent, keep, replace)
            }.onFailure { DmgLog.failed(activity, "laying the installation of ${found.name} out", it, image, destParent) }
            activity.runOnUiThread {
                val p = plan.getOrNull()
                if (p == null) {
                    problem(str(R.string.this_image_cannot_be_installed), plan.exceptionOrNull()?.let { DmgLog.words(it) } ?: "?")
                } else {
                    DmgInstallJob.start(activity, p)
                    // No service keeps this work alive: said once, where the card used to say it all the time.
                    Toast.makeText(activity, str(R.string.keep_the_app_open_while_it),
                        Toast.LENGTH_LONG).show()
                    onLibraryChanged()
                }
            }
        }.start()
    }

    // ---------------------------------------------------------------- the installation among the library's games

    /**
     * The installation as the library lists it (user, 2026-12-10: a card among the games, like an installation from a
     * store or a deletion; up to 0.2.95 it was a panel of its own above the list). [running]: at work now; otherwise it
     * waits to be continued ([failed]: it stopped on an error). [removing]: cancelled, its files are being deleted.
     */
    class Item(val key: String, val name: String, val running: Boolean, val failed: Boolean, val removing: Boolean,
               val plan: DmgInstaller.Plan?, val done: Long, val total: Long) {
        /** Over a version that was there. */
        val update: Boolean get() = plan != null && plan.replace != DmgInstaller.Replace.NONE
    }

    // The journal of a paused installation lists every file of the game: it is read once, not at every repaint.
    private var pausedStamp = -1L
    private var pausedItem: Item? = null

    /** The installation at work, waiting or being cancelled; null when there is none. */
    fun item(): Item? {
        val job = DmgInstallJob
        job.discarding?.let { return Item("dmg:discard", it, running = false, failed = false, removing = true, plan = null, done = 0, total = 0) }
        if (job.running) {
            pausedStamp = -1L
            return Item("dmg:" + (job.dest?.path ?: job.name), job.name, running = true, failed = false, removing = false,
                plan = job.plan, done = job.done, total = job.total)
        }
        val dir = DmgInstallJob.journalDir(activity)
        val stamp = if (dir.isDirectory) dir.lastModified() * 31 + (dir.list()?.size ?: 0) else 0L
        if (stamp != pausedStamp) {
            pausedStamp = stamp
            val p = runCatching { installer().pending() }.getOrNull()
            pausedItem = if (p == null) null else {
                val (d, t) = runCatching { installer().imageProgress(p) }.getOrDefault(0L to 0L)
                Item("dmg:" + p.dest.path, p.dest.name.removeSuffix(".app"), running = false, failed = false, removing = false, plan = p, done = d, total = t)
            }
        }
        val paused = pausedItem ?: return null
        return if (job.error == null) paused
        else Item(paused.key, paused.name, running = false, failed = true, removing = false, plan = paused.plan, done = paused.done, total = paused.total)
    }

    /** What decides how the card looks (the library rebuilds its list when this changes). */
    fun signature(i: Item): String = "${i.key}:${i.running}:${i.failed}:${i.removing}:${DmgInstallJob.pausing}"

    fun share(i: Item): Float {
        val d = if (i.running) DmgInstallJob.done else i.done
        val t = if (i.running) DmgInstallJob.total else i.total
        return if (t > 0) (d.toDouble() / t).coerceIn(0.0, 1.0).toFloat() else 0f
    }

    /** The line under the name: what is being done and how far it is. */
    fun status(i: Item): String {
        val job = DmgInstallJob
        val d = if (i.running) job.done else i.done
        val t = if (i.running) job.total else i.total
        val percent = if (t > 0) " · ${d * 100 / t}%" else ""
        return when {
            i.removing -> str(R.string.cancelling_deleting_what_was_unpacked)
            job.pausing -> str(R.string.pausing)
            i.running && job.phase == DmgInstaller.PHASE_VERIFY -> str(R.string.checking_the_image) + percent
            i.running && job.phase == DmgInstaller.PHASE_WAIT -> str(R.string.a_game_is_running_close_it)
            i.running -> (if (i.update) str(R.string.updating_2).trim() else str(R.string.installing)) + if (t > 0) " · ${mib(d)} / ${mib(t)}$percent" else ""
            i.failed -> str(R.string.stopped_tap_for_details)
            else -> str(R.string.paused) + percent
        }
    }

    /** A tap on the card: pause what runs, continue what waits, show why what stopped did. */
    fun tapped(i: Item) {
        val plan = i.plan
        when {
            i.removing || DmgInstallJob.pausing -> {}
            i.running -> {
                DmgInstallJob.requestPause()
                onLibraryChanged()
            }
            i.failed && plan != null -> showStopped(plan)
            plan != null -> resume(plan)
        }
    }

    private fun resume(plan: DmgInstaller.Plan) {
        DmgInstallJob.error = null
        DmgInstallJob.start(activity, plan)
        onLibraryChanged()
    }

    private fun showStopped(plan: DmgInstaller.Plan) {
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.the_installation_stopped))
            .setMessage((DmgInstallJob.error ?: "") + "\n\n" + plan.dest.absolutePath)
            .setPositiveButton(str(R.string.continue_text)) { _, _ -> resume(plan) }
            .setNeutralButton(str(R.string.cancel_the_installation)) { _, _ -> cancel(plan) }
            .setNegativeButton(str(R.string.close), null)
            .show()
    }

    /** The cross on the card: asks, then stops the installation (if it runs) and deletes what it unpacked. */
    fun cancel(i: Item) {
        i.plan?.let { cancel(it) }
    }

    private fun cancel(plan: DmgInstaller.Plan) {
        val cut = runCatching { installer().readState().cutStarted }.getOrDefault(false) && !plan.keepImage
        val name = plan.dest.name.removeSuffix(".app")
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.cancel_the_installation_2))
            .setMessage((if (cut) str(R.string.the_unpacked_part_of_the_game, plan.image.name)
            else str(R.string.the_unpacked_part_of_the_game_2, plan.image.name)) + when {
                plan.replace == DmgInstaller.Replace.NONE -> ""
                plan.dest.exists() -> "\n\n" + str(R.string.the_installed_version_stays_as_it)
                else -> "\n\n" + str(R.string.the_old_version_has_been_deleted)
            })
            .setPositiveButton(str(R.string.cancel_and_delete)) { _, _ ->
                // Red at once: the card says what is happening while the worker stops and the files go.
                DmgInstallJob.discarding = name
                DmgInstallJob.requestPause()
                onLibraryChanged()
                val app = activity.applicationContext
                Thread({
                    try {
                        while (DmgInstallJob.running) Thread.sleep(100)
                        DmgInstallJob.installer(app).abandon()
                        DmgInstallJob.error = null
                    } finally {
                        DmgInstallJob.discarding = null
                        DmgInstallJob.listener?.invoke()
                    }
                }, "mlr-dmg-cancel").start()
            }
            .setNegativeButton(str(R.string.keep_installing), null)
            .show()
    }

    /**
     * Called at every change of the installation: the screen stays on while it works, a finished one is taken into the
     * library, and an end that leaves no card to say it on (a failure with nothing to continue, a remark about a
     * finished installation) is said in a window, once.
     */
    fun settle() {
        val job = DmgInstallJob
        if (job.running || StoreJob.active != null) activity.window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        else activity.window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        job.finished?.let {
            job.finished = null
            val name = it.name.removeSuffix(".app")
            Toast.makeText(activity, str(R.string.installed_3, name), Toast.LENGTH_LONG).show()
            activity.window.decorView.post { onLibraryChanged() }
        }
        if (job.running || job.discarding != null || activity.isFinishing || activity.isDestroyed) return
        val error = job.error
        val notice = job.notice
        if (error != null && item() == null) {
            job.error = null
            problem(str(R.string.installation_failed), error)
        } else if (error == null && notice != null) {
            job.notice = null
            problem(str(R.string.installed_with_a_remark), notice)
        }
    }
}
