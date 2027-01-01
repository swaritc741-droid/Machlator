package com.K1rAQu.Machlator

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.IBinder
import android.util.Log
import java.io.File

/**
 * EXPERIMENTAL (branch experimental/steam): Steam for games that use Valve's Steamworks (their own libsteam_api).
 *
 *  - [SteamRuntime]: Valve's Steam client for Android, downloaded by the player from Valve's server after signing in
 *    to Steam in the launcher (never in the APK), checked against the SHA-256 Valve's manifest names, kept in
 *    files/steam/runtime/<version>/, updated and removed from the Steam settings window.
 *  - [SteamHostService] (process ":steam", libmlr_steamhost.so): that client signed in with the launcher's own Steam
 *    session. A crash there takes neither the launcher nor the game down.
 *  - [SteamHost]: starts and stops the host, reads its status, and readies it before a game started in "Steam" mode.
 *    The game process then loads the same client (runtime/frameworks/steam_bridge.cpp), which reaches the host on
 *    127.0.0.1. Whether the account owns the game is Steam's answer alone.
 */
object SteamRuntime {
    private const val TAG = "MLR_STEAM"
    fun root(ctx: Context) = File(ctx.filesDir, "steam")
    private fun runtimeDir(ctx: Context) = File(root(ctx), "runtime")
    private fun currentFile(ctx: Context) = File(runtimeDir(ctx), "current")

    /** The installed client's version, or null. */
    fun installedVersion(ctx: Context): String? {
        val v = runCatching { currentFile(ctx).readText().trim() }.getOrNull()?.takeIf { it.isNotEmpty() } ?: return null
        val dir = File(runtimeDir(ctx), v)
        return v.takeIf { SteamRuntimePackage.REQUIRED.all { File(dir, it).isFile } }
    }

    /** The folder of the installed client's libraries, or null. */
    fun libDir(ctx: Context): File? = installedVersion(ctx)?.let { File(runtimeDir(ctx), it) }

    @Volatile var busy: String? = null; private set
    @Volatile var lastError: String? = null; private set
    /** The newest package Valve's manifest named at the last look (null before one). */
    @Volatile var available: SteamRuntimePackage.Package? = null; private set
    /** How much of the package is here, 0..1. */
    @Volatile var progress = 0f; private set
    /** [busy] with a download, not only with a look at Valve's manifest. */
    @Volatile var downloading = false; private set
    @Volatile var onChange: (() -> Unit)? = null

    private fun changed() { onChange?.invoke() }

