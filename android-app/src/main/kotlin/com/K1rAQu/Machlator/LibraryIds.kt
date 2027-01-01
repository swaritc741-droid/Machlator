package com.K1rAQu.Machlator

/**
 * The library's key of a game ([GameEntry.id]). It is the bundle's CFBundleIdentifier; a further bundle with the same
 * identifier that stays beside the first gets the identifier, [TAG] and the name of the folder that holds its .app
 * ("com.Hinterland.The-Long-Dark~episode5"). The game's settings, caches and saves are filed under the key, so each
 * such bundle has its own.
 *
 * Up to 0.3.58 the key was the identifier alone, and adding a bundle took every entry with that identifier out of the
 * list. The Long Dark from Steam with its WINTERMUTE add-on is three bundles in one folder, two of them with one
 * identifier (tld.app, the survival game, and tld_dlc/episode5/tld.app): the second took the place of the first, and
 * the survival game had no tile (issue 13, 2026-12-13). The same happened to a game that asked for another app of its
 * own with its identifier ([Relaunch]): the app it asked for took its tile.
 *
 * Android-free (tests/test_library runs it on the PC). Nothing here touches a game's files.
 */
object LibraryIds {
    /** Stands between the identifier and the folder's name. Not a character of a CFBundleIdentifier. */
    const val TAG = '~'

    /** The CFBundleIdentifier of the bundle a key stands for. */
    fun bundleIdOf(id: String): String = id.substringBefore(TAG)

    private val STORE_END = Regex("(?:[.-](?:epic|egs|gog|mas)|[.-]?(?:steam|macappstore|appstore))$", RegexOption.IGNORE_CASE)

    /**
     * The identifier without a store's name at its end: many games have one for each store, and Lies of P's changed with an
     * update ("com.neowiz.game.lop", later "com.neowiz.game.lop.steam"). For what is known of a game in any of its copies.
     */
    fun withoutStore(bundleId: String): String = STORE_END.replace(bundleId, "").ifEmpty { bundleId }

    /** What of a library entry the decision needs. */
    class Rec(val id: String, val appDir: String)

    private fun norm(p: String): String = p.trimEnd('/')

    /** The name of the folder that holds the .app, in the characters a key keeps as a file name ([GameLibrary.safeId]). */
    fun tagOf(appDir: String): String {
        val folder = norm(appDir).substringBeforeLast('/', "").substringAfterLast('/')
        return folder.map { if (it.isLetterOrDigit() || it == '.' || it == '-' || it == '_') it else '_' }.joinToString("").ifEmpty { "2" }
    }

    /**
     * The key for the bundle [bundleId] at [appDir], added to a list that holds [entries]. An entry that has this key
     * already is the one the bundle replaces; no other entry goes.
     *
     * [beside]: the .app folders that belong with this one (the bundles of one installation, of one folder the player
     * chose, or the app that asked for this one). An entry of the same identifier at one of them stays, and the bundle
     * gets a key of its own. An entry of the same identifier anywhere else is the same game in another place (moved,
     * or a second copy): as before, the bundle takes its place and its key, so its settings and saves stay with it.
     */
    fun keyFor(entries: List<Rec>, bundleId: String, appDir: String, beside: Collection<String> = emptyList()): String {
        val path = norm(appDir)
        val same = entries.filter { bundleIdOf(it.id) == bundleId }
        same.firstOrNull { norm(it.appDir) == path }?.let { return it.id }
        val stay = beside.map { norm(it) }.toSet()
        val elsewhere = same.filter { norm(it.appDir) !in stay }
        val tagged = "$bundleId$TAG${tagOf(path)}"
        if (elsewhere.isNotEmpty()) {
            // Of several (a moved installation of several bundles): the one this bundle's own key names, then the plain one.
            return (elsewhere.firstOrNull { it.id == tagged } ?: elsewhere.firstOrNull { it.id == bundleId } ?: elsewhere.first()).id
        }
        if (same.none { it.id == bundleId }) return bundleId
        var id = tagged
        var n = 2
        while (entries.any { it.id == id }) id = "$tagged-${n++}"
        return id
    }

    /**
     * What of a library entry [partsOf] needs: its key, its .app and the folder its installation made ("" for none).
     * [store]: the store and its id of the game ("" when no store installed it). [native]: runs without translation.
     * [fits]: nothing is known that keeps it from starting.
     */
    class Tile(val id: String, val appDir: String, val installDir: String, val store: String = "", val native: Boolean = true,
               val fits: Boolean = true)

    private val HELPER = Regex("launcher|easy.?anti.?cheat|battl.?eye|[_ -]eac$|_be$|server|config|settings|setup|install|crash|report|" +
        "updat|editor|benchmark|diagnos|helper|bootstrap", RegexOption.IGNORE_CASE)

    /** Whether a program beside a game looks like a tool of it (its launcher, its copy for an anti-cheat), by its name. */
    fun isHelper(appDir: String): Boolean = HELPER.containsMatchIn(norm(appDir).substringAfterLast('/').removeSuffix(".app"))

    /** Of the programs side by side in one installation, the game: no tool, one that can start, one made for ARM, the short name. */
    private fun gameOf(top: List<Tile>): Tile = top.minWith(compareBy({ isHelper(it.appDir) }, { !it.fits }, { !it.native },
        { norm(it.appDir).substringAfterLast('/').length }, { it.appDir.lowercase() }))

    /**
     * The entries that are further programs of a game and not games of their own, each with the key of its game:
     * the bundles in sub-folders of an installation whose folder holds exactly one bundle at its top. The Long Dark
     * from Steam is "tld.app" with "tld_dlc/episode5/tld.app" and "tld_dlc/wintermute/tld.app" under it: the game at
     * the top starts the other two from its own menu (and they start it), and Steam itself offers only "tld.app" to
     * start. The library showed three tiles for it up to 0.3.64.
     *
     * Several bundles side by side at the top are one game too when one download of a store brought them: 7 Days to Die from
     * Steam is "7DaysToDie.app", "7DaysToDie_EAC.app" and "7dLauncher.app", three tiles up to 0.6.68. One of them stands for
     * the game ([gameOf]), and the others are chosen in its settings.
     *
     * An installation with no bundle at its top (only an add-on was downloaded), and one of several that no store made, has
     * no such entries: every tile stays. Games the player added from a folder have no installation folder and are never parts.
     */
    fun partsOf(entries: List<Tile>): Map<String, String> {
        val out = HashMap<String, String>()
        for ((dir, group) in entries.filter { it.installDir.isNotEmpty() }.groupBy { norm(it.installDir) }) {
            if (group.size < 2) continue
            val top = group.filter { norm(it.appDir).substringBeforeLast('/', "") == dir }
            if (top.isEmpty() || (top.size > 1 && (top[0].store.isEmpty() || group.any { it.store != top[0].store }))) continue
            val game = gameOf(top)
            for (e in group) if (e.id != game.id) out[e.id] = game.id
        }
        return out
    }
}
