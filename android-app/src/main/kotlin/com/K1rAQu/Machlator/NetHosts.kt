package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.os.SystemClock
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * A PC paired with this phone (Machlator Host, tools/machlator_host.py): its id and name as it announces them, where it
 * was last found, and what the pairing gave this phone: a client id and a 32-byte key (hex). The key never leaves the
 * phone; requests are signed with keys derived from it (runtime/vfs/net_client.cpp).
 */
data class NetHost(
    val id: String,
    val name: String,
    val addr: String,
    val port: Int,
    val clientId: String,
    val keyHex: String,
) {
    fun toJson(): JSONObject = JSONObject().put("id", id).put("name", name).put("addr", addr).put("port", port)
        .put("clientId", clientId).put("key", keyHex)

    companion object {
        fun fromJson(o: JSONObject) = NetHost(o.getString("id"), o.optString("name"), o.getString("addr"),
            o.optInt("port", DEFAULT_PORT), o.getString("clientId"), o.getString("key"))

        const val DEFAULT_PORT = 47632
    }
}

/** A PC that answered the discovery broadcast (not necessarily paired). */
data class FoundHost(val id: String, val name: String, val addr: String, val port: Int)

/**
 * The paired PCs (files/net_hosts.json, the app's private storage: the keys stay there) and what the launcher does with
 * them: discovery, the check before a start, the cache size setting, the network check, and the player's words for
 * the runtime's error codes. All blocking calls belong off the UI thread.
 */
object NetHosts {
    private const val KEY_CACHE_MB = "net_cache_mb"
    /** The cache size choices, MiB; 0 = automatic (the default). */
    val CACHE_OPTIONS_MB = listOf(0, 4096, 8192, 16384, 32768)
    const val CACHE_AUTO = 0
    // Mirrors runtime/vfs/net_cache.hpp (net_cache_limit_for): what "automatic" gives and what always stays free.
    private const val AUTO_MIN = 4L shl 30
    private const val AUTO_MAX = 32L shl 30
    const val RESERVE = 3L shl 30
    /** Below this much free space the launcher warns: the cache (and the game's own files) has little room. */
    const val LOW_SPACE = 10L shl 30

    private fun file(ctx: Context) = File(ctx.filesDir, "net_hosts.json")

    @Synchronized
    fun load(ctx: Context): List<NetHost> = try {
        val f = file(ctx)
        if (!f.isFile) emptyList() else {
            val arr = JSONArray(f.readText())
            (0 until arr.length()).map { NetHost.fromJson(arr.getJSONObject(it)) }
        }
    } catch (_: Exception) {
        emptyList()
    }

    @Synchronized
    private fun save(ctx: Context, hosts: List<NetHost>) {
        val tmp = File(ctx.filesDir, "net_hosts.json.tmp")
        tmp.writeText(JSONArray(hosts.map { it.toJson() }).toString(1))
        tmp.renameTo(file(ctx))
    }

    fun find(ctx: Context, id: String): NetHost? = load(ctx).firstOrNull { it.id == id }

    @Synchronized
    fun put(ctx: Context, h: NetHost) = save(ctx, load(ctx).filter { it.id != h.id } + h)

    @Synchronized
    fun forget(ctx: Context, id: String) = save(ctx, load(ctx).filter { it.id != id })

    /**
     * The block cache of one game from a PC, MiB; 0 = automatic (the launcher's setting, the same for all such games;
     * the runtime caps any value so that [RESERVE] stays free). An older choice (2–8 GB slider) is kept as it was.
     */
    fun cacheLimitMb(ctx: Context): Int =
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getInt(KEY_CACHE_MB, CACHE_AUTO)
            .let { if (it <= 0) CACHE_AUTO else it.coerceIn(1024, 65536) }

    fun setCacheLimitMb(ctx: Context, mb: Int) {
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit()
            .putInt(KEY_CACHE_MB, if (mb <= 0) CACHE_AUTO else mb.coerceIn(1024, 65536)).apply()
    }