    /** What a quiet look found may be news; called on any thread. */
    @Volatile var onLooked: (() -> Unit)? = null
    /** The version offered in this run of the app. */
    @Volatile var offered: String? = null
    @Volatile private var lookedAt = 0L
    private const val STALE_MS = 3600_000L
    private const val KEY_LATER = "client_later"
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE)

    /** The newest client, when it is not the one downloaded; null = none is known, or there is no client here at all. */
    fun newer(ctx: Context): SteamRuntimePackage.Package? = available?.takeIf { p -> installedVersion(ctx).let { it != null && it != p.version } }

    /** What is to be offered now: newer, not offered yet and not put off ("Not now"; the settings still name it). */
    fun toOffer(ctx: Context): SteamRuntimePackage.Package? =
        newer(ctx)?.takeIf { busy == null && it.version != offered && prefs(ctx).getString(KEY_LATER, "") != it.version }
    fun putOff(ctx: Context, version: String) = prefs(ctx).edit().putString(KEY_LATER, version).apply()

    /**
     * The launcher was opened: is the downloaded client still Valve's newest (the owner's wish, 2026-12-22)? Quiet: no answer
     * is no news. Not again within an hour of the last answer.
     */
    fun checkIfStale(ctx: Context) {
        val app = ctx.applicationContext
        if (busy != null || lookedAt != 0L && android.os.SystemClock.elapsedRealtime() - lookedAt < STALE_MS) return
        if (!SteamHost.signedIn(app) || installedVersion(app) == null) return
        lookedAt = android.os.SystemClock.elapsedRealtime()
        Thread({
            runCatching { SteamRuntimePackage.parse(fetchText(SteamRuntimePackage.CDN + SteamRuntimePackage.MANIFEST)) }
                .onFailure { Log.w(TAG, "steam runtime: manifest: $it"); lookedAt = 0L }
                .getOrNull()?.let { p ->
                    available = p
                    Log.i(TAG, "steam runtime: Valve's newest client ${p.version}, here ${installedVersion(app)}")
                    changed()
                    onLooked?.invoke()
                }
        }, "mlr-steam-runtime-look").start()
    }

    private fun fetchText(url: String): String {
        val c = Https.open(url)
        c.connectTimeout = 15000; c.readTimeout = 30000
        try {
            if (c.responseCode != 200) throw IllegalStateException("HTTP ${c.responseCode} for $url")
            return c.inputStream.bufferedReader().readText()
        } finally { c.disconnect() }
    }

    /** Reads Valve's manifest: what the newest client is. On a worker thread. */
    fun check(ctx: Context, then: (() -> Unit)? = null) {
        if (busy != null) return
        busy = str(R.string.looking_at_valve_s_server); lastError = null; changed()
        Thread({
            try {
                val p = SteamRuntimePackage.parse(fetchText(SteamRuntimePackage.CDN + SteamRuntimePackage.MANIFEST))
                    ?: throw IllegalStateException("Valve's manifest names no Android client")
                available = p
                Log.i(TAG, "steam runtime: Valve's manifest: client ${p.version}, ${p.size} bytes")
            } catch (e: Throwable) {
                lastError = e.message ?: e.toString()
                Log.w(TAG, "steam runtime: manifest: $e")
            }
            busy = null; changed()
            then?.invoke()
        }, "mlr-steam-runtime").start()
    }

    /** Downloads the newest client from Valve's server, checks it and unpacks it; the older one goes. */
    fun download(ctx: Context) {
        val app = ctx.applicationContext
        if (busy != null) return
        busy = str(R.string.downloading_the_steam_client_from_valve); lastError = null; progress = 0f; downloading = true; changed()
        Thread({
            val zip = File(root(app), "download.zip")
            try {
                val p = available ?: SteamRuntimePackage.parse(fetchText(SteamRuntimePackage.CDN + SteamRuntimePackage.MANIFEST))
                    ?: throw IllegalStateException("Valve's manifest names no Android client")
                available = p
                root(app).mkdirs()
                val c = Https.open(p.url)
                c.connectTimeout = 15000; c.readTimeout = 60000
                try {
                    if (c.responseCode != 200) throw IllegalStateException("HTTP ${c.responseCode}")
                    c.inputStream.use { input ->
                        zip.outputStream().use { out ->
                            val buf = ByteArray(1 shl 16)
                            var done = 0L
                            var last = 0L
                            while (true) {
                                val n = input.read(buf)
                                if (n <= 0) break
                                out.write(buf, 0, n)
                                done += n
                                if (done > p.size) throw IllegalStateException("more data than the manifest says")
                                if (done - last > (256 shl 10)) { last = done; progress = done.toFloat() / p.size; changed() }
                            }
                        }
                    }
                } finally { c.disconnect() }
                busy = str(R.string.checking_the_download); progress = 1f; changed()
                if (!SteamRuntimePackage.verify(zip, p)) throw IllegalStateException("the download does not match Valve's checksum")
                val dir = File(runtimeDir(app), p.version)
                val names = SteamRuntimePackage.unpack(zip, dir)
                val tmp = File(runtimeDir(app), "current.tmp").apply { writeText(p.version) }
                if (!tmp.renameTo(currentFile(app))) {
                    tmp.delete()
                    throw IllegalStateException("could not write current")
                }
                runtimeDir(app).listFiles()?.filter { it.isDirectory && it.name != p.version }?.forEach { it.deleteRecursively() }
                Log.i(TAG, "steam runtime: client ${p.version} installed: ${names.joinToString()}")
            } catch (e: Throwable) {
                lastError = e.message ?: e.toString()
                Log.w(TAG, "steam runtime: download: $e")
            } finally {
                zip.delete()
            }
            busy = null; progress = 0f; downloading = false; changed()
            if (lastError == null) restartHost(app)
        }, "mlr-steam-runtime").start()
    }

    /** The host that runs is still the older client: signed in again with the new one, unless a game uses it. */
    private fun restartHost(app: Context) {
        if (!SteamHost.alive(app) || GameRemoval.gameRunning(app)) return
        SteamHost.stop(app)
        var tries = 0
        while (SteamHost.alive(app) && tries++ < 50) Thread.sleep(200)
        SteamHost.startWithApp(app)
        changed()
    }

    fun remove(ctx: Context) {
        SteamHost.stop(ctx)
        runtimeDir(ctx).deleteRecursively()
        Log.i(TAG, "steam runtime: removed")
        changed()
    }
}

