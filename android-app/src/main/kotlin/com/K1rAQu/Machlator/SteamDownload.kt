package com.K1rAQu.Machlator

import `in`.dragonbra.javasteam.enums.EDepotFileFlag
import `in`.dragonbra.javasteam.steam.cdn.Server
import `in`.dragonbra.javasteam.types.ChunkData
import `in`.dragonbra.javasteam.types.DepotManifest
import `in`.dragonbra.javasteam.util.SteamKitWebRequestException
import java.io.File

/**
 * EXPERIMENTAL (branch experimental/steam): Steam's part of a download - which depots of a game hold its macOS files,
 * their file lists as a plan for [StoreDownload], and the chunks themselves (decrypted with the depot's key).
 * Steam's DRM wrapper is not looked for and never removed: a wrapped executable will simply not start.
 */
class SteamDownload(private val session: SteamSession, private val log: (String) -> Unit = {}) {

    /** A plan with what Steam needs to fetch its chunks: the depots' keys and the servers. */
    /**
     * [apps]: the app each depot was asked for under (for a CDN token). [reconnect]: after a series of failures, a
     * session that is logged on and the servers to use now (the launcher reads them for the chosen region and the
     * automatic one together); null where there is none (the PC test).
     */
    class Prepared(val plan: StoreDownload.Plan, @Volatile private var session: SteamSession, private val keys: Map<String, ByteArray>,
                   servers: List<Server>, private val apps: Map<String, Int> = emptyMap(),
                   private val reconnect: (() -> Pair<SteamSession, List<Server>>)? = null) : StoreDownload.Source {
        @Volatile private var cdn: List<Server> = servers
        private val tokens = java.util.concurrent.ConcurrentHashMap<String, String>()  // "host:depot" -> CDN token
        override val hashAlgorithm = "SHA-1"  // a chunk's id is the SHA-1 of its data
        override val storeName: String get() = "Steam"
        override val servers: Int get() = cdn.size
        override fun serverName(server: Int): String = cdn.let { it.getOrNull(server % it.size.coerceAtLeast(1))?.host } ?: "?"

        // Steam's list has the least loaded first, and those are the ones of the region it was asked for.
        override fun near(server: Int): Boolean = cdn.let { l -> l.getOrNull(server)?.cellId == l.firstOrNull()?.cellId }

        override fun recover(): Boolean {
            val r = reconnect ?: return false
            val (s, list) = r()
            if (list.isEmpty()) return false
            session = s
            cdn = list
            tokens.clear()
            return true
        }

        override fun retryAfterMs(e: Throwable): Long {
            for (x in generateSequence(e) { it.cause }.take(10)) {
                if (x is SteamKitWebRequestException) return (x.headers?.get("Retry-After")?.trim()?.toLongOrNull() ?: 0L) * 1000
            }
            return 0L
        }

        override fun fetch(item: StoreDownload.Item, chunk: StoreDownload.Chunk, server: Int, dest: ByteArray): Int {
            val list = cdn
            val host = list[server % list.size]
            return try {
                fetchFrom(item, chunk, host, dest, tokens["${host.host}:${item.group}"])
            } catch (e: Exception) {
                // A server that wants a token beside the request answers 401 / 403: a token is asked for, once a server.
                val status = generateSequence<Throwable>(e) { it.cause }.take(10).filterIsInstance<SteamKitWebRequestException>().firstOrNull()?.statusCode ?: 0
                val app = apps[item.group]
                val tokenKey = "${host.host}:${item.group}"
                if ((status == 401 || status == 403) && app != null && host.host != null && !tokens.containsKey(tokenKey)) {
                    val token = runCatching { session.cdnAuthToken(app, item.group.toInt(), host.host!!) }.getOrNull() ?: throw e
                    tokens[tokenKey] = token
                    fetchFrom(item, chunk, host, dest, token)
                } else throw e
            }
        }

        private fun fetchFrom(item: StoreDownload.Item, chunk: StoreDownload.Chunk, host: Server, dest: ByteArray, token: String?): Int {
            val data = chunk.ref as ChunkData
            val key = keys.getValue(item.group)
            // JavaSteam 1.8.0 wants a buffer at least as long as the chunk is on the server, and a chunk that does not
            // compress (data already packed) is longer there than unpacked. Seen on the phone, 0.1.37: every chunk of
            // such a file was refused ("The destination buffer must be longer than the chunk CompressedLength").
            if (dest.size >= data.compressedLength) return session.chunk(item.group.toInt(), data, key, host, dest, token = token)
            val wide = ByteArray(data.compressedLength)
            val n = session.chunk(item.group.toInt(), data, key, host, wide, token = token)
            if (n > dest.size) throw IllegalStateException("chunk of $n bytes, ${dest.size} expected")
            System.arraycopy(wide, 0, dest, 0, n)
            return n
        }
    }