    /** Free bytes where the caches live (the app's internal storage). */
    fun freeBytes(ctx: Context): Long = runCatching { android.os.StatFs(ctx.filesDir.path).availableBytes }.getOrDefault(0L)

    /** The limit a game will get now, as the runtime computes it ([cacheHeld]: what its cache already holds). */
    fun effectiveLimit(choiceMb: Int, free: Long, cacheHeld: Long = 0L): Long {
        val want = if (choiceMb <= 0) ((cacheHeld + free) / 2).coerceIn(AUTO_MIN, AUTO_MAX) else choiceMb.toLong() shl 20
        val room = cacheHeld + (free - RESERVE).coerceAtLeast(0L)
        return minOf(want, room).coerceAtLeast(1L shl 30)
    }

    /** The cache size block of the launcher (game screen and "Games from a PC"): choices, what they mean, a warning. */
    fun cacheSizeBlock(ctx: Context, ui: UiKit): android.view.View {
        val box = android.widget.LinearLayout(ctx).apply { orientation = android.widget.LinearLayout.VERTICAL }
        val note = ui.body("", Ui.DIM, 11.5f)
        val warn = ui.body("", Ui.WARN, 12f)
        fun gb(b: Long) = String.format(java.util.Locale.US, str(R.string.size_gb), b / 1073741824.0)
        fun refresh(choice: Int) {
            val free = freeBytes(ctx)
            val eff = effectiveLimit(choice, free)
            note.text = (if (choice <= 0) str(R.string.automatic_half_of_the_free_space) else "") +
                str(R.string.now_up_to_free_on_the, gb(eff), gb(free), gb(RESERVE))
            val wanted = if (choice <= 0) 0L else choice.toLong() shl 20
            warn.text = when {
                free < LOW_SPACE -> str(R.string.little_free_space_the_cache_stays, gb(free))
                wanted > 0 && eff < wanted -> str(R.string.do_not_fit_the_free_space, gb(wanted), gb(eff))
                else -> ""
            }
            warn.visibility = if (warn.text.isEmpty()) android.view.View.GONE else android.view.View.VISIBLE
        }
        val current = cacheLimitMb(ctx)
        val labels = CACHE_OPTIONS_MB.map { if (it <= 0) str(R.string.auto) else "${it / 1024}" + str(R.string.gb) }
        // An older value off the list (the 2–8 GB slider) shows as the nearest choice until another is picked.
        val sel = CACHE_OPTIONS_MB.indexOf(current).takeIf { it >= 0 }
            ?: CACHE_OPTIONS_MB.indices.drop(1).minByOrNull { kotlin.math.abs(CACHE_OPTIONS_MB[it] - current) } ?: 0
        val (row, _) = ui.choice(str(R.string.cache_on_the_phone_per_game), "", labels, sel, usual = 0) { i ->
            setCacheLimitMb(ctx, CACHE_OPTIONS_MB[i])
            refresh(CACHE_OPTIONS_MB[i])
        }
        box.addView(row)
        box.addView(note)
        box.addView(warn)
        refresh(current)
        return box
    }