/** The JNI side of libmlr_steamhost.so (loaded in the ":steam" process only). */
object SteamHostJni {
    init { System.loadLibrary("mlr_steamhost") }
    @JvmStatic external fun run(libDir: String, home: String, caFile: String, account: String, token: String, steamId: Long,
                                appId: Int, statusPath: String, logPath: String): Int
    @JvmStatic external fun stop()
    @JvmStatic external fun setLog(logPath: String)
}

class SteamHostService : Service() {
    /** Nothing is called through it: the game's binding holds the process at the game's priority (SteamHost.holdForGame). */
    private val binder = android.os.Binder()
    override fun onBind(intent: Intent?): IBinder = binder

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == SteamHost.ACTION_STOP) {
            if (worker?.isAlive == true) SteamHostJni.stop() else { stopSelf(); android.os.Process.killProcess(android.os.Process.myPid()) }
            return START_NOT_STICKY
        }
        if (worker?.isAlive == true) {
            // A game started while the host runs: from now on the host writes next to that game's log.
            intent?.getStringExtra(SteamHost.EXTRA_LOG_PATH)?.let { SteamHostJni.setLog(it) }
            return START_NOT_STICKY
        }
        val lib = intent?.getStringExtra(SteamHost.EXTRA_LIB_DIR) ?: return START_NOT_STICKY
        val account = intent.getStringExtra(SteamHost.EXTRA_ACCOUNT) ?: ""
        val token = intent.getStringExtra(SteamHost.EXTRA_TOKEN) ?: ""
        val steamId = intent.getLongExtra(SteamHost.EXTRA_STEAM_ID, 0L)
        val appId = intent.getIntExtra(SteamHost.EXTRA_APP_ID, 0)
        val log = intent.getStringExtra(SteamHost.EXTRA_LOG_PATH) ?: File(SteamHost.dir(this), "steam_host.log").path
        goForeground()
        main.removeCallbacks(watch)
        main.postDelayed(watch, WATCH_MS)
        worker = Thread({
            val home = File(SteamRuntime.root(this), "home").apply { mkdirs() }
            val ca = File(home, "cacert.pem")
            runCatching { SteamHost.writeCaBundle(ca) }.onFailure { Log.w("MLR_STEAM", "steam host: CA bundle: $it") }
            val server = SteamCm.remembered(SteamHost.serverFile(this))
            SteamCm.forceForClient(home, server)
            if (server != null) Log.i("MLR_STEAM", "steam host: Steam's own choice of a server did not answer lately; using $server")
            val rc = runCatching {
                SteamHostJni.run(lib, home.path, ca.path, account, token, steamId, appId, SteamHost.statusFile(this).path, log)
            }.getOrElse { Log.e("MLR_STEAM", "steam host: $it"); -1 }
            Log.i("MLR_STEAM", "steam host ended: $rc")
            runCatching { SteamHost.chooseServerForNextTime(this, server) }.onFailure { Log.w("MLR_STEAM", "steam host: another server: $it") }
            // The client cannot be unloaded: the process ends with it, and the next start is a fresh one.
            runCatching { stopForeground(STOP_FOREGROUND_REMOVE) }
            stopSelf()
            android.os.Process.killProcess(android.os.Process.myPid())
        }, "mlr-steam-host").apply { start() }
        return START_NOT_STICKY
    }

    /**
     * A plain background service (and a cached process once the launcher is left) is stopped by Android within
     * minutes on its own, and that takes the signed-in client down with it; as a foreground service the host stays
     * up between games, until [watch] ends it. Same start() path as GameKeepAliveService: if startForeground is
     * refused, the host still runs as long as the system allows.
     */
    private fun goForeground() {
        try {
            L10n.load(this)
            val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
            nm.createNotificationChannel(NotificationChannel(CHANNEL_ID, str(R.string.steam_host_running), NotificationManager.IMPORTANCE_LOW).apply {
                setShowBadge(false)
            })
            val open = PendingIntent.getActivity(this, 0,
                Intent(this, LibraryActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_REORDER_TO_FRONT),
                PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
            val notice = Notification.Builder(this, CHANNEL_ID)
                .setContentTitle(str(R.string.steam_host_running))
                .setContentText(str(R.string.steam_host_running_note))
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setOngoing(true)
                .setContentIntent(open)
                .build()
            // mediaPlayback, like GameKeepAliveService: dataSync is capped at a few hours a day on Android 15+, and a
            // host kept up between games would be stopped by that limit.
            startForeground(NOTIFICATION_ID, notice, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK)
        } catch (e: Exception) {
            Log.w("MLR_STEAM", "steam host: foreground notification refused: $e")
        }
    }

    private val main = android.os.Handler(android.os.Looper.getMainLooper())
    private val idle = SteamHostIdle(IDLE_MS)

    /** Looks whether the host is still needed ([SteamHostIdle]): Android ends a foreground service by itself no more. */
    private val watch = object : Runnable {
        override fun run() {
            val all = runCatching { (getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager).runningAppProcesses }.getOrNull()
            val over = all != null && idle.over(android.os.SystemClock.elapsedRealtime(),
                gameRuns = all.any { it.processName.endsWith(":game") },
                launcherOnScreen = all.any { !it.processName.endsWith(":steam") && !it.processName.endsWith(":game") &&
                    (it.importance == android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND ||
                        it.importance == android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_VISIBLE) })
            if (!over) {
                main.postDelayed(this, if (idle.leaving) LEAVING_MS else WATCH_MS)
                return
            }
            Log.i("MLR_STEAM", "steam host: no game and no launcher on screen any more: signing off")
            if (worker?.isAlive == true) runCatching { SteamHostJni.stop() }
            // Its process ends with the worker; one stuck in a call to a server that is gone is not waited for.
            main.postDelayed({ android.os.Process.killProcess(android.os.Process.myPid()) }, STOP_MS)
        }
    }

    /** The player swiped the app away in the recent apps: the host goes too, after the game with its saves. */
    override fun onTaskRemoved(rootIntent: Intent?) {
        idle.swipedAway()
        main.removeCallbacks(watch)
        main.postDelayed(watch, LEAVING_MS)
    }

    companion object {
        private const val CHANNEL_ID = "machlator_steam_host"
        private const val NOTIFICATION_ID = 2078
        private const val WATCH_MS = 60_000L
        private const val LEAVING_MS = 3_000L
        private const val STOP_MS = 10_000L
        private const val IDLE_MS = 10 * 60_000L
    }

    private var worker: Thread? = null
}

