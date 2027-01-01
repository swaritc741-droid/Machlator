package com.K1rAQu.Machlator

import `in`.dragonbra.javasteam.enums.EResult
import `in`.dragonbra.javasteam.steam.authentication.AuthSessionDetails
import `in`.dragonbra.javasteam.steam.authentication.AuthenticationException
import `in`.dragonbra.javasteam.steam.authentication.IAuthenticator
import `in`.dragonbra.javasteam.steam.authentication.IChallengeUrlChanged
import `in`.dragonbra.javasteam.steam.authentication.SteamAuthentication
import `in`.dragonbra.javasteam.steam.cdn.Client
import `in`.dragonbra.javasteam.steam.cdn.Server
import `in`.dragonbra.javasteam.steam.handlers.steamapps.License
import `in`.dragonbra.javasteam.steam.handlers.steamcontent.SteamContent
import `in`.dragonbra.javasteam.types.ChunkData
import `in`.dragonbra.javasteam.types.DepotManifest
import kotlinx.coroutines.GlobalScope
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import `in`.dragonbra.javasteam.steam.handlers.steamapps.PICSRequest
import `in`.dragonbra.javasteam.steam.handlers.steamapps.SteamApps
import `in`.dragonbra.javasteam.steam.handlers.steamapps.callback.LicenseListCallback
import `in`.dragonbra.javasteam.steam.handlers.steamuser.LogOnDetails
import `in`.dragonbra.javasteam.steam.handlers.steamuser.SteamUser
import `in`.dragonbra.javasteam.steam.handlers.steamuser.callback.LoggedOffCallback
import `in`.dragonbra.javasteam.steam.handlers.steamuser.callback.LoggedOnCallback
import `in`.dragonbra.javasteam.networking.steam3.ProtocolTypes
import `in`.dragonbra.javasteam.steam.discovery.ServerRecord
import `in`.dragonbra.javasteam.steam.steamclient.SteamClient
import `in`.dragonbra.javasteam.steam.steamclient.callbackmgr.CallbackManager
import `in`.dragonbra.javasteam.steam.steamclient.callbacks.ConnectedCallback
import `in`.dragonbra.javasteam.steam.steamclient.callbacks.DisconnectedCallback
import `in`.dragonbra.javasteam.types.KeyValue
import java.util.concurrent.CompletableFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException

/**
 * EXPERIMENTAL (branch experimental/steam): a session with the Steam network through the JavaSteam library, as far as
 * the launcher needs it: signing in with a QR code, and the list of the account's games that have a macOS build.
 *
 * No Android classes here, so the same code runs in the PC test (tests/test_steam). Every call blocks; the launcher
 * calls them from a worker thread. Signing in is done by
 * scanning a code with the Steam mobile app or with a name and password the player types (passed to the library, never stored), and what is kept afterwards is the refresh token Steam issues.
 */