    /** True on Wi-Fi or Ethernet, false on mobile data or without a network. */
    fun onLocalNetwork(ctx: Context): Boolean {
        val cm = ctx.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager ?: return false
        val caps = cm.getNetworkCapabilities(cm.activeNetwork) ?: return false
        return caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) ||
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
    }

    /** PCs on the network ([direct]: an address to ask as well). Blocks for about [timeoutMs]. */
    fun discover(timeoutMs: Int = 1500, direct: String = ""): List<FoundHost> =
        MachlatorJni.nativeNetDiscover(timeoutMs, direct).lines().mapNotNull { line ->
            val p = line.split('\t')
            if (p.size < 4) null else FoundHost(p[0], p[1], p[2], p[3].toIntOrNull() ?: NetHost.DEFAULT_PORT)
        }

    /**
     * The paired PC answers: "" (and the host as it is now; its address is updated when it moved, found again by its
     * id), or the reason in the player's words.
     */
    fun reach(ctx: Context, h: NetHost): Pair<NetHost, String> {
        val first = MachlatorJni.nativeNetCheck(h.addr, h.port, h.clientId, h.keyHex)
        if (first.isEmpty()) return h to ""
        if (!first.startsWith("unreachable")) return h to reason(first)
        // The PC may have another address now (DHCP): look for it by its id.
        val moved = discover(1500).firstOrNull { it.id == h.id && (it.addr != h.addr || it.port != h.port) }
            ?: return h to reason(first)
        val updated = h.copy(addr = moved.addr, port = moved.port, name = moved.name.ifEmpty { h.name })
        val again = MachlatorJni.nativeNetCheck(updated.addr, updated.port, updated.clientId, updated.keyHex)
        if (again.isEmpty()) {
            put(ctx, updated)
            return updated to ""
        }
        return updated to reason(again)
    }

    /** The runtime's "code: detail" text (net_client.cpp) in the player's words, the detail kept for the log. */
    fun reason(err: String): String {
        val code = err.substringBefore(':').trim()
        val detail = err.substringAfter(':', "").trim()
        val text = when (code) {
            "unreachable" -> str(R.string.the_pc_does_not_answer_is)
            "unknown_phone", "auth_failed" -> str(R.string.the_pc_does_not_recognise_this)
            "refused" -> str(R.string.the_code_was_not_confirmed_on)
            "timeout" -> str(R.string.no_answer_from_the_pc_in)
            "version" -> str(R.string.machlator_host_on_the_pc_and)
            "no_root" -> str(R.string.the_pc_no_longer_shares_the)
            "bad_reply" -> str(R.string.something_else_answered_at_this_address)
            "cancelled" -> str(R.string.cancelled_2)
            else -> str(R.string.the_pc_reported_an_error)
        }
        return if (detail.isEmpty()) text else "$text\n($detail)"
    }

    /**
     * Before a game from a PC starts: a warning on mobile data (the player may go on), then the PC must answer.
     * [onReady] runs on the UI thread when it does; a failure is shown and nothing starts.
     */
    fun prepareStart(activity: Activity, game: GameEntry, onReady: () -> Unit) {
        val host = find(activity, game.netHost)
        if (host == null) {
            AlertDialog.Builder(activity)
                .setTitle(str(R.string.the_pc_is_not_paired))
                .setMessage(str(R.string.this_game_lives_on_a_pc))
                .setPositiveButton(str(android.R.string.ok), null)
                .show()
            return
        }
        val check = {
            val wait = AlertDialog.Builder(activity)
                .setTitle(game.name)
                .setMessage(str(R.string.connecting_to, host.name))
                .setCancelable(false)
                .show()
            Thread({
                val (_, why) = reach(activity.applicationContext, host)
                activity.runOnUiThread {
                    if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                    wait.dismiss()
                    if (why.isEmpty()) {
                        onReady()
                    } else {
                        AlertDialog.Builder(activity)
                            .setTitle(str(R.string.cannot_be_reached, host.name))
                            .setMessage(why)
                            .setPositiveButton(str(android.R.string.ok), null)
                            .show()
                    }
                }
            }, "mlr-net-check").start()
        }
        if (onLocalNetwork(activity)) {
            check()
        } else {
            AlertDialog.Builder(activity)
                .setTitle(str(R.string.not_on_wi_fi))
                .setMessage(str(R.string.a_game_from_a_pc_is))
                .setNegativeButton(str(R.string.cancel), null)
                .setPositiveButton(str(R.string.try_anyway)) { _, _ -> check() }
                .show()
        }
    }

    /** When the last [prepareStart] succeeded for a game (a start right after needs no second check). */
    @Volatile var readyAt: Long = 0L
    @Volatile var readyFor: String = ""
    fun recentlyReady(id: String): Boolean = readyFor == id && SystemClock.elapsedRealtime() - readyAt < 60_000L
    fun markReady(id: String) {
        readyFor = id
        readyAt = SystemClock.elapsedRealtime()
    }
}
