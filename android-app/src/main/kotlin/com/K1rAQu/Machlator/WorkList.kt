package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.RectF
import android.view.View
import android.view.WindowManager
import android.widget.Toast
import java.util.Locale

/**
 * Something being done to a game: a download from a store, an installation from a disk image, a deletion. The library's
 * tiles and the Downloads page draw all of them from this.
 */
class Work(
    val key: String,
    val name: String,
    val kind: Kind,
    val stage: Stage,
    val icon: Bitmap?,
    /** The store's picture: its name in the cache and where it may be had from. */
    val art: Pair<String, List<String>>?,
    /** 0..1; asked again while the views stay ([signature] unchanged). */
    val share: () -> Float,
    /** Done and all, in bytes; (0, 0) when not known. */
    val bytes: () -> Pair<Long, Long>,
    /** Bytes a second. */
    val speed: () -> Long,
    /** One short line for a tile. */
    val status: () -> String,
    /** All there is to say, for the Downloads page. */
    val detail: () -> String,
    val tap: () -> Unit,
    val actions: List<Action>,
    /** The library's game this is about (a deletion takes that game's place). */
    val gameId: String? = null,
    more: String = "",
) {
    enum class Kind { DOWNLOAD, IMAGE, DELETE }
    /** WAITING: goes on by itself (Wi-Fi, the store's servers); PAUSED and FAILED wait for the player. */
    enum class Stage { RUNNING, QUEUED, WAITING, PAUSED, FAILED }
    class Action(val icon: Icon, val label: String, val cancels: Boolean = false, val run: () -> Unit)

    /** While this stays the same the views stay too and only the numbers in them move. */
    val signature: String = "$key:$stage:${actions.joinToString("") { it.icon.name }}:$more"
}

/** What ended since the launcher was started: the Downloads page lists it under "Done". */
object Finished {
    /** [note]: a remark the player should read, "" for none. [ok]: the game is there. */
    class Item(val name: String, val gameId: String?, val note: String = "", val ok: Boolean = true)

    @Volatile var items: List<Item> = emptyList(); private set

    @Synchronized
    fun add(item: Item) { items = (listOf(item) + items.filter { it.gameId == null || it.gameId != item.gameId }).take(20) }

    fun clear() { items = emptyList() }
}

/** A thin rounded bar: [share] of it in [color] over a quiet track. */
class WorkBar(ctx: Context, private val color: Int, private val track: Int = Ui.alpha(color, 0x33)) : View(ctx) {
    var share = 0f
        set(v) { if (field != v) { field = v; invalidate() } }
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rect = RectF()
    override fun onDraw(canvas: Canvas) {
        val r = height / 2f
        paint.color = track
        rect.set(0f, 0f, width.toFloat(), height.toFloat())
        canvas.drawRoundRect(rect, r, r, paint)
        val w = width * share.coerceIn(0f, 1f)
        if (w > 0f) {
            paint.color = color
            rect.set(0f, 0f, maxOf(w, height.toFloat()), height.toFloat())
            canvas.drawRoundRect(rect, r, r, paint)
        }
    }
}

/**
 * All the work at hand, gathered from where it is done: [StoreJob] (downloads, cancelled downloads being cleaned up),
 * [DmgInstallUi] (a disk image) and [GameRemoval] (deletions); and what the player can do about each.
 */
class WorkList(private val activity: Activity, private val dmgUi: DmgInstallUi, private val onStateChange: () -> Unit) {
    private fun gb(bytes: Long): String = String.format(Locale.US, "%.1f", bytes / (1024.0 * 1024 * 1024)) + str(R.string.gb)
    private fun mb(bytes: Long): String = String.format(Locale.US, "%.1f", bytes / (1024.0 * 1024)) + str(R.string.mb_2)
    private fun alive() = !activity.isFinishing && !activity.isDestroyed

    /** Called on the UI thread when a download came, went, changed its state or advanced. */
    var onJobs: (() -> Unit)? = null

    fun attach() {
        StoreJob.load(activity)
        StoreJob.onChange = { activity.runOnUiThread { if (alive()) { keepScreen(); onStateChange(); onJobs?.invoke() } } }
        StoreJob.onProgress = { activity.runOnUiThread { if (alive()) { keepScreen(); onJobs?.invoke() } } }
        keepScreen()
        onJobs?.invoke()
    }

    fun detach() {
        StoreJob.onChange = null
        StoreJob.onProgress = null
    }

    /** The screen stays on while a download runs and the launcher is in front. */
    private fun keepScreen() {
        if (StoreJob.active != null || DmgInstallJob.running) activity.window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        else activity.window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    }