object SteamHost {
    const val ACTION_STOP = "com.K1rAQu.Machlator.STEAM_HOST_STOP"
    const val EXTRA_LIB_DIR = "lib_dir"
    const val EXTRA_ACCOUNT = "account"
    const val EXTRA_TOKEN = "token"
    const val EXTRA_STEAM_ID = "steam_id"
    const val EXTRA_APP_ID = "app_id"
    const val EXTRA_LOG_PATH = "log_path"
    /** What the game process gets (GameActivity sets these before the runtime starts). */
    const val MASTER = "127.0.0.1:57343"
    const val SERVICE = "127.0.0.1:57344"

    fun dir(ctx: Context) = File(SteamRuntime.root(ctx), "host").apply { mkdirs() }
    fun statusFile(ctx: Context) = File(dir(ctx), "status")

    /** The server that answered when the one Steam names did not ([SteamCm]): for the launcher's sign-in and for this one. */
    fun serverFile(ctx: Context) = File(SteamRuntime.root(ctx), "cm_server")

    /**
     * After a run of the host that failed to connect or timed out. A forced server that failed is dropped and the
     * next start goes back to Valve's own choice; only when Valve's own choice failed too is another web-socket
     * server forced (skipping ones that recently failed). The failure history is cleared once a host signs in.
     */
    fun chooseServerForNextTime(ctx: Context, used: String?) {
        if (unanswered(ctx)) moveToAnotherServer(ctx, used, "no answer from")
    }

