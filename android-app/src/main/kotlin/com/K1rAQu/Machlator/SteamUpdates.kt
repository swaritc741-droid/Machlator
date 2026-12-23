package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import java.io.File

/**
 * Updates of the games installed from Steam. One game is looked at when its page is opened and before it starts, all of them
 * when the player asks for it (Downloads, or Settings, Steam): the owner's rule, 2026-12-22. Nothing is downloaded without a
 * yes. An update is the same download as an installation, into the game's own folder: what the folder holds already is kept,
 * the rest is fetched ([StoreDownload.run]). So is a change of branch ([switched]).
 */
object SteamUpdates {
    class Update(val appId: Int, /** The library's game. */ val gameId: String, val name: String, val dest: String,
                 /** When the version came out, ms; 0 = Steam does not say. */ val at: Long,
                 /** Names the version. */ val key: String)

    /** What was found, of what is not being updated already. */
    @Volatile var list: List<Update> = emptyList(); internal set
    /** All games are being looked at. */
    @Volatile var checking = false; private set
    /** All of them were looked at, and Steam answered. */
    @Volatile var checked = false; private set
    @Volatile var error: String? = null; private set
    /** Called on any thread. */
    @Volatile var onChange: (() -> Unit)? = null
    /** When a game was looked at last, by app id: opening its page and starting it ask Steam once. */
    private val lookedAt = java.util.concurrent.ConcurrentHashMap<Int, Long>()
    private val looking = java.util.Collections.synchronizedSet(HashSet<Int>())
    private const val FRESH_MS = 10L * 60 * 1000

    private const val KEY_BEFORE_START = "game_updates_before_start"
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("machlator_steam_settings", Context.MODE_PRIVATE)
    private fun log(line: String) = StoreLog.i("MLR_STEAM", line)
    private fun file(ctx: Context, appId: Int) = File(File(ctx.filesDir, "store/builds"), "steam_$appId.txt")

    /** Whether a game is looked at before it starts (and when its page is opened). On by default. */
    fun asksBeforeStart(ctx: Context): Boolean = prefs(ctx).getBoolean(KEY_BEFORE_START, true)
    fun setAsksBeforeStart(ctx: Context, on: Boolean) = prefs(ctx).edit().putBoolean(KEY_BEFORE_START, on).apply()

    fun of(e: GameEntry): Update? = if (e.installedBy != "steam") null else waiting().firstOrNull { it.appId.toString() == e.storeAppId }

    /** Those not in the line of downloads yet. */
    fun waiting(): List<Update> = list.filter { StoreJob.find("steam", "${it.appId}") == null }

    /** The version the player is asked about before the game starts. */
    fun toOffer(ctx: Context, e: GameEntry): Update? = of(e)?.takeIf { prefs(ctx).getString("skip_${it.appId}", "") != it.key }
    /** This version is not offered again; the game's page and Downloads still name it. */
    fun skip(ctx: Context, u: Update) = prefs(ctx).edit().putString("skip_${u.appId}", u.key).apply()

    /** What is known now, in a few words; "" before the first look. */
    fun state(ctx: Context): String {
        val found = waiting().size
        return when {
            !SteamHost.signedIn(ctx) -> str(R.string.signed_out)
            checking -> str(R.string.checking)
            error != null -> str(R.string.no_answer_from_steam)
            found > 0 -> plural(R.plurals.games_can_be_updated, found, found)
            checked -> str(R.string.all_games_are_up_to_date)
            else -> ""
        }
    }

    private fun idOf(e: GameEntry): Int? = if (e.installedBy == "steam") e.storeAppId.toIntOrNull() else null

    /** Steam has not answered about this game yet. */
    fun looking(e: GameEntry): Boolean = idOf(e)?.let { checking || it in looking } ?: false