    /**
     * [games]: the library. A download whose folder holds one of them (an update, a repair, add-ons) takes that game's
     * place; up to 0.5.56 it was not listed at all.
     */
    fun items(games: List<GameEntry>): List<Work> {
        val parts = GameLibrary.hiddenParts(activity, games)
        fun inside(j: StoreJob.Job): GameEntry? = games.filter { StoreDownload.holdsInstalled(j.dest, listOf(it.appDir)) }
            .let { there -> there.firstOrNull { it.id !in parts } ?: there.firstOrNull() }
        val out = ArrayList<Work>()
        val firstQueued = StoreJob.jobs.firstOrNull { it.state == StoreJob.State.QUEUED }
        for (j in StoreJob.jobs) out += of(j, first = j === firstQueued, installed = inside(j))
        dmgUi.item()?.let { i -> out += of(i, i.plan?.dest?.absolutePath?.let { p -> games.firstOrNull { it.appDir == p } }) }
        for (c in StoreJob.cleanups) out += deletion("clean:" + c.key, c.name, null, null, { c.share }) {
            str(R.string.deleting_the_downloaded_files) + if (c.total > 0) " · ${(c.share * 100).toInt()}%" else "…"
        }
        for (j in GameRemoval.jobs.values) out += deletion("rm:" + j.path, j.name, j.icon, j.entryId, { j.share }) {
            val pct = "${(j.share * 100).toInt()}%"
            str(R.string.deleting) + if (j.total > 0) "${sizeText(j.done)} / ${sizeText(j.total)} · $pct" else pct
        }
        return out
    }

    private fun deletion(key: String, name: String, icon: Bitmap?, gameId: String?, share: () -> Float, status: () -> String) =
        Work(key, name, Work.Kind.DELETE, Work.Stage.RUNNING, icon, null, share, { 0L to 0L }, { 0L }, status, status,
            { Toast.makeText(activity, str(R.string.is_being_deleted, name), Toast.LENGTH_SHORT).show() }, emptyList(), gameId)

    /** [installed]: the library's game that is in the place this installs into. */
    private fun of(i: DmgInstallUi.Item, installed: GameEntry?): Work {
        val stage = when {
            i.running -> Work.Stage.RUNNING
            i.failed -> Work.Stage.FAILED
            else -> Work.Stage.PAUSED
        }
        val actions = ArrayList<Work.Action>()
        if (!i.removing) {
            if (i.running && !DmgInstallJob.pausing) actions += Work.Action(Icon.PAUSE, str(R.string.pause)) { dmgUi.tapped(i) }
            if (!i.running) actions += Work.Action(if (i.failed) Icon.REFRESH else Icon.PLAY,
                str(if (i.failed) R.string.try_again else R.string.continue_text)) { dmgUi.tapped(i) }
            if (i.plan != null) actions += Work.Action(if (i.running) Icon.CLOSE else Icon.TRASH,
                str(if (i.update) R.string.cancel_the_update else R.string.cancel_the_installation), cancels = true) { dmgUi.cancel(i) }
        }
        return Work(i.key, installed?.name ?: i.name, if (i.removing) Work.Kind.DELETE else Work.Kind.IMAGE, if (i.removing) Work.Stage.RUNNING else stage,
            installed?.let { GameIcons.get(activity, it.id) }, null,
            { dmgUi.share(i) }, { if (i.running) DmgInstallJob.done to DmgInstallJob.total else i.done to i.total }, { 0L },
            { dmgUi.status(i) }, { dmgUi.status(i) }, { dmgUi.tapped(i) }, actions, installed?.id,
            more = "${DmgInstallJob.pausing}")
    }