    /** The host ended because no server answered it, not because Steam said no: another start may find one that does. */
    fun unanswered(ctx: Context): Boolean = status(ctx).let { it["state"] == "login_failed" && (it["detail"] == "timeout" || it["detail"] == "no_connection") }

    private fun moveToAnotherServer(ctx: Context, used: String?, why: String) {
        val avoidFile = File(dir(ctx), "cm_avoid")
        val failed = runCatching {
            avoidFile.takeIf { it.isFile }?.readLines()?.map { it.trim() }?.filter { it.isNotEmpty() }.orEmpty()
        }.getOrDefault(emptyList())
        val next = SteamCm.nextAfterFailure(SteamCm.reachable(), used, failed)
        runCatching { avoidFile.writeText(next.second.joinToString("\n", postfix = "\n")) }
        SteamCm.remember(serverFile(ctx), next.first)
        Log.i("MLR_STEAM", "steam host: $why ${used ?: "Valve's choice"}; next time ${next.first ?: "Valve's own choice"}")
    }

    private fun clearServerAvoid(ctx: Context) {
        runCatching { File(dir(ctx), "cm_avoid").delete() }
    }

    /** The host's status file as keys and values ("state": starting, signing_in, ready, login_failed, failed, stopped). */
    fun status(ctx: Context): Map<String, String> = runCatching {
        statusFile(ctx).readLines().mapNotNull { l -> l.indexOf('=').takeIf { it > 0 }?.let { l.substring(0, it) to l.substring(it + 1) } }.toMap()
    }.getOrDefault(emptyMap())

    /** Whether the host process lives (its pid in the status file is one of this app's processes). */
    fun alive(ctx: Context): Boolean {
        val pid = status(ctx)["pid"]?.toIntOrNull() ?: return false
        val am = ctx.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager
        return am.runningAppProcesses?.any { it.pid == pid && it.processName.endsWith(":steam") } == true
    }

    fun ready(ctx: Context): Boolean = alive(ctx) && status(ctx)["state"] == "ready"

    /** A short line on the host for the launcher. */
    fun describe(ctx: Context): String {
        val s = status(ctx)
        // A host that failed to log on writes its failure state and then exits; keep that reason instead of
        // replacing it with "not running" when its process has already gone.
        val failedState = s["state"] in setOf("login_failed", "failed", "stopped")
        if (!alive(ctx) && !failedState) return str(R.string.not_running)
        return when (s["state"]) {
            "starting" -> str(R.string.starting_2)
            "signing_in" -> str(R.string.signing_in_to_steam)
            "ownership" -> str(R.string.signed_in_asking_steam_for_the)
            "ready" -> str(R.string.signed_in_ready_for_games)
            "reconnecting" -> str(R.string.connection_lost_reconnecting)
            "login_failed" -> when (s["detail"]) {
                "timeout" -> str(R.string.steam_did_not_answer_in_time)
                "no_connection" -> str(R.string.steam_could_not_reach_a_server)
                else -> str(R.string.steam_refused_the_sign_in, s["detail"])
            }
            "failed" -> str(R.string.failed, s["detail"])
            "stopped" -> str(R.string.stopped_3)
            else -> s["state"] ?: "?"
        }
    }