    /** Asks Steam about one game, unless it was asked a moment ago. Quiet: no answer is no news. */
    fun lookAt(ctx: Context, e: GameEntry) {
        val id = idOf(e) ?: return
        val app = ctx.applicationContext
        if (checking || !asksBeforeStart(app) || StoreNet.metered(app) == null) return
        lookedAt[id]?.let { if (android.os.SystemClock.elapsedRealtime() - it < FRESH_MS) return }
        if (!looking.add(id)) return
        lookedAt[id] = android.os.SystemClock.elapsedRealtime()
        Thread({
            try {
                if (signedIn(app)) {
                    val found = look(app, id)
                    synchronized(this) { list = list.filter { it.appId != id } + found }
                }
            } catch (t: Throwable) {
                log("game updates: ${e.name}: $t")
            } finally {
                looking.remove(id)
                onChange?.invoke()
            }
        }, "mlr-steam-update").start()
    }

    private fun signedIn(app: Context): Boolean {
        SteamStore.load(app)
        StoreJob.load(app)
        return SteamStore.auth == SteamStore.Auth.SIGNED_IN
    }

    /** Asks Steam about every installed game. Nothing when the account is not signed in. */
    fun check(ctx: Context) {
        val app = ctx.applicationContext
        synchronized(this) {
            if (checking) return
            checking = true
        }
        Thread({
            try {
                if (signedIn(app)) {
                    error = null
                    onChange?.invoke()
                    list = look(app)
                    checked = true
                }
            } catch (e: Throwable) {
                log("game updates: $e")
                error = e.message ?: e.toString()
            } finally {
                checking = false
                onChange?.invoke()
            }
        }, "mlr-steam-updates").start()
    }

    /** [only]: this app id and no other. */
    private fun look(app: Context, only: Int? = null): List<Update> {
        val all = GameLibrary.load(app)
        val parts = GameLibrary.hiddenParts(app, all)
        val mine = all.filter { e -> idOf(e).let { it != null && (only == null || it == only) } && e.installDir.isNotEmpty() && File(e.appDir).isDirectory }
            .sortedBy { it.id in parts }.distinctBy { it.storeAppId }
            // Not a game of another account, and not one that is being downloaded.
            .filter { e -> SteamStore.games.any { it.appId.toString() == e.storeAppId } && StoreJob.find("steam", e.storeAppId) == null }
        if (mine.isEmpty()) return emptyList()
        for (e in mine) lookedAt[e.storeAppId.toInt()] = android.os.SystemClock.elapsedRealtime()
        val chosen = mine.associateWith { e -> SteamStore.choiceFor(app, SteamStore.games.first { it.appId.toString() == e.storeAppId }) }
        val fresh = SteamStore.describe(app, mine.map { it.storeAppId.toInt() } + chosen.values.flatMap { c -> c.addOns.map { it.appId } }).associateBy { it.appId }
        val out = ArrayList<Update>()
        for (e in mine) {
            val game = fresh[e.storeAppId.toInt()] ?: continue
            val choice = chosen.getValue(e).let { c -> c.copy(addOns = c.addOns.map { fresh[it.appId] ?: it }) }
            val now = nowOf(game, choice)
            if (now.isEmpty()) continue
            val newer = runCatching { newer(app, e, game, choice, now) }.onFailure { log("game updates: ${e.name}: $it") }.getOrDefault(false)
            if (newer) out += Update(game.appId, e.id, e.name, e.installDir, game.on(choice.branch).publishedAt * 1000, now.joinToString(",") { "${it.id}:${it.manifest}" })
        }
        log("game updates: ${if (only != null) mine[0].name else "${mine.size} games from Steam"} looked at, newer versions: ${out.joinToString { "${it.appId} ${it.name}" }.ifEmpty { "none" }}")
        return out
    }

    private fun nowOf(game: SteamSession.Game, choice: SteamDownload.Choice): List<SteamBuild.Now> = SteamDownload.depotsOf(game, choice).first.map { p ->
        SteamBuild.Now(p.depot.id, p.depot.manifestId, own = p.appId == game.appId && p.depot.dlcAppId == 0 && p.depot.language.let { it.isEmpty() || it == "english" })
    }

    /** Before another branch takes the place of what is installed: which files that is, so that those the other one lacks go. On a worker thread. */
    fun noteFiles(ctx: Context, e: GameEntry, game: SteamSession.Game) {
        val app = ctx.applicationContext
        val choice = SteamStore.choiceFor(app, game)
        runCatching { newer(app, e, game, choice, nowOf(game, choice)) }.onFailure { log("game updates: ${e.name}: $it") }
    }