    /** [installed]: the game the folder already holds, so this is its update. */
    private fun of(j: StoreJob.Job, first: Boolean, installed: GameEntry?): Work {
        val stage = when (j.state) {
            StoreJob.State.RUNNING, StoreJob.State.PREPARING -> Work.Stage.RUNNING
            StoreJob.State.QUEUED -> Work.Stage.QUEUED
            StoreJob.State.PAUSED -> if (j.waitWifi || j.retryAt != 0L) Work.Stage.WAITING else Work.Stage.PAUSED
            StoreJob.State.FAILED -> Work.Stage.FAILED
        }
        val actions = ArrayList<Work.Action>()
        if (!j.discarding) {
            when (stage) {
                Work.Stage.RUNNING -> if (!j.stopping) actions += Work.Action(Icon.PAUSE, str(R.string.pause)) { StoreJob.pause(activity, j) }
                Work.Stage.QUEUED -> if (!first) actions += Work.Action(Icon.UP, str(R.string.download_sooner)) { StoreJob.sooner(activity, j) }
                Work.Stage.FAILED -> actions += Work.Action(Icon.REFRESH, str(R.string.try_again)) { resume(j) }
                else -> actions += Work.Action(Icon.PLAY, str(R.string.continue_text)) { resume(j) }
            }
            val atRest = stage == Work.Stage.PAUSED || stage == Work.Stage.FAILED
            actions += if (installed != null) Work.Action(Icon.CLOSE, str(R.string.cancel_the_update), cancels = true) { cancelUpdate(j) }
                else Work.Action(if (atRest) Icon.TRASH else Icon.CLOSE, str(R.string.cancel_the_installation), cancels = true) { cancel(j) }
        }
        // A cancelled download turns red at once, like a deletion: that is what it is from this moment on.
        return Work("dl:${j.store}_${j.id}", installed?.name ?: j.name, if (j.discarding && installed == null) Work.Kind.DELETE else Work.Kind.DOWNLOAD, stage,
            installed?.let { GameIcons.get(activity, it.id) }, art(j),
            { j.share }, { j.done to j.total }, { if (j.state == StoreJob.State.RUNNING) j.speed else 0L },
            { shortStatus(j, installed != null) }, { detail(j) }, { toggle(j) }, actions, installed?.id,
            more = "${j.state}:${j.stopping}:${j.discarding}:${j.error ?: ""}:${j.pauseNote ?: ""}")
    }

    /** The store's pictures of the game a download brings (none when the store's list is not loaded). */
    private fun art(j: StoreJob.Job): Pair<String, List<String>>? {
        val urls = when (j.store) {
            "steam" -> listOfNotNull(j.id.takeIf { it.all(Char::isDigit) }?.let { Covers.steamTall(it) },
                SteamStore.games.firstOrNull { it.appId.toString() == j.id }?.pictureUrl)
            "gog" -> listOfNotNull(GogStore.games.firstOrNull { it.id == j.id }?.pictureUrl)
            "epic" -> EpicStore.games.firstOrNull { it.appName == j.id }?.pictureUrls.orEmpty()
            else -> emptyList()
        }
        return if (urls.isEmpty()) null else "${j.store}_${j.id}" to urls
    }

    private fun percent(j: StoreJob.Job) = "${(j.share * 100).toInt()}%"
    private fun amount(j: StoreJob.Job) = if (j.total > 0) "${gb(j.done)} / ${gb(j.total)} · ${percent(j)}" else ""

    private fun shortStatus(j: StoreJob.Job, update: Boolean): String {
        val amount = amount(j)
        if (j.discarding) return str(R.string.cancelling)
        if (j.stopping) return str(R.string.pausing)
        return when (j.state) {
            StoreJob.State.QUEUED -> str(R.string.waiting_its_turn)
            StoreJob.State.PREPARING -> str(R.string.preparing)
            StoreJob.State.RUNNING -> when (j.phase) {
                StoreDownload.PHASE_VERIFY -> str(R.string.checking_files) + percent(j)
                StoreDownload.PHASE_ADOPT -> str(R.string.checking_downloaded_files)
                else -> str(if (update) R.string.updating_2 else R.string.installing_2) + percent(j)
            }
            StoreJob.State.PAUSED -> when {
                j.waitWifi -> str(R.string.waiting_for_wi_fi)
                j.retryAt != 0L -> str(R.string.waiting_for_the_store)
                else -> str(R.string.paused) + if (amount.isEmpty()) "" else " · ${percent(j)}"
            }
            StoreJob.State.FAILED -> str(R.string.stopped)
        }
    }

    private fun detail(j: StoreJob.Job): String {
        val amount = amount(j)
        val tail = if (amount.isEmpty()) "" else " · $amount"
        if (j.discarding) return str(R.string.cancelling)
        if (j.stopping) return str(R.string.pausing)
        return when (j.state) {
            // The section says that it waits its turn.
            StoreJob.State.QUEUED -> if (j.total <= 0) str(R.string.waiting_its_turn) else if (j.done > 0) amount else gb(j.total)
            StoreJob.State.PREPARING -> str(R.string.reading_the_file_lists)
            StoreJob.State.RUNNING -> when (j.phase) {
                StoreDownload.PHASE_VERIFY -> str(R.string.checking_the_files) + percent(j)
                StoreDownload.PHASE_ADOPT -> str(R.string.checking_already_downloaded_files_of, j.checkDone, j.checkTotal)
                else -> amount + (j.note?.let { "\n$it" } ?: ((if (j.speed > 0) " · ${mb(j.speed)}" + str(R.string.s) else "") + eta(j)))
            }
            StoreJob.State.PAUSED -> when {
                j.waitWifi -> str(R.string.waiting_for_wi_fi) + tail
                j.retryAt != 0L -> str(R.string.waiting_for_the_store_s_servers) +
                    java.text.SimpleDateFormat("HH:mm", Locale.getDefault()).format(java.util.Date(j.retryAt)) + tail
                else -> str(R.string.paused) + tail + (j.pauseNote?.let { "\n$it" } ?: "")
            }
            StoreJob.State.FAILED -> str(R.string.stopped_2) + (j.error ?: "?")
        }
    }