class SteamSession(/** The server to connect to ([SteamCm]); null = the one Steam names. */ private val server: String? = null,
                   private val log: (String) -> Unit = {}) : SteamCm.Attempt {

    /** A depot of an app: a set of files for some platform. */
    class Depot(val id: Int, val os: String, val arch: String, val bytes: Long, val language: String,
                /** The id of the depot's current file list (branch "public"); 0 when Steam names none. */
                val manifestId: Long = 0, /** Set when the depot belongs to an add-on (DLC) with an app id of its own. */ val dlcAppId: Int = 0,
                /** Set when the depot is another app's, shared with this one (redistributables). */ val fromAppId: Int = 0,
                /** What it holds on the game's other branches, by their names (macOS files and those for every platform). */
                val builds: Map<String, Build> = emptyMap(),
                /** The branch [manifestId] and [bytes] are of. */ val branch: String = PUBLIC) {
        /** As branch [name] has it; one the branch has nothing of its own for is the public one's there too, as Steam does it. */
        fun on(name: String): Depot = builds[name]?.let { Depot(id, os, arch, it.bytes, language, it.manifest, dlcAppId, fromAppId, builds, name) } ?: this
        val forMac: Boolean get() = os.split(',').filter { it.isNotEmpty() }.let { it.isEmpty() || "macos" in it }
    }

    /** A depot's file list on one branch, and what its files take. */
    class Build(val manifest: Long, val bytes: Long)

    /** A version of a game kept beside the usual one (Steam's "betas"), open to everybody who owns the game. */
    class Branch(val name: String, val description: String, /** Its newest build, seconds since 1970; 0 = not known. */ val updatedAt: Long)

    class Game(val appId: Int, val name: String, val type: String, val osList: String, val depots: List<Depot>,
               /** Steam's "osextended": what the publisher declared beyond the platform, e.g. "macos64,macosapplesilicon". */
               val osExtended: String = "",
               /** The store's small picture of the game (231x87), as a path under [PICTURES]; "" when there is none. */
               val picture: String = "",
               /** For an add-on (type "DLC"): the app id of the game it belongs to. */
               val parent: Int = 0,
               /** What Steam's own launcher offers to start on a Mac (appinfo config/launch with oslist macos). */
               val macLaunch: List<Launch> = emptyList(),
                 /** When the branch got its newest build, seconds since 1970; 0 = not known (also in the kept list). */
                 val publishedAt: Long = 0L,
                 /** The other branches; one that takes a password is not among them. */
                 val branches: List<Branch> = emptyList(),
                 /** What Steam's launcher offers to start only on one of the branches ([Launch.branch]). */
                 val branchLaunch: List<Launch> = emptyList()) {
        /**
         * Those that have something for a Mac. A version from before the game came to the Mac has an empty list of Mac files
         * (Valheim's "default_preml"): taken for an update, it would leave nothing of the game.
         */
        val macBranches: List<Branch> get() = branches.filter { b -> depots.any { it.forMac && b.name in it.builds } && on(b.name).macBytes >= LEAST_BYTES }

        /**
         * The game as branch [name] has it. A branch that is gone, or was closed with a password since, is the public one:
         * Steam moves its players back there too. To be asked of the game as Steam describes it, not of another branch's.
         */
        fun on(name: String): Game {
            val b = branches.firstOrNull { it.name == name } ?: return this
            val launch = branchLaunch.filter { b.name in it.branch.split(' ', ',', ';') } + macLaunch
            return Game(appId, this.name, type, osList, depots.map { it.on(b.name) }, osExtended, picture, parent,
                launch.distinctBy { it.app.lowercase() }, b.updatedAt, branches, branchLaunch)
        }

        /** Names what every branch holds now: another text = Steam has something newer. */
        val state: String get() = depots.joinToString(";") { d -> "${d.id}:${d.manifestId}:${packBuilds(d.builds)}" } + "#" + packBranches(branches)

        val isGame: Boolean get() = type.equals("game", ignoreCase = true)
        val isAddOn: Boolean get() = type.equals("dlc", ignoreCase = true)
        val pictureUrl: String? get() = if (picture.isEmpty()) null else "$PICTURES/$appId/$picture"
        /**
         * The processor of the macOS build as the publisher declared it to Steam: [MAC_ARM] when the build is marked
         * for Apple silicon, [MAC_INTEL] when it is marked 64-bit only, [MAC_UNKNOWN] when nothing is declared (older
         * games, as a rule made for Intel). A declaration, not a look at the executable.
         */
        val macProcessor: Int get() {
            val flags = osExtended.split(',').map { it.trim() }
            return when {
                "macosapplesilicon" in flags -> MAC_ARM
                "macos64" in flags -> MAC_INTEL
                else -> MAC_UNKNOWN
            }
        }
        /** Depots that hold macOS files (a depot with no platform named holds files for every platform). */
        val macDepots: List<Depot> get() = depots.filter { "macos" in it.os.split(',') && !superseded(it) }
        /**
         * A Mac depot marked 32-bit of a game that has a 64-bit one beside it (10 of the 1497 best-selling Mac games,
         * 2026-12-15: Grim Fandango, Psychonauts, Armello ...): the same game once more, which Steam's own client gives
         * only to a 32-bit system. Up to 0.3.97 both were downloaded into one folder.
         */
        fun superseded(d: Depot): Boolean = d.arch == "32" && "macos" in d.os.split(',') &&
            depots.any { it.arch == "64" && "macos" in it.os.split(',') && it.manifestId != 0L && it.dlcAppId == 0 }
        /**
         * Whether there is a macOS build to download: a depot with a public file list that is for macOS, or - where
         * the game says it runs on macOS - for every platform. The game's word alone is not enough: of 171 games of
         * one account that said "macos", 4 had Windows depots only and others a macOS depot with no public file list.
         */
        val hasMac: Boolean get() {
            val listed = depots.filter { it.manifestId != 0L && it.dlcAppId == 0 }
            return listed.any { "macos" in it.os.split(',') } || ("macos" in osList.split(',') && listed.any { it.os.isEmpty() })
        }
        /** The game's page says it runs on the Mac; whether there are files for it says [hasMac]. */
        val saysMac: Boolean get() = "macos" in osList.split(',')
        /** What Steam says about the processor of the macOS build: "arm64", "x86_64", or "" when it says nothing. */
        val macArch: String get() = macDepots.map { it.arch }.filter { it.isNotEmpty() }.distinct().joinToString(",")
        /**
         * What a download of the macOS build takes: the macOS depots and those for every platform, without add-ons,
         * other apps' depots and language packs. A depot marked "english" is not a pack but the game itself (seen on
         * Brawlhalla, whose only macOS depot is marked so: leaving it out showed the game as 0.0 GB). 0 = not known.
         */
        val macBytes: Long get() = (macDepots + depots.filter { it.os.isEmpty() })
            .filter { (it.language.isEmpty() || it.language == "english") && it.dlcAppId == 0 && (it.fromAppId == 0 || it.fromAppId == appId) }.sumOf { it.bytes }
    }

    /**
     * One entry of Steam's launch options: [app] is the .app bundle it starts, as a path inside the install folder
     * ("tld.app", "Game/Game.app"); [description] what Steam's launcher shows for it ("" for the default entry).
     */
    class Launch(val app: String, val description: String, val type: String, /** The branch it is offered on; "" = on all. */ val branch: String = "")

    class SignedIn(val account: String, val refreshToken: String)

    private val client = SteamClient()
    private val manager = CallbackManager(client)
    private val user = client.getHandler(SteamUser::class.java)!!
    private val apps = client.getHandler(SteamApps::class.java)!!
    @Volatile private var running = false
    @Volatile private var closed = false
    /** True from a successful logon until the connection is lost or closed. */
    @Volatile var alive = false
        private set
    /** The download region (cell id) Steam gave at the last logon; 0 before one. */
    @Volatile var logonCell = 0
        private set
    @Volatile private var connected = CompletableFuture<Boolean>()
    @Volatile private var loggedOn = CompletableFuture<EResult>()
    @Volatile private var licenses = CompletableFuture<List<License>>()
    private var pump: Thread? = null

    init {
        manager.subscribe(ConnectedCallback::class.java) { connected.complete(true) }
        manager.subscribe(DisconnectedCallback::class.java) {
            log("steam: disconnected")
            alive = false
            connected.complete(false)
            loggedOn.complete(EResult.NoConnection)
        }
        manager.subscribe(LoggedOnCallback::class.java) {
            alive = it.result == EResult.OK
            if (it.result == EResult.OK) { logonCell = it.cellID; log("steam: logged on, Steam's download region (cell) for this connection: ${it.cellID}") }
            loggedOn.complete(it.result)
        }
        manager.subscribe(LicenseListCallback::class.java) {
            // Sent at the logon, and again when a licence came to the account while it lasts ([addFree]).
            val before = if (licenses.isDone) runCatching { licenses.get() }.getOrNull() else null
            if (before == null) licenses.complete(it.licenseList)
            else licenses = CompletableFuture.completedFuture((it.licenseList + before).distinctBy { l -> l.packageID })
        }
        // Why Steam ended the session (LogonSessionReplaced: another logon of the account took its place); the
        // disconnect that follows says nothing.
        manager.subscribe(LoggedOffCallback::class.java) { log("steam: logged off by Steam: ${it.result}") }
    }

    /**
     * Begins to connect to [server], or to the one Steam's directory names; [await] says how it went. On a thread of its own:
     * the library asks the directory first and holds its lock until the answer, for as long as a silent network takes.
     */
    fun begin(): SteamSession {
        connected = CompletableFuture()
        if (!running) {
            running = true
            pump = Thread({ while (running) manager.runWaitCallbacks(500L) }, "mlr-steam").apply { isDaemon = true; start() }
        }
        Thread({
            try {
                if (!closed) client.connect(server?.let(::record))
            } catch (e: Exception) {
                log("steam: connect: $e")
                connected.complete(false)
            }
            if (closed) runCatching { client.disconnect() }
        }, "mlr-steam-connect").apply { isDaemon = true; start() }
        return this
    }

    private fun record(server: String): ServerRecord {
        val (host, port) = SteamCm.hostPort(server) ?: throw IllegalArgumentException("not a server: $server")
        return if (server.startsWith(SteamCm.PLAIN)) ServerRecord.createServer(host, port, ProtocolTypes.TCP) else ServerRecord.createWebSocketServer("$host:$port")
    }

    override fun await(ms: Long): Boolean? = try { connected.get(ms, TimeUnit.MILLISECONDS) } catch (_: TimeoutException) { null }

    /** Connects to a Steam server. False when none answered in time. */
    fun connect(timeoutSec: Long = 30): Boolean = begin().await(timeoutSec * 1000) == true

    override fun close() {
        closed = true
        alive = false
        connected.complete(false)
        loggedOn.complete(EResult.NoConnection)
        // Not waited for: the library's lock may be held by an attempt that still waits for the directory.
        Thread({ runCatching { client.disconnect() } }, "mlr-steam-close").apply { isDaemon = true; start() }
        running = false
    }

    /**
     * Starts signing in with a QR code. [onUrl] gets the address to show as a QR code, again each time Steam replaces
     * it (about every half minute); the call returns when the code was approved in the Steam mobile app, or null when
     * that did not happen (refused, timed out, connection lost).
     */
    fun signInWithQr(deviceName: String, onUrl: (String) -> Unit): SignedIn? {
        return try {
            val details = AuthSessionDetails().apply { deviceFriendlyName = deviceName; persistentSession = true }
            val session = SteamAuthentication(client).beginAuthSessionViaQR(details).get(30, TimeUnit.SECONDS)
            session.challengeUrlChanged = IChallengeUrlChanged { s -> s?.challengeUrl?.let(onUrl) }
            onUrl(session.challengeUrl)
            val r = session.pollingWaitForResult().get()
            SignedIn(r.accountName, r.refreshToken)
        } catch (e: Exception) {
            log("steam: QR sign-in: $e")
            null
        }
    }

    /** Why the last sign-in attempt failed, as Steam or the library put it; "" when it did not fail. */
    @Volatile var lastError: String = ""
        private set

    /**
     * Signs in with the account's name and password, typed by the player; neither is kept by this class. Steam then
     * wants a second step, whichever the account has: [onWaitingForApp] is called when the sign-in is to be approved
     * in the Steam mobile app; [askCode] when a code must be typed - its first argument is "" for the code the Steam
     * app shows, or the masked address a code was mailed to; the second says the previous code was wrong. [askCode]
     * runs on a worker thread and may wait for the player; null from it gives the sign-in up.
     */
    fun signInWithPassword(deviceName: String, account: String, password: String,
                           askCode: (String, Boolean) -> String?, onWaitingForApp: () -> Unit): SignedIn? {
        lastError = ""
        fun code(mailedTo: String, wrong: Boolean) = CompletableFuture.supplyAsync<String> {
            askCode(mailedTo, wrong) ?: throw java.util.concurrent.CancellationException("no code given")
        }
        return try {
            val details = AuthSessionDetails().apply {
                username = account
                this.password = password
                deviceFriendlyName = deviceName
                persistentSession = true
                authenticator = object : IAuthenticator {
                    override fun getDeviceCode(previousCodeWasIncorrect: Boolean) = code("", previousCodeWasIncorrect)
                    override fun getEmailCode(email: String?, previousCodeWasIncorrect: Boolean) = code(email ?: "?", previousCodeWasIncorrect)
                    override fun acceptDeviceConfirmation(): CompletableFuture<Boolean> {
                        onWaitingForApp()
                        return CompletableFuture.completedFuture(true)
                    }
                }
            }
            val session = SteamAuthentication(client).beginAuthSessionViaCredentials(details).get(30, TimeUnit.SECONDS)
            val r = session.pollingWaitForResult().get()
            SignedIn(r.accountName, r.refreshToken)
        } catch (e: Exception) {
            var cause: Throwable = e
            while (cause.cause != null && cause !is AuthenticationException) cause = cause.cause!!
            lastError = if (cause is AuthenticationException) "${cause.result ?: ""} ${cause.message ?: ""}".trim() else cause.toString()
            log("steam: password sign-in: $lastError")
            null
        }
    }

    /**
     * What tells this session apart from other sessions of the account that come from the same address (Steam's
     * "login id"). Steam keeps one session per account, public address and login id: a new logon with the same id ends
     * the older session (LogonSessionReplaced). Left to the library, the id is made of the device's local address, the
     * way Valve's own client makes its id, so this session and the Steam host's (Valve's client in the ":steam"
     * process, [SteamHost]) ended each other: reading the Steam tab or starting a download took the host's sign-in
     * away, and a game started with Steam afterwards waited a minute for a host that was no longer signed in
     * (2026-12-13, The Long Dark: "Try again" on the start screen got through; the host's fresh logon then ended this
     * session). A number of its own for each session object.
     */
    private val loginId: Int = java.security.SecureRandom().nextInt()

    /** Logs on with a refresh token from [signInWithQr]. Returns Steam's result name, "OK" on success. */
    fun logOn(account: String, refreshToken: String, timeoutSec: Long = 30): String {
        loggedOn = CompletableFuture()
        licenses = CompletableFuture()
        user.logOn(LogOnDetails().apply { username = account; accessToken = refreshToken; shouldRememberPassword = true; loginID = loginId })
        return try { loggedOn.get(timeoutSec, TimeUnit.SECONDS).name } catch (e: Exception) { "Timeout" }
    }

    /** Logs on without an account: enough to read the public description of an app (used by the PC test). */
    fun logOnAnonymous(timeoutSec: Long = 30): String {
        loggedOn = CompletableFuture()
        user.logOnAnonymous()
        return try { loggedOn.get(timeoutSec, TimeUnit.SECONDS).name } catch (e: Exception) { "Timeout" }
    }

    /** The apps the signed-in account owns (every type: games, tools, DLC), described. Slow for a large account. */
    fun ownedApps(timeoutSec: Long = 120): List<Game> {
        val owned = licenses.get(timeoutSec, TimeUnit.SECONDS)
        log("steam: ${owned.size} licences")
        val appIds = LinkedHashSet<Int>()
        for (part in owned.map { PICSRequest(it.packageID, it.accessToken) }.chunked(200)) {
            val set = apps.picsGetProductInfo(emptyList(), part).toFuture().get(timeoutSec, TimeUnit.SECONDS)
            for (cb in set.results) for (pkg in cb.packages.values)
                for (kv in child(pkg.keyValues, "appids")?.children.orEmpty()) kv.value?.toIntOrNull()?.let { appIds += it }
        }
        log("steam: ${appIds.size} apps in those licences")
        return describe(appIds.toList(), timeoutSec)
    }

    /** Adds a free game to the account, as the Install button of Steam's own client does. Null when it is there now, else Steam's reason. */
    fun addFree(appId: Int, timeoutSec: Long = 30): String? {
        val r = apps.requestFreeLicense(appId).toFuture().get(timeoutSec, TimeUnit.SECONDS)
        log("steam: the free game $appId: ${r.result}, games added: ${r.grantedApps}, packages: ${r.grantedPackages}")
        return if (r.result == EResult.OK && (appId in r.grantedApps || r.grantedPackages.isNotEmpty())) null else r.result.name
    }

    /** Descriptions of the given apps; one the account (or an anonymous session) may not read is left out. */
    fun describe(appIds: List<Int>, timeoutSec: Long = 120): List<Game> {
        val out = ArrayList<Game>()
        for (part in appIds.chunked(200)) {
            val tokens = apps.picsGetAccessTokens(part, emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS).appTokens
            val set = apps.picsGetProductInfo(part.map { PICSRequest(it, tokens[it] ?: 0L) }, emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS)
            for (cb in set.results) for (app in cb.apps.values) game(app.id, app.keyValues)?.let { out += it }
        }
        return out
    }

    // ---------------------------------------------------------------- content (what a download is made of)

    private val content = client.getHandler(SteamContent::class.java)!!
    private val cdn by lazy { Client(client) }

    /**
     * Steam's content servers this session may download from, the least loaded first. [cellId]: the download region
     * to ask for (null: the one Steam gave at logon). Each server's own region is in [Server.cellId].
     */
    @OptIn(kotlinx.coroutines.DelicateCoroutinesApi::class)
    fun contentServers(timeoutSec: Long = 30, cellId: Int? = null): List<Server> {
        fun ask(cell: Int?): List<Server> {
            val all = runBlocking { withTimeout(timeoutSec * 1000) { content.getServersForSteamPipe(cell, null, GlobalScope).await() } }
            val usable = all.filter { (it.type == "SteamCache" || it.type == "CDN") && !it.steamChinaOnly && it.allowedAppIds.isEmpty() }
            log("steam: ${all.size} content servers for cell ${cell ?: "of the logon ($logonCell)"}, ${usable.size} usable: " +
                usable.sortedBy { it.weightedLoad }.joinToString(" ") { "${it.host}[cell ${it.cellId}, load ${it.load}]" })
            return usable
        }
        var list = ask(cellId)
        if (list.isNotEmpty() && list.all { ofSteamChina(it.host) }) {
            log("steam: only servers of Steam China, which refuse the files of ordinary games: asking for Hong Kong's")
            runCatching { ask(HONG_KONG) }.onFailure { log("steam: Hong Kong's servers: $it") }.getOrNull()?.takeIf { it.isNotEmpty() }?.let { list = it }
        }
        return list.sortedWith(compareBy({ ofSteamChina(it.host) }, { it.weightedLoad }))
    }

    /** One of Steam China's partners: they answer 403 for the files of games from the ordinary Steam. */
    private fun ofSteamChina(host: String?) = host != null && STEAM_CHINA.any { host.lowercase().endsWith(it) }

    /** A token some content servers want beside the request; null when Steam gives none (most servers need none). */
    @OptIn(kotlinx.coroutines.DelicateCoroutinesApi::class)
    fun cdnAuthToken(appId: Int, depotId: Int, host: String, timeoutSec: Long = 30): String? {
        val r = runBlocking { withTimeout(timeoutSec * 1000) { content.getCDNAuthToken(appId, depotId, host, GlobalScope).await() } }
        if (r.result != EResult.OK) { log("steam: no CDN token for depot $depotId at $host: ${r.result}"); return null }
        return r.token
    }

    /**
     * The key a depot's files are encrypted with; null when Steam refuses it (the account has no right to the depot).
     * An answer that only says "not now" is asked for again and then thrown: up to 0.3.97 it counted as a refusal, so
     * the depot was left out of the download as not owned, and the game out of the list for good.
     */
    fun depotKey(appId: Int, depotId: Int, timeoutSec: Long = 30): ByteArray? {
        var last = EResult.Invalid
        for (attempt in 0 until KEY_ATTEMPTS) {
            if (attempt > 0) Thread.sleep(1000L * attempt)
            val r = apps.getDepotDecryptionKey(depotId, appId).toFuture().get(timeoutSec, TimeUnit.SECONDS)
            if (r.result == EResult.OK) return r.depotKey
            last = r.result
            log("steam: no key for depot $depotId of app $appId: ${r.result}")
            if (r.result !in NOT_NOW) return null
        }
        throw IllegalStateException("Steam did not answer about depot $depotId: $last")
    }

    /** A depot's list of files (names decrypted with [key]). Throws when Steam or the server refuses. */
    @OptIn(kotlinx.coroutines.DelicateCoroutinesApi::class)
    fun manifest(appId: Int, depotId: Int, manifestId: Long, key: ByteArray, server: Server, timeoutSec: Long = 120, branch: String = PUBLIC): DepotManifest {
        val code = runBlocking {
            withTimeout(timeoutSec * 1000) { content.getManifestRequestCode(depotId, appId, manifestId, branch, null, GlobalScope).await() }
        }
        if (code == 0L) throw IllegalStateException("Steam gave no request code for manifest $manifestId of depot $depotId, branch $branch (no access)")
        return cdn.downloadManifestFuture(depotId, manifestId, code, server, key).get(timeoutSec, TimeUnit.SECONDS)
    }

    /** Downloads one chunk, decrypted and unpacked, into [dest]; returns its length. The library checks its checksum. */
    fun chunk(depotId: Int, chunk: ChunkData, key: ByteArray, server: Server, dest: ByteArray, timeoutSec: Long = 120, token: String? = null): Int =
        (if (token == null) cdn.downloadDepotChunkFuture(depotId, chunk, server, dest, key)
        else cdn.downloadDepotChunkFuture(depotId, chunk, server, dest, key, null, token)).get(timeoutSec, TimeUnit.SECONDS)

    /** The "ufs" section (Steam Cloud rules) of an app's description, null when it has none. */
    fun cloudRules(appId: Int, timeoutSec: Long = 30): KeyValue? {
        val tokens = apps.picsGetAccessTokens(listOf(appId), emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS).appTokens
        val set = apps.picsGetProductInfo(listOf(PICSRequest(appId, tokens[appId] ?: 0L)), emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS)
        for (cb in set.results) cb.apps[appId]?.keyValues?.let { kv -> child(kv, "ufs")?.let { return it } }
        return null
    }

    /** Steam's whole description of an app as text, for looking at what it holds (the PC probe prints it). */
    fun appInfoText(appId: Int, timeoutSec: Long = 60): String {
        val tokens = apps.picsGetAccessTokens(listOf(appId), emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS).appTokens
        val set = apps.picsGetProductInfo(listOf(PICSRequest(appId, tokens[appId] ?: 0L)), emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS)
        val out = java.io.ByteArrayOutputStream()
        for (cb in set.results) cb.apps[appId]?.keyValues?.saveToStream(out, false)
        return out.toString("UTF-8")
    }

    companion object {
        private const val KEY_ATTEMPTS = 3
        /** Results that say nothing about the account's rights. */
        private val NOT_NOW = setOf(EResult.Busy, EResult.Timeout, EResult.ServiceUnavailable, EResult.NoConnection, EResult.RateLimitExceeded,
            EResult.TryAnotherCM, EResult.NotLoggedOn, EResult.ConnectFailed, EResult.RemoteCallFailed, EResult.ServiceReadOnly)
        private val STEAM_CHINA = listOf("clngaa.com", "pphimalayanrt.com", "eccdnx.com")
        /** Steam's number of the download region Hong Kong. */
        private const val HONG_KONG = 33
        const val MAC_UNKNOWN = 0
        const val MAC_INTEL = 1
        const val MAC_ARM = 2
        /** The branch every game has: what the store gives when nothing else was chosen. */
        const val PUBLIC = "public"
        /** Where Steam serves the pictures of its store pages from. */
        const val PICTURES = "https://shared.steamstatic.com/store_item_assets/steam/apps"

        // KeyValue.get() never returns null (it returns an "invalid" node), so absence is tested by name here.
        private fun child(kv: KeyValue?, name: String): KeyValue? = kv?.children?.firstOrNull { it.name.equals(name, ignoreCase = true) }
        private fun text(kv: KeyValue?, vararg path: String): String {
            var at = kv
            for (p in path) at = child(at, p)
            return at?.value ?: ""
        }

        /** Less than this is no game. */
        private const val LEAST_BYTES = 1L shl 20

        // The kept list of games holds these as parts of its fields: a name is written so that no separator is in it.
        private fun enc(s: String) = java.net.URLEncoder.encode(s, "UTF-8")
        private fun dec(s: String) = java.net.URLDecoder.decode(s, "UTF-8")
        fun packBuilds(b: Map<String, Build>): String = b.entries.joinToString(",") { (n, v) -> "${enc(n)}:${v.manifest}:${v.bytes}" }
        fun unpackBuilds(s: String): Map<String, Build> = s.split(',').filter { it.isNotEmpty() }.associate { e ->
            e.split(':').let { dec(it[0]) to Build(it[1].toLong(), it[2].toLong()) }
        }
        fun packBranches(b: List<Branch>): String = b.joinToString(",") { "${enc(it.name)}:${it.updatedAt}:${enc(it.description)}" }
        fun unpackBranches(s: String): List<Branch> = s.split(',').filter { it.isNotEmpty() }.map { e ->
            e.split(':').let { Branch(dec(it[0]), dec(it[2]), it[1].toLong()) }
        }

        /** The branches open to every owner of the game, the one last updated first; not the public one. */
        private fun branches(kv: KeyValue): List<Branch> = child(child(kv, "depots"), "branches")?.children.orEmpty().mapNotNull { b ->
            val name = b.name?.takeIf { it.isNotEmpty() && !it.equals(PUBLIC, ignoreCase = true) } ?: return@mapNotNull null
            if (text(b, "pwdrequired") == "1") return@mapNotNull null
            Branch(name, text(b, "description").trim(), text(b, "timeupdated").toLongOrNull() ?: 0L)
        }.sortedByDescending { it.updatedAt }

        /**
         * Reads Steam's description of an app ("appinfo"). Null when it has no name (not readable by this session).
         * Every game is described as its public branch has it, its newest build (user, 2026-12-11: the launcher is general;
         * 0.3.26 held Cyberpunk 2077 at the branch "2_5_old"); another one is the player's choice ([Game.on]).
         */
        fun game(appId: Int, kv: KeyValue): Game? {
            val name = text(kv, "common", "name")
            if (name.isEmpty()) return null
            val open = branches(kv)
            val depots = ArrayList<Depot>()
            for (d in child(kv, "depots")?.children.orEmpty()) {
                val id = d.name?.toIntOrNull() ?: continue  // other entries of this list are settings, not depots
                if (child(d, "depotfromapp") != null && child(d, "manifests") == null) continue  // shared redistributables
                val os = text(d, "config", "oslist")
                // Another platform's files are never downloaded: what they are on each branch need not be kept.
                val builds = if (os.isNotEmpty() && "macos" !in os.split(',')) emptyMap() else open.mapNotNull { b ->
                    val gid = text(d, "manifests", b.name, "gid").toLongOrNull()?.takeIf { it != 0L } ?: return@mapNotNull null
                    b.name to Build(gid, text(d, "manifests", b.name, "size").toLongOrNull() ?: 0L)
                }.toMap()
                depots += Depot(id, os, text(d, "config", "osarch"),
                    text(d, "manifests", "public", "size").toLongOrNull() ?: 0L, text(d, "config", "language"),
                    text(d, "manifests", "public", "gid").toLongOrNull() ?: 0L, text(d, "dlcappid").toIntOrNull() ?: 0,
                    text(d, "depotfromapp").toIntOrNull() ?: 0, builds)
            }
            val launch = macLaunch(kv)
            return Game(appId, name, text(kv, "common", "type"), text(kv, "common", "oslist"), depots, text(kv, "common", "osextended"),
                text(kv, "common", "small_capsule", "english").takeIf { p -> p.isNotEmpty() && !p.contains("..") && p.all { it.isLetterOrDigit() || it in "/._-" } } ?: "",
                text(kv, "common", "parent").toIntOrNull() ?: 0, launch.filter { it.branch.isEmpty() },
                text(kv, "depots", "branches", "public", "timeupdated").toLongOrNull() ?: 0L, open, launch.filter { it.branch.isNotEmpty() })
        }

        /**
         * The macOS entries of appinfo config/launch: { "0" { "executable" "tld.app" "description" "..." "type"
         * "default" "config" { "oslist" "macos" "betakey" "..." } } ... }. Entries of a beta branch name it; those whose
         * executable is not inside a .app bundle are left out.
         */
        fun macLaunch(kv: KeyValue): List<Launch> {
            val out = ArrayList<Launch>()
            for (e in child(child(kv, "config"), "launch")?.children.orEmpty()) {
                val os = text(e, "config", "oslist").split(',').map { it.trim().lowercase() }.filter { it.isNotEmpty() }
                if (os.isNotEmpty() && "macos" !in os) continue  // no oslist: kept only when it names a .app (below)
                val app = appOf(text(e, "executable")) ?: continue
                val desc = text(e, "description_loc", "english").ifEmpty { text(e, "description") }
                out += Launch(app, desc.trim(), text(e, "type"), text(e, "config", "betakey").trim())
            }
            return out.distinctBy { it.app.lowercase() to it.branch }
        }

        /** "tld_dlc\\wintermute\\tld.app/Contents/MacOS/tld" -> "tld_dlc/wintermute/tld.app"; null without a .app part. */
        fun appOf(executable: String): String? {
            val parts = executable.replace('\\', '/').split('/').filter { it.isNotEmpty() && it != "." }
            val i = parts.indexOfFirst { it.endsWith(".app", ignoreCase = true) }
            if (i < 0 || parts.take(i + 1).any { it == ".." }) return null
            return parts.take(i + 1).joinToString("/")
        }
    }
}