    private fun newer(app: Context, e: GameEntry, game: SteamSession.Game, choice: SteamDownload.Choice, now: List<SteamBuild.Now>): Boolean {
        val f = file(app, game.appId)
        val known = SteamBuild.read(f)?.takeIf { it.dest == e.installDir }
        // 0.5.57 and 0.5.58 kept some versions without their files: those are written down now.
        if (known != null && (known.files.isNotEmpty() || known.outdated(now))) return known.outdated(now)
        // Installed before 0.5.57, which kept nothing about the version: newer than what came out last, it is that version.
        val installed = File(e.appDir, "Contents/Info.plist").lastModified()
        val depots = now.associate { it.id to it.manifest }
        val late = known != null || choice.branch == SteamSession.PUBLIC && game.publishedAt in 1..(installed / 1000)
        // Otherwise something came out since, maybe only for Windows: the files say.
        val plan = SteamStore.planOf(app, game, choice)
        val same = late || SteamBuild.holds(File(e.installDir), plan.files) { x ->
            val md = java.security.MessageDigest.getInstance("SHA-1")
            x.inputStream().use { i -> val b = ByteArray(1 shl 18); while (true) { val n = i.read(b); if (n <= 0) break; md.update(b, 0, n) } }
            md.digest()
        }
        log("game updates: ${e.name}: ${if (late) "installed after its last version came out" else "looked at"}: its files are ${if (same) "those of the version Steam has now" else "of an older version"}")
        // An older version is kept as "not known which" (0): the files are not looked at again at the next start.
        SteamBuild(e.installDir, if (same) SteamBuild.depotsOf(plan.content) else depots.mapValues { 0L }, plan.refused.toSet(),
            if (same) plan.files.map { it.path } else emptyList()).write(f)
        return !same
    }

    /** A Steam download is complete ([StoreJob]): files of the version before that this one has no more go, and what is there now is kept. */
    fun installed(app: Context, appId: Int, plan: StoreDownload.Plan) {
        val f = file(app, appId)
        val dest = plan.dest.absolutePath
        val paths = plan.files.map { it.path } + plan.links.map { it.path }
        val old = SteamBuild.read(f)?.takeIf { it.dest == dest }?.gone(paths).orEmpty()
        if (old.isNotEmpty()) {
            val n = old.count { p -> StoreDownload.cleanPath(p)?.let { File(plan.dest, it) }?.let { it.isFile && it.delete() } == true }
            for (d in old.mapNotNull { File(it).parent }.distinct().sortedByDescending { it.length }) File(plan.dest, d).let { if (it.list()?.isEmpty() == true) it.delete() }
            log("download: $n files of the version before are not part of this one: removed")
        }
        SteamBuild(dest, SteamBuild.depotsOf(plan.content), plan.refused.toSet(), paths).write(f)
        synchronized(this) { list = list.filter { it.appId != appId } }
    }

    /** What an installed game downloads to be on [branch] instead; null = that branch has the same files for a Mac. */
    fun switched(ctx: Context, e: GameEntry, game: SteamSession.Game, branch: String): Update? {
        val now = SteamStore.choiceFor(ctx, game)
        fun files(c: SteamDownload.Choice) = SteamDownload.depotsOf(game, c).first.map { it.depot.id to it.depot.manifestId }
        val there = files(now.copy(branch = branch))
        if (there.toSet() == files(now).toSet()) return null
        return Update(game.appId, e.id, e.name, e.installDir, game.on(branch).publishedAt * 1000, there.joinToString(",") { "${it.first}:${it.second}" })
    }

    /** Puts the updates in the line of downloads. [before]: just before that; [begun]: they are there (the player may refuse a mobile network). */
    fun begin(activity: Activity, updates: List<Update>, before: () -> Unit = {}, begun: () -> Unit) {
        if (updates.isEmpty()) return
        val go = {
            before()
            for (u in updates) StoreJob.enqueueWaiting(activity, "steam", u.appId.toString(), u.name, File(u.dest))
            begun()
            onChange?.invoke()
        }
        StoreNet.gate(activity, updates.singleOrNull()?.name ?: str(R.string.game_updates), go = { go() }, waitForWifi = { go() })
    }
}