    private fun eta(j: StoreJob.Job): String {
        val left = j.total - j.done
        if (j.speed <= 0 || left <= 0) return ""
        val min = left / j.speed / 60
        return " · " + if (min >= 60) str(R.string.h_min_left, min / 60, min % 60) else str(R.string.min_left, min + 1)
    }

    /**
     * On a mobile or metered network that is not allowed the player is asked first; waiting is resuming too (the
     * download then waits for Wi-Fi by itself).
     */
    private fun resume(j: StoreJob.Job) =
        StoreNet.gate(activity, j.name, go = { StoreJob.resume(activity, j) }, waitForWifi = { StoreJob.resume(activity, j) })

    /** Pause or go on, from a tile. While a pause or a cancel is under way a tap does nothing (the tile says so). */
    private fun toggle(j: StoreJob.Job) {
        when (DownloadControl.tap(StoreJob.phaseOf(j.state), j.stopping, j.discarding)) {
            DownloadControl.Tap.PAUSE -> StoreJob.pause(activity, j)
            DownloadControl.Tap.RESUME -> resume(j)
            DownloadControl.Tap.NONE -> {}
        }
    }

    fun pauseAll() {
        StoreJob.pauseAll(activity, null)
        dmgUi.item()?.let { if (it.running && !DmgInstallJob.pausing) dmgUi.tapped(it) }
    }

    /** A paused installation from a disk image goes on. */
    fun resumeImage() { dmgUi.item()?.let { if (!it.running && !it.failed && !it.removing) dmgUi.tapped(it) } }

    /** Everything the player paused; what stopped on an error stays: it has to be looked at. */
    fun resumeAll() {
        resumeImage()
        val paused = StoreJob.jobs.filter { it.state == StoreJob.State.PAUSED && !it.waitWifi && it.retryAt == 0L }
        val go = { for (j in paused) StoreJob.resume(activity, j) }
        if (paused.isNotEmpty()) StoreNet.gate(activity, str(R.string.downloads), go = go, waitForWifi = go)
    }

    /**
     * Asks, then removes the download. One at work stops at its next chunk and is then removed with what it
     * downloaded; the page says "Cancelling…" at once.
     */
    private fun cancel(j: StoreJob.Job) {
        when (DownloadControl.cross(StoreJob.phaseOf(j.state), j.discarding)) {
            DownloadControl.Cross.NONE -> return
            DownloadControl.Cross.DISCARD_NOW -> { askDiscard(j); return }
            DownloadControl.Cross.STOP_THEN_DISCARD -> {}
        }
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.cancel_the_installation_2))
            .setMessage(str(R.string.the_download_stops_and_the_files, j.name, j.dest))
            .setPositiveButton(str(R.string.cancel_and_delete)) { _, _ -> StoreJob.cancel(activity, j) }
            .setNegativeButton(str(R.string.keep_downloading), null).show()
    }

    /** The game stays in the library with its files, some of which may be new already. */
    private fun cancelUpdate(j: StoreJob.Job) {
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.cancel_the_update_2))
            .setMessage(str(if (j.touched) R.string.the_update_has_begun else R.string.the_update_has_not_begun, j.name))
            .setPositiveButton(str(R.string.cancel_the_update)) { _, _ -> StoreJob.cancel(activity, j) }
            .setNegativeButton(str(R.string.keep_downloading), null).show()
    }

    private fun askDiscard(j: StoreJob.Job) {
        // A record whose folder holds a game of the library: only the record can go. The game is removed from Games.
        if (StoreJob.holdsInstalledGame(activity, j)) {
            AlertDialog.Builder(activity)
                .setTitle(str(R.string.remove_from_the_list))
                .setMessage(str(R.string.the_game_in_this_folder_is, j.name, j.dest))
                .setPositiveButton(str(R.string.remove_the_record)) { _, _ -> StoreJob.discard(activity, j, deleteFiles = false) }
                .setNegativeButton(str(R.string.cancel), null).show()
            return
        }
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.remove_the_download))
            .setMessage(str(R.string.remove_and_delete_deletes_the_files, j.name, j.dest))
            .setPositiveButton(str(R.string.remove_and_delete)) { _, _ -> StoreJob.discard(activity, j, deleteFiles = true) }
            .setNeutralButton(str(R.string.remove_keep_the_files)) { _, _ -> StoreJob.discard(activity, j, deleteFiles = false) }
            .setNegativeButton(str(R.string.cancel), null).show()
    }
}