    /** What of a game the player chose to have beside the game itself, and which of its branches. */
    data class Choice(
        /** The add-ons to download: apps of type DLC the account owns, as Steam describes them. */
        val addOns: List<SteamSession.Game> = emptyList(),
        /** Steam's name of the language whose pack is downloaded ("russian"); "" or "english": none (English is the game itself). */
        val language: String = "",
        val branch: String = SteamSession.PUBLIC,
    ) {
        /** The game as everybody gets it. */
        val plain: Boolean get() = addOns.isEmpty() && language.isEmpty() && branch == SteamSession.PUBLIC
    }

    /** A depot to download and the app it is asked for under (an add-on's own depots are asked for under the add-on). */
    class Part(val depot: SteamSession.Depot, val appId: Int, val fallbackAppId: Int)

    companion object {
    private fun forMac(d: SteamSession.Depot): Boolean = d.forMac
    private fun common(d: SteamSession.Depot): Boolean = d.language.isEmpty() || d.language == "english"

    /** The language packs a game (with [addOns]) has for macOS, as Steam names them. */
    fun languages(game: SteamSession.Game, addOns: List<SteamSession.Game> = emptyList()): List<String> =
        (game.depots + addOns.flatMap { it.depots }).filter { it.manifestId != 0L && forMac(it) && !common(it) }.map { it.language }.distinct().sorted()

    /** The depots of an add-on that hold macOS files: its own, and those the game lists for it. */
    fun addOnDepots(game: SteamSession.Game, addOn: SteamSession.Game, language: String = ""): List<Part> {
        fun wanted(d: SteamSession.Depot) = d.manifestId != 0L && forMac(d) && (common(d) || d.language == language)
        return addOn.depots.filter { wanted(it) && (it.fromAppId == 0 || it.fromAppId == addOn.appId) }.map { Part(it, addOn.appId, game.appId) } +
            game.depots.filter { wanted(it) && it.dlcAppId == addOn.appId }.map { Part(it, game.appId, addOn.appId) }
    }

    /** What an add-on adds to the download, in bytes; 0 when it has no files of its own for macOS (it is part of the game). */
    fun addOnBytes(game: SteamSession.Game, addOn: SteamSession.Game): Long = addOnDepots(game, addOn).distinctBy { it.depot.id }.sumOf { it.depot.bytes }

    /** The depots this download takes, and why each of the others is left out. [described]: the game as Steam describes it. */
    fun depotsOf(described: SteamSession.Game, choice: Choice = Choice()): Pair<List<Part>, List<String>> {
        val game = described.on(choice.branch)
        val take = ArrayList<Part>()
        val skipped = ArrayList<String>()
        val chosen = choice.addOns.map { it.appId }.toSet()
        for (d in game.depots) {
            when {
                d.manifestId == 0L -> skipped += "${d.id}: no public manifest"
                !forMac(d) -> {}  // another platform's: not worth a line
                game.superseded(d) -> skipped += "${d.id}: 32-bit, there is a 64-bit one"
                d.dlcAppId != 0 -> { if (d.dlcAppId !in chosen) skipped += "${d.id}: add-on ${d.dlcAppId}" }  // a chosen one is added below
                !common(d) && d.language != choice.language -> skipped += "${d.id}: language pack (${d.language})"
                d.fromAppId != 0 && d.fromAppId != game.appId -> skipped += "${d.id}: shared from app ${d.fromAppId}"
                else -> take += Part(d, game.appId, game.appId)
            }
        }
        for (a in choice.addOns) take += addOnDepots(game, a.on(choice.branch), choice.language)
        return take.distinctBy { it.depot.id } to skipped
    }
    }

