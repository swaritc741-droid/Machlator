package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.widget.ScrollView
import android.widget.TextView
import java.io.File

/** Everything there is to know of a game: how well it runs, where it lies, what it is. From the library and its own page. */
class GameDetails(private val activity: Activity) {
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    private fun verdictLong(e: GameEntry): String = when (e.verdict()) {
        GameEntry.Verdict.SUPPORTED -> str(R.string.supported_the_game_was_checked_and) +
            (if (GameLibrary.isNativeGpu(e)) str(R.string.cpu_gpu_native_its_vulkan_goes) else "")
        GameEntry.Verdict.TRY -> str(R.string.experimental_the_game_is_not_checked) + if (e.intelOnly) ". " + str(R.string.intel_note) else ""
        GameEntry.Verdict.BROKEN -> str(R.string.will_not_run)
        GameEntry.Verdict.MISSING -> if (e.driveAway()) str(R.string.the_drive_with_this_game_is)
            else str(R.string.the_game_s_folder_is_not)
    }

    /** [games]: the library, for the game's further programs. [onChanged]: their tiles were shown or hidden. */
    fun show(e: GameEntry, games: List<GameEntry>, onChanged: () -> Unit) {
        // The game's further programs (bundles under it in the same installation): named here, with their tiles on
        // the player's word.
        val partIds = GameLibrary.partsOf(games).filterValues { it == e.id }.keys
        val partNames = games.filter { it.id in partIds }
            .map { GameLibrary.bundleLabel(it.appDir, it.installDir).ifEmpty { it.name } }.sorted()
        val partsShown = GameLibrary.showsParts(activity, e.id)
        val chosenAtStart = GameLibrary.programsBeside(activity, e, games).isNotEmpty()
        fun text(cache: String): String = listOf(
            str(R.string.status) to (verdictLong(e) + if (e.problem.isNotEmpty()) "\n${e.shownProblem()}" else ""),
            str(R.string.profile) to e.profileId.ifEmpty { str(R.string.none) },
            str(R.string.bundle_id) to e.bundleId,
            str(R.string.version) to e.version.ifEmpty { "?" },
            str(R.string.engine) to e.engine.ifEmpty { str(R.string.not_recognised) },
            str(R.string.store_2) to e.store.ifEmpty { str(R.string.not_recognised) },
            str(R.string.architecture) to e.arch,
            str(R.string.executable) to "${File(e.exePath).name} (${sizeText(e.exeSize)})",
            ".app" to e.appDir,
            str(R.string.game_folder) to e.dataRoot,
        ).plus(if (e.isNet) listOf(str(R.string.runs_from_a_pc) to
            ((NetHosts.find(activity, e.netHost)?.let { "${it.name} (${it.addr})" } ?: e.netHost) +
                "\n" + e.netRoot + (if (e.netBase.isEmpty()) "" else "/" + e.netBase))) else emptyList())
            .plus(if (partNames.isEmpty()) emptyList() else listOf(
                str(R.string.other_programs_of_this_game) to
                    (partNames.joinToString(listComma()) + "\n" + if (partsShown) str(R.string.each_has_a_tile_of_its)
                    else if (chosenAtStart) str(R.string.chosen_in_what_to_start) else str(R.string.the_game_starts_them_from_its))))
            .plus(str(R.string.machlator_s_data_for_this_game) to cache)
            .joinToString("\n\n") { (k, v) -> "$k\n$v" }

        val body = TextView(activity).apply {
            text = text(str(R.string.counting))
            textSize = 13f
            setLineSpacing(0f, 1.1f)
            setTextIsSelectable(true)
            setPadding(dp(24), dp(12), dp(24), dp(12))
        }
        val dialog = AlertDialog.Builder(activity)
            .setTitle(e.name)
            .setView(ScrollView(activity).apply { addView(body) })
            .setPositiveButton(str(android.R.string.ok), null)
            .apply {
                if (partNames.isNotEmpty()) {
                    setNeutralButton(if (partsShown) str(R.string.hide_their_tiles)
                        else str(R.string.show_their_tiles)) { _, _ ->
                        GameLibrary.setShowsParts(activity, e.id, !partsShown)
                        onChanged()
                    }
                }
            }
            .show()
        // Settings and caches of this game in the app's storage (thousands of shader files: summed off the UI thread).
        Thread {
            val dir = GameLibrary.gameDir(activity.applicationContext, e.id)
            val bytes = dir.walkTopDown().filter { it.isFile }.sumOf { it.length() }
            activity.runOnUiThread {
                if (dialog.isShowing) body.text = text(sizeText(bytes))
            }
        }.start()
    }
}
