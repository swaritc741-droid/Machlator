package com.K1rAQu.Machlator

import android.content.Context
import java.io.File

/**
 * The games NxNative made ([NxNativeFiles]) as games of the library: each gets its tile by itself, its icon, and NxNative's
 * engine before it starts. Up to 0.6.28 such a game came into the list only when NxNative started it, filed as a part of
 * NxNative's own installation, and parts have no tile ([LibraryIds.partsOf]).
 */
object NxNativeGames {
    /** [GameEntry.installedBy] of these games; [GameEntry.installDir] is the folder NxNative made for the game. */
    const val STORE = "nxnative"
    private const val KEY_REMOVED = "nxnative_removed"
    private const val KEY_ENGINE = "nxnative_engine"

    private fun prefs(ctx: Context) = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)

    fun isOne(e: GameEntry): Boolean = e.installedBy == STORE

    /** A game taken out of the library, as it was made then: made again by NxNative it is a new one and shows again. */
    private fun mark(app: File): String = "${app.absolutePath}|${File(app, "Contents/Info.plist").lastModified()}"

    /** The player took the game out of the library and left its files: it does not come back by itself. */
    fun noteRemoved(ctx: Context, e: GameEntry) {
        if (isOne(e)) prefs(ctx).let { p -> p.edit().putStringSet(KEY_REMOVED, p.getStringSet(KEY_REMOVED, null).orEmpty() + mark(File(e.appDir))).apply() }
    }

    fun noteAdded(ctx: Context, app: File) {
        val p = prefs(ctx)
        val removed = p.getStringSet(KEY_REMOVED, null).orEmpty()
        if (mark(app) in removed) p.edit().putStringSet(KEY_REMOVED, removed - mark(app)).apply()
    }

    /** Looks for games made since the last look, and files those of earlier versions as what they are. Off the UI thread. */
    fun sync(ctx: Context) {
        val listed = GameLibrary.load(ctx).filter { !it.isNet }
        val dirs = (listed.filter { it.bundleId == NxNativeFiles.APP_ID }.mapNotNull { NxNativeFiles.gamesDir(File(it.appDir)) } +
            listed.filter { isOne(it) }.mapNotNull { File(it.installDir).parentFile }).distinctBy { it.path }
        if (dirs.isEmpty()) return
        val removed = prefs(ctx).getStringSet(KEY_REMOVED, null).orEmpty()
        for (app in dirs.flatMap { NxNativeFiles.games(it) }) {
            val e = listed.firstOrNull { File(it.appDir).absolutePath == app.absolutePath }
            if (e == null && mark(app) in removed) continue
            if (e != null && isOne(e) && (GameLibrary.iconFile(ctx, e.id).isFile || NxNativeFiles.icon(app) == null)) continue
            val b = MacBundles.inspect(app) ?: continue
            // A copy of the same game packed on a computer keeps its own tile; one that is gone gives its place and settings.
            val added = GameLibrary.add(ctx, b, beside = listed.map { File(it.appDir) }.filter { it.isDirectory })
            StoreLog.i("MLR_STORE", "library: ${app.path}, made by NxNative: ${if (e == null) "added as ${added.id}" else "listed as a game of its own"}")
        }
    }

    private fun nxNative(ctx: Context, app: File): File? = GameLibrary.load(ctx)
        .filter { it.bundleId == NxNativeFiles.APP_ID && !it.isNet }.map { File(it.appDir) }.firstOrNull { NxNativeFiles.hasEngine(it) }
        ?: NxNativeFiles.toldNxNative(app)

    /** Before a start: null, or why the game cannot start, for the player. Off the UI thread. */
    fun ready(ctx: Context, e: GameEntry): String? {
        val app = File(e.appDir)
        val p = ctx.getSharedPreferences(GameLibrary.prefsName(e.id), Context.MODE_PRIVATE)
        val nx = nxNative(ctx, app)
        val trouble = NxNativeFiles.ready(app, nx, p.getString(KEY_ENGINE, null)) { p.edit().putString(KEY_ENGINE, it).apply() } ?: return null
        StoreLog.i("MLR_STORE", "library: ${app.path} is not started: $trouble, NxNative at $nx")
        return str(when (trouble) {
            NxNativeFiles.Trouble.NO_NXNATIVE -> R.string.nxnative_is_not_installed
            NxNativeFiles.Trouble.NO_ENGINE_COPY -> R.string.nxnative_engine_not_copied
            NxNativeFiles.Trouble.NOT_WRITABLE -> R.string.nxnative_game_not_writable
        })
    }
}