    /**
     * Reads the file lists and lays the download out. Throws with the reason when it cannot be made. [only] names the
     * depots to take instead of the macOS ones (the PC test downloads a depot of another platform with it).
     */
    /** A depot's key and file list, or why there are none ([note]). [manifest] is cleared as soon as it is laid out. */
    private class Read(val part: Part, val app: Int, val key: ByteArray?, var manifest: DepotManifest?, val note: String?)

    /**
     * One depot: its key, then its file list - from [cacheDir] when this exact list (depot and manifest id) was read
     * before, else from Steam (and kept there). The key is always asked for: it is also what says the account owns it.
     */
    private fun readDepot(part: Part, servers: List<Server>, cacheDir: File?): Read {
        val d = part.depot
        // An add-on's depot is asked for under the add-on; where Steam wants the game's id instead, under that.
        var app = part.appId
        var key = session.depotKey(app, d.id)
        if (key == null && part.fallbackAppId != app) { app = part.fallbackAppId; key = session.depotKey(app, d.id) }
        if (key == null) return Read(part, app, null, null, "${d.id}: Steam gave no key (not owned)")
        val cached = cacheDir?.let { File(it, "${d.id}_${d.manifestId}.manifest") }
        val fromCache: DepotManifest? = if (cached != null && cached.isFile) {
            val m = runCatching { DepotManifest.loadFromFile(cached.path) }.onFailure { log("steam: cached file list of depot ${d.id}: $it") }.getOrNull()
            val ok = m != null && m.depotID == d.id && m.manifestGID == d.manifestId && (!m.filenamesEncrypted || m.decryptFilenames(key))
            if (!ok) { cached.delete(); null } else m
        } else null
        val manifest: DepotManifest
        if (fromCache != null) {
            manifest = fromCache
            log("steam: file list of depot ${d.id} (manifest ${d.manifestId}) taken from the cache")
        } else {
            // Not all servers answer every request: the list is asked of the first few in turn.
            var last: Throwable? = null
            var got: DepotManifest? = null
            for (s in servers.take(3)) {
                try { got = session.manifest(app, d.id, d.manifestId, key, s, branch = d.branch); break } catch (e: Exception) {
                    last = e; log("steam: file list of depot ${d.id} from ${s.host}: $e")
                }
            }
            manifest = got ?: throw (last ?: IllegalStateException("no file list for depot ${d.id}"))
            if (cached != null && !manifest.filenamesEncrypted) runCatching {
                cached.parentFile?.mkdirs()
                val tmp = File(cached.path + ".tmp")
                manifest.saveToFile(tmp.path)
                if (!tmp.renameTo(cached)) tmp.delete()
            }.onFailure { log("steam: the file list of depot ${d.id} was not kept: $it") }
        }
        if (manifest.filenamesEncrypted) throw IllegalStateException("depot ${d.id}: the file names stayed encrypted")
        return Read(part, app, key, manifest, null)
    }