    private fun credentials(ctx: Context): Pair<String, String>? {
        val p = ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE)
        val a = p.getString("account", null) ?: return null
        val t = p.getString("token", null) ?: return null
        return a to t
    }

    fun signedIn(ctx: Context) = credentials(ctx) != null

    /** The signed-in account's SteamID64 from the kept refresh token; null when not signed in or not readable. */
    fun steamId(ctx: Context): Long? =
        credentials(ctx)?.second?.let { SteamRuntimePackage.jwtSubject(it)?.toLongOrNull() }?.takeIf { it != 0L }

    private const val KEY_AUTO_SIGN_IN = "auto_sign_in"

    /** Sign the host in when the app starts (user, 2026-12-10: on unless switched off in the Steam settings). */
    fun autoSignIn(ctx: Context): Boolean =
        ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE).getBoolean(KEY_AUTO_SIGN_IN, true)

    fun setAutoSignIn(ctx: Context, on: Boolean) {
        ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE).edit().putBoolean(KEY_AUTO_SIGN_IN, on).apply()
        Log.i("MLR_STEAM", "steam host: sign in when the app starts: $on")
    }

    /**
     * The app has started: with a Steam sign-in, a downloaded client and the switch on, the host signs in now, so a
     * game started with Steam finds it ready. Nothing when any of these is missing or the host already runs.
     */
    fun startWithApp(ctx: Context) {
        if (!autoSignIn(ctx) || !signedIn(ctx) || SteamRuntime.installedVersion(ctx) == null) return
        runCatching {
            if (alive(ctx)) return
            start(ctx, 0, null)?.let { Log.w("MLR_STEAM", "steam host: sign in with the app: $it") }
                ?: Log.i("MLR_STEAM", "steam host: signing in with the app")
        }.onFailure { Log.w("MLR_STEAM", "steam host: sign in with the app: $it") }
    }

    /**
     * The online status friends see while the host is signed in (chosen in the store): Steam's EPersonaState.
     * Kept in the launcher's Steam preferences and in the file "persona" next to the host's status, which the host
     * reads when it signs in and once a second after that (a change applies while a game runs).
     */
    class Persona(val state: Int, private val labelId: Int) { val label: String get() = str(labelId) }
    val PERSONAS = listOf(
        Persona(1, R.string.steam_persona_online),
        Persona(3, R.string.steam_persona_away),
        Persona(2, R.string.steam_persona_do_not_disturb),
        Persona(7, R.string.steam_persona_invisible),
        Persona(0, R.string.steam_persona_offline),
    )
    private const val KEY_PERSONA = "persona_state"

    fun personaState(ctx: Context): Int {
        val v = ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE).getInt(KEY_PERSONA, 1)
        return if (PERSONAS.any { it.state == v }) v else 1
    }

    fun persona(ctx: Context): Persona = PERSONAS.first { it.state == personaState(ctx) }

    fun setPersonaState(ctx: Context, state: Int) {
        if (PERSONAS.none { it.state == state }) return
        ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE).edit().putInt(KEY_PERSONA, state).apply()
        writePersonaFile(ctx, state)
        Log.i("MLR_STEAM", "steam host: online status $state")
    }

    private fun writePersonaFile(ctx: Context, state: Int) {
        runCatching {
            val f = File(dir(ctx), "persona")
            val tmp = File(dir(ctx), "persona.tmp")
            tmp.writeText(state.toString())
            if (!tmp.renameTo(f)) { f.delete(); tmp.renameTo(f) }
        }.onFailure { Log.w("MLR_STEAM", "steam host: persona file: $it") }
    }

    /**
     * Starts the host for [appId] (0: none in particular). Returns null when it was started (or already runs), else why
     * it cannot be: no client downloaded, not signed in to Steam.
     */
    fun start(ctx: Context, appId: Int, logPath: String?): String? {
        val lib = SteamRuntime.libDir(ctx) ?: return str(R.string.the_steam_client_is_not_downloaded_3)
        val (account, token) = credentials(ctx) ?: return str(R.string.not_signed_in_to_steam)
        val steamId = SteamRuntimePackage.jwtSubject(token)?.toLongOrNull() ?: 0L
        if (alive(ctx)) {
            // Started with the app (its log is in the app's private files): what it wrote so far goes next to the
            // game's log, and the host carries on writing there.
            if (logPath != null) {
                runCatching {
                    val own = File(dir(ctx), "steam_host.log")
                    if (own.isFile) {
                        val bytes = own.readBytes()
                        val keep = 64 * 1024
                        File(logPath).writeBytes(if (bytes.size > keep) bytes.copyOfRange(bytes.size - keep, bytes.size) else bytes)
                    }
                    ctx.startService(Intent(ctx, SteamHostService::class.java).putExtra(EXTRA_LOG_PATH, logPath))
                }.onFailure { Log.w("MLR_STEAM", "steam host: log next to the game's: $it") }
            }
            return null
        }
        statusFile(ctx).delete()
        writePersonaFile(ctx, personaState(ctx))
        ctx.startService(Intent(ctx, SteamHostService::class.java)
            .putExtra(EXTRA_LIB_DIR, lib.path).putExtra(EXTRA_ACCOUNT, account).putExtra(EXTRA_TOKEN, token)
            .putExtra(EXTRA_STEAM_ID, steamId).putExtra(EXTRA_APP_ID, appId).apply { logPath?.let { putExtra(EXTRA_LOG_PATH, it) } })
        Log.i("MLR_STEAM", "steam host: started for app $appId")
        return null
    }

    private var gameHold: android.content.ServiceConnection? = null

    /**
     * Called in the game's process once the host is ready: the host is then as important to the system as the game on
     * screen. A host that is only a started service is among the first processes the system ends or freezes when memory
     * runs short, and Valve's client inside the game answers a lost host by ending the game ("fatal stalled
     * cross-thread pipe (pipe is disconnected)": Civilization VI, 0.2.97, 2026-12-10, while a map was loading).
     * No BIND_AUTO_CREATE: a new host process could not take over the old one's pipe. [onLost] runs on the main thread.
     */
    @Synchronized
    fun holdForGame(ctx: Context, onLost: () -> Unit): Boolean {
        val app = ctx.applicationContext
        gameHold?.let { old -> runCatching { app.unbindService(old) } }
        val c = object : android.content.ServiceConnection {
            override fun onServiceConnected(name: android.content.ComponentName?, service: IBinder?) {}
            override fun onServiceDisconnected(name: android.content.ComponentName?) = onLost()
        }
        gameHold = c
        return runCatching {
            app.bindService(Intent(app, SteamHostService::class.java), c, Context.BIND_IMPORTANT or Context.BIND_ABOVE_CLIENT)
        }.onFailure { Log.w("MLR_STEAM", "steam host: hold for the game: $it") }.getOrDefault(false)
    }

    /** The host is about to be started anew: its end is not the loss [holdForGame] tells of. */
    @Synchronized
    fun letGo(ctx: Context) {
        gameHold?.let { old -> runCatching { ctx.applicationContext.unbindService(old) } }
        gameHold = null
    }

    fun stop(ctx: Context) {
        if (!alive(ctx) && steamPids(ctx).isEmpty()) return
        runCatching { ctx.startService(Intent(ctx, SteamHostService::class.java).setAction(ACTION_STOP)) }
    }

    /** Every ":steam" process of this app, found by name (works even when the status file is stale or missing). */
    fun steamPids(ctx: Context): List<Int> {
        val am = ctx.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager
        return am.runningAppProcesses?.filter { it.processName.endsWith(":steam") }?.map { it.pid }.orEmpty()
    }

    /** The player signed out of Steam: the host, signed in with the same account, goes too (also one still starting,
     *  whose status file does not name its process yet). */
    fun signOut(ctx: Context) {
        val am = ctx.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager
        val running = runCatching { am.runningAppProcesses?.any { it.processName.endsWith(":steam") } == true }.getOrDefault(false)
        if (!running && !alive(ctx)) return
        Log.i("MLR_STEAM", "steam host: signed out with the store")
        runCatching { ctx.startService(Intent(ctx, SteamHostService::class.java).setAction(ACTION_STOP)) }
            .onFailure { Log.w("MLR_STEAM", "steam host: stop at sign-out: $it") }
    }

    /**
     * Waits (off the UI thread) until the host is ready or has failed, at most [timeoutMs]. Returns null when ready,
     * else the host's own words on why not. With [stallMs] > 0, a host that makes no step forward for that long before
     * it is signed in (its state, or "connected" in its detail) is killed (a blackholed CM can block the client's own
     * callback calls, so the process's deadline never runs), recorded as no_connection and moved to another server.
     */
    fun waitReady(ctx: Context, timeoutMs: Long, skipped: () -> Boolean = { false }, onStage: ((String) -> Unit)? = null,
                  stallMs: Long = 0): String? {
        val until = System.currentTimeMillis() + timeoutMs
        var seenAlive = false
        var last = ""
        var lastStep = ""
        var stepSince = System.currentTimeMillis()
        while (System.currentTimeMillis() < until) {
            if (skipped()) return str(R.string.skipped)
            val s = status(ctx)
            val alive = alive(ctx)
            if (alive) seenAlive = true
            val state = s["state"] ?: ""
            val step = "$state ${s["detail"].orEmpty()}"
            if (step != lastStep) { lastStep = step; stepSince = System.currentTimeMillis() }
            when (state) {
                "ready" -> if (alive) { clearServerAvoid(ctx); return null }
                "failed", "login_failed", "stopped" -> {
                    // chooseServerForNextTime runs in the host's service as it ends; give it a moment before the
                    // caller starts the host again (bounded, and only while the host process is still alive).
                    val giveIt = System.currentTimeMillis() + 3_000
                    while (alive(ctx) && System.currentTimeMillis() < giveIt) Thread.sleep(100)
                    return describe(ctx)
                }
            }
            if (stallMs > 0 && alive && (state == "starting" || state == "signing_in") &&
                System.currentTimeMillis() - stepSince >= stallMs) {
                abortStalledHost(ctx)
                return describe(ctx)
            }
            if (seenAlive && !alive) return str(R.string.the_steam_host_stopped)
            // The stage for the game's screen; the host process itself takes a moment to appear.
            val stage = if (!alive) str(R.string.starting_the_steam_client_2) else describe(ctx)
            if (onStage != null) { onStage(stage); last = stage }
            Thread.sleep(300)
        }
        return str(R.string.the_steam_host_did_not_get, last)
    }

    /** Kills a host stuck before it reached Steam, records the failure and moves to another CM for the next start. */
    private fun abortStalledHost(ctx: Context) {
        val used = SteamCm.remembered(serverFile(ctx))
        moveToAnotherServer(ctx, used, "stalled, moving on from")
        for (pid in steamPids(ctx)) runCatching { android.os.Process.killProcess(pid) }
        val gone = System.currentTimeMillis() + 4_000
        while (steamPids(ctx).isNotEmpty() && System.currentTimeMillis() < gone) Thread.sleep(100)
        runCatching { statusFile(ctx).writeText("state=login_failed\ndetail=no_connection\n") }
    }

    /** The phone's trusted certificate authorities in one PEM file, for the client's HTTPS. */
    fun writeCaBundle(dest: File) {
        val dirs = listOf(File("/apex/com.android.conscrypt/cacerts"), File("/system/etc/security/cacerts"))
        val src = dirs.firstOrNull { it.isDirectory && (it.list()?.isNotEmpty() == true) } ?: return
        val tmp = File(dest.path + ".tmp")
        tmp.bufferedWriter().use { w ->
            for (f in src.listFiles().orEmpty().sortedBy { it.name }) {
                val text = runCatching { f.readText() }.getOrNull() ?: continue
                val a = text.indexOf("-----BEGIN CERTIFICATE-----")
                val b = text.indexOf("-----END CERTIFICATE-----")
                if (a >= 0 && b > a) { w.write(text.substring(a, b + 25)); w.write("\n") }
            }
        }
        tmp.renameTo(dest)
    }
}
