package com.K1rAQu.Machlator

import android.content.Context
import java.io.File

/**
 * What the library's games take on the disk. Counting a game means walking tens of thousands of files, so it is done once
 * per version of a game, off the UI thread, and kept.
 */
object GameSizes {
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("game_sizes", Context.MODE_PRIVATE)
    private fun stamp(e: GameEntry) = "${e.version}|${e.exeSize}|${e.exeMtime}|${e.appDir}"

    /** Bytes, or 0 while they are not known. */
    fun get(ctx: Context, e: GameEntry): Long {
        val kept = prefs(ctx).getString(e.id, null) ?: return 0L
        return if (kept.substringAfter(' ') == stamp(e)) kept.substringBefore(' ').toLongOrNull() ?: 0L else 0L
    }

    /** The files of these games changed (an add-on, a repair): counted again at the next look. */
    fun forget(ctx: Context, ids: Collection<String>) {
        if (ids.isNotEmpty()) prefs(ctx).edit().apply { for (id in ids) remove(id) }.apply()
    }

    /** Counts what is not known yet, one game after another. Not on the UI thread. True when something was added. */
    fun measure(ctx: Context, games: List<GameEntry>, stopped: () -> Boolean): Boolean {
        var found = false
        for (e in games) {
            if (stopped()) return found
            if (e.isNet || get(ctx, e) > 0 || !File(e.appDir).isDirectory) continue
            val dir = runCatching { GameRemoval.targetFor(ctx, e, games).dir }.getOrNull() ?: File(e.appDir)
            val bytes = runCatching { GameRemoval.size(dir, stopped).bytes }.getOrDefault(0L)
            if (stopped()) return found
            if (bytes > 0) {
                prefs(ctx).edit().putString(e.id, "$bytes ${stamp(e)}").apply()
                found = true
            }
        }
        return found
    }
}