    fun plan(described: SteamSession.Game, dest: File, journalDir: File, servers: List<Server>, only: List<SteamSession.Depot>? = null,
             choice: Choice = Choice(), cacheDir: File? = null, prep: StorePrep? = null,
             reconnect: (() -> Pair<SteamSession, List<Server>>)? = null, depotThreads: Int = 4): Prepared {
        if (servers.isEmpty()) throw IllegalStateException("no content server")
        val game = described.on(choice.branch)
        val (depots, skipped) = if (only != null) only.map { Part(it, game.appId, game.appId) } to emptyList() else depotsOf(described, choice)
        if (depots.isEmpty()) throw IllegalStateException("no macOS depot to download for ${game.name}")
        val keys = HashMap<String, ByteArray>()
        val apps = HashMap<String, Int>()
        val byPath = LinkedHashMap<String, StoreDownload.Item>()
        val folders = LinkedHashSet<String>()
        val linkItems = ArrayList<ImageFs.Item>()
        val notes = ArrayList(skipped)
        val used = ArrayList<SteamSession.Depot>()
        val addOnIds = LinkedHashSet<String>()
        // Lays a depot's file list into the plan and lets go of the manifest at once: several large lists held together
        // exhaust the Java heap (a 195 game processor check read up to 12 of them at a time and crashed on OOM).
        fun consume(r: Read) {
            val d = r.part.depot
            val manifest = r.manifest
            if (r.note != null || r.key == null || manifest == null) { notes += r.note ?: "${d.id}: ?"; return }
            keys[d.id.toString()] = r.key
            apps[d.id.toString()] = r.app
            used += d
            listOf(d.dlcAppId, r.part.appId, r.part.fallbackAppId).firstOrNull { it != 0 && it != game.appId }?.let { addOnIds += it.toString() }
            try {
                for (f in manifest.files) {
                    val path = StoreDownload.cleanPath(f.fileName) ?: throw IllegalStateException("depot ${d.id}: a path that leaves the folder: ${f.fileName}")
                    val flags = f.flags
                    when {
                        flags.contains(EDepotFileFlag.Directory) -> folders += path
                        flags.contains(EDepotFileFlag.Symlink) || !f.linkTarget.isNullOrEmpty() ->
                            linkItems += ImageFs.Item(path, false, true, 0, false, 0, Unit, linkTarget = f.linkTarget ?: "")
                        else -> byPath[path] = StoreDownload.Item(path, f.totalSize,
                            // A file Steam lists without a hash carries zeros there: nothing to compare the whole file with.
                            f.fileHash.takeUnless { h -> h.all { it == 0.toByte() } } ?: ByteArray(0), d.id.toString(),
                            f.chunks.sortedBy { it.offset }.map { StoreDownload.Chunk(it.chunkID ?: throw IllegalStateException("$path: a chunk without an id"), it.offset, it.uncompressedLength, it) },
                            flags.contains(EDepotFileFlag.Executable))
                    }
                }
            } finally {
                r.manifest = null
            }
        }
        val started = System.nanoTime()
        prep?.progress(0, depots.size.toLong())
        val got = java.util.concurrent.atomic.AtomicInteger(0)
        if (depotThreads <= 1) {
            // One depot at a time, laid out before the next is read: the lightest way to look at a game's files.
            for (part in depots) {
                prep?.check()
                consume(readDepot(part, servers, cacheDir).also {
                    prep?.progress(got.incrementAndGet().toLong(), depots.size.toLong())
                })
            }
        } else {
            // The depots are read together, a few at a time: one after another, each key and file list waited for the last.
            val pool = java.util.concurrent.Executors.newFixedThreadPool(depots.size.coerceIn(1, depotThreads.coerceAtLeast(1))) { r -> Thread(r, "mlr-steam-depot").apply { isDaemon = true } }
            val reads = try {
                depots.map { part -> pool.submit<Read> { readDepot(part, servers, cacheDir).also { prep?.progress(got.incrementAndGet().toLong(), depots.size.toLong()) } } }
                    .map { GogSession.awaitOrCancel(it, prep) }
            } finally {
                pool.shutdownNow()
            }
            for (r in reads) consume(r)
        }
        log("steam: ${depots.size} depots read in ${(System.nanoTime() - started) / 1_000_000} ms")
        val content = "steam ${game.appId} " + used.joinToString(",") { "${it.id}:${it.manifestId}" }
        val plan = StoreDownload.layOut(game.name, dest, journalDir, byPath.values, folders, linkItems, notes, content)
        plan.launchApps = game.macLaunch.map { it.app to it.description }
        // The add-ons whose depots were read with a key (Steam gave it: the account owns them) and are part of the plan.
        plan.addOnIds = addOnIds.toList()
        plan.refused = depots.map { it.depot.id } - used.map { it.id }.toSet()
        log("steam: add-ons in this plan: " + plan.addOnIds.joinToString().ifEmpty { "none" })
        log("steam: launch options for macOS: " + game.macLaunch.joinToString("; ") { "${it.app} '${it.description}' (${it.type})" }.ifEmpty { "none" })
        if (choice.branch != SteamSession.PUBLIC) log("steam: ${game.name}: branch \"${choice.branch}\"" +
            if (game === described) ", which is no more or was closed: the public one is taken" else "")
        log("steam: plan for ${game.name}: ${plan.files.size} files, ${plan.bytes} bytes, $content; left out: ${plan.leftOut}; " +
            "${plan.links.size} links as copies, ${plan.skippedLinks.size} links left out")
        return Prepared(plan, session, keys, servers, apps, reconnect)
    }
}
