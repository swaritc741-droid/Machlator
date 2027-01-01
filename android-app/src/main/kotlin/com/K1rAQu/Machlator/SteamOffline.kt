package com.K1rAQu.Machlator

import java.io.File
import java.io.IOException
import java.nio.file.FileVisitResult
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.SimpleFileVisitor
import java.nio.file.attribute.BasicFileAttributes
import java.util.Locale

/**
 * What a game that starts without Steam's client (the setting "Steam DRM-free") is told about the player. Android-free,
 * tested on the PC (tests/test_library).
 */
object SteamOffline {
    /** The Steam ID such a game got up to 0.6.51, whoever played; the runtime's own when it is given none. */
    const val OWN_ID = 76561198000000001L

    /**
     * The Steam ID for the game with [dataDir]. Games name the folder of their saves after it (No Man's Sky: st_<id>; Slay
     * the Spire 2: steam/<id>), so with the [account] signed in to the launcher the saves are those of Steam mode. But the
     * saves a player already has must be found again:
     *  - a game that has saves under [OWN_ID] keeps that one, unless an account was noted and saves of that account or
     *    of the signed-in one are there too;
     *  - signed out (null), the account used last for this game stays, kept in [dataDir].
     */
    fun steamId(dataDir: File, account: Long?): Long {
        val file = File(dataDir, "steam_offline_id")
        val kept = runCatching { file.readText().trim().toLong() }.getOrNull()?.takeIf { it > 0 && it != OWN_ID }
        val home = File(dataDir, "home")
        if (hasFilesOf(home, OWN_ID)) {
            val accounts = listOfNotNull(kept, account).distinct()
            if (kept == null || accounts.none { hasFilesOf(home, it) }) return OWN_ID
        }
        if (account == null) return kept ?: OWN_ID
        if (kept != account) runCatching { file.writeText(account.toString()) }
        return account
    }

    private val PASSED_OVER = setOf("shader_cache", "cache", "caches", ".cache", "tmp", "logs")

    /**
     * Whether a file below [home] has [id] in its name or in a folder's: the whole number, its lower half (the account's
     * number) or the whole one in hexadecimal. A folder without files is no save.
     */
    fun hasFilesOf(home: File, id: Long): Boolean {
        val numbers = listOf(id.toString(), (id and 0xffffffffL).toString()).joinToString("|")
        val name = Regex("(?<![0-9])(?:$numbers)(?![0-9])|(?<![0-9a-f])0*${id.toString(16)}(?![0-9a-f])", RegexOption.IGNORE_CASE)
        val root = home.toPath()
        var found = false
        runCatching {
            Files.walkFileTree(root, object : SimpleFileVisitor<Path>() {
                override fun preVisitDirectory(dir: Path, attrs: BasicFileAttributes) =
                    if (dir != root && dir.fileName.toString().lowercase(Locale.ROOT) in PASSED_OVER) FileVisitResult.SKIP_SUBTREE else FileVisitResult.CONTINUE

                override fun visitFile(file: Path, attrs: BasicFileAttributes): FileVisitResult {
                    found = root.relativize(file).any { name.containsMatchIn(it.toString()) }
                    return if (found) FileVisitResult.TERMINATE else FileVisitResult.CONTINUE
                }

                override fun visitFileFailed(file: Path, e: IOException) = FileVisitResult.CONTINUE
                override fun postVisitDirectory(dir: Path, e: IOException?) = FileVisitResult.CONTINUE
            })
        }
        return found
    }

    /** Steam's name of a language; "english" for one Steam does not have. */
    fun language(locale: Locale): String {
        val country = locale.country.uppercase(Locale.ROOT)
        return when (locale.language) {
            "ar" -> "arabic"; "bg" -> "bulgarian"; "cs" -> "czech"; "da" -> "danish"; "de" -> "german"; "el" -> "greek"; "fi" -> "finnish"
            "fr" -> "french"; "hu" -> "hungarian"; "id", "in" -> "indonesian"; "it" -> "italian"; "ja" -> "japanese"; "ko" -> "koreana"
            "nb", "nn", "no" -> "norwegian"; "nl" -> "dutch"; "pl" -> "polish"; "ro" -> "romanian"; "ru" -> "russian"; "sv" -> "swedish"
            "th" -> "thai"; "tr" -> "turkish"; "uk" -> "ukrainian"; "vi" -> "vietnamese"
            "es" -> if (country == "ES" || country.isEmpty()) "spanish" else "latam"
            "pt" -> if (country == "BR") "brazilian" else "portuguese"
            "zh" -> if (locale.script == "Hant" || country in setOf("TW", "HK", "MO")) "tchinese" else "schinese"
            else -> "english"
        }
    }
}
