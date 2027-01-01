package com.K1rAQu.Machlator

import java.io.File
import java.net.InetSocketAddress
import java.net.Socket
import java.util.Collections
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

/**
 * Which of Steam's connection servers to sign in through (Android-free, tested on the PC: tests/test_library).
 *
 * The usual way is Steam's own: its directory (api.steampowered.com) names a server near the player. On some networks of
 * mainland China neither the directory nor the server it names answers, while others do, most often those that take a web
 * socket on port 443. Only when the usual way gave nothing are such servers looked for: [NEARBY] are asked all at once, then
 * those of a longer list of the directory. The one that answered is [remembered] for a week, for the launcher's own sign-in
 * and for Valve's client ([SteamHost]), so the wait is not there each time.
 */
object SteamCm {
    /** In front of a server that takes no web socket but the older plain connection. */
    const val PLAIN = "tcp://"

    /** Servers around mainland China and one group across the ocean. */
    val NEARBY = listOf(
        "cmp1-hkg1.steamserver.net:443",
        "cmp2-hkg1.steamserver.net:443",
        "cmp3-hkg1.steamserver.net:443",
        "cmp1-sgp1.steamserver.net:443",
        "cmp2-sgp1.steamserver.net:443",
        "cmp1-tyo3.steamserver.net:443",
        "cmp2-tyo3.steamserver.net:443",
        "cmp1-sea1.steamserver.net:443",
        "cmp2-sea1.steamserver.net:443",
        "${PLAIN}ext1-hkg1.steamserver.net:27017",
        "${PLAIN}ext1-sgp1.steamserver.net:27017",
    )

    /** One attempt to connect, with a connection of its own: what comes late from one given up cannot touch the next. */
    interface Attempt {
        /** Whether it is connected; null when nothing is known after [ms]. */
        fun await(ms: Long): Boolean?
        fun close()
    }

    /** What [connect] ended with: the attempt that is connected, and its server when it is not the usual one. */
    class Found<T>(val attempt: T, val server: String?)

    private const val USUAL_MS = 8_000L
    private const val OTHER_MS = 5_000L

    /**
     * [start] begins an attempt with a server, null for the one Steam's directory names. [known] is the server that answered
     * the last time the usual one did not. The usual one is not given up while others are tried: a slow network, where none
     * of them answers either, has the whole of [totalMs] for it, as before. [givenUp]: nobody waits for it any more.
     */
    fun <T : Attempt> connect(start: (String?) -> T, known: String?, lists: List<() -> List<String>>, log: (String) -> Unit, givenUp: () -> Boolean = { false },
                              totalMs: Long = 30_000L, usualMs: Long = USUAL_MS, otherMs: Long = OTHER_MS): Found<T>? {
        val until = System.nanoTime() + totalMs * 1_000_000L
        fun left() = ((until - System.nanoTime()) / 1_000_000L).coerceAtLeast(0L)
        fun wait(a: T, ms: Long): Boolean? {
            val end = System.nanoTime() + minOf(ms, left()) * 1_000_000L
            while (true) {
                if (givenUp()) return false
                val rest = (end - System.nanoTime()) / 1_000_000L
                a.await(rest.coerceIn(0L, 250L))?.let { return it }
                if (rest <= 0L) return null
            }
        }
        val tried = HashSet<String>()
        fun other(server: String): T? {
            tried += server
            val a = start(server)
            if (wait(a, otherMs) == true) return a
            if (!givenUp()) log("steam: $server did not answer")
            a.close()
            return null
        }
        known?.let { k -> other(k)?.let { return Found(it, k) } }
        if (givenUp()) return null
        val usual = start(null)
        var answer = wait(usual, usualMs)
        if (answer == true) return Found(usual, null)
        if (!givenUp()) log("steam: the usual server ${if (answer == null) "has not answered yet" else "cannot be reached"}: looking for another")
        for (list in lists) {
            if (givenUp() || left() == 0L) break
            val servers = list().filter { it !in tried }
            log("steam: other servers to try: ${servers.size}${servers.take(4).joinToString("") { " $it" }}")
            for (server in servers.take(6)) {
                if (answer == null) answer = usual.await(0)
                if (answer == true) return Found(usual, null)
                if (givenUp() || left() == 0L) break
                other(server)?.let { usual.close(); return Found(it, server) }
            }
        }
        if (answer == null && wait(usual, left()) == true) return Found(usual, null)
        usual.close()
        return null
    }

    fun hostPort(server: String): Pair<String, Int>? {
        val s = server.removePrefix(PLAIN)
        val at = s.lastIndexOf(':')
        if (at <= 0) return null
        val port = s.substring(at + 1).toIntOrNull()?.takeIf { it in 1..65535 } ?: return null
        val host = s.substring(0, at).trim('[', ']').takeIf { it.isNotEmpty() } ?: return null
        return host to port
    }

    private fun answers(server: String, timeoutMs: Int): Boolean {
        val (host, port) = hostPort(server) ?: return false
        return try {
            if (!server.startsWith(PLAIN)) {
                // Any answer over HTTPS will do: these servers give an error to what is not a web socket.
                val c = Https.open("https://$host:$port/")
                c.connectTimeout = timeoutMs
                c.readTimeout = timeoutMs
                try { c.responseCode > 0 } finally { c.disconnect() }
            } else {
                Socket().use { it.connect(InetSocketAddress(host, port), timeoutMs) }
                true
            }
        } catch (_: Exception) { false }
    }

    /** The order to try them in: port 443 gets through most networks; the older connection comes last. */
    private fun rank(server: String) = if (server.startsWith(PLAIN)) 2 else if (server.endsWith(":443")) 0 else 1

    /** Those of [servers] that answer, asked all at once, the quickest first within their [rank]. */
    fun reachable(servers: List<String> = NEARBY, timeoutMs: Int = 1300, maxWaitMs: Long = 2200,
                  probe: (String, Int) -> Boolean = ::answers): List<String> {
        if (servers.isEmpty()) return emptyList()
        val found = Collections.synchronizedList(ArrayList<String>())
        val pool = Executors.newFixedThreadPool(minOf(servers.size, 16)) { r -> Thread(r, "mlr-steam-cm").apply { isDaemon = true } }
        for (s in servers) pool.execute { if (probe(s, timeoutMs)) found += s }
        pool.shutdown()
        pool.awaitTermination(maxWaitMs, TimeUnit.MILLISECONDS)
        pool.shutdownNow()
        return synchronized(found) { found.toList() }.sortedBy(::rank)
    }

    /** The servers of an answer of Steam's directory (ISteamDirectory/GetCMListForConnect); not Steam China's, a store of its own. */
    fun parse(body: String): List<String> = Regex("\\{[^{}]*\\}").findAll(body).mapNotNull { m ->
        fun field(name: String) = Regex("\"$name\"\\s*:\\s*\"([^\"]*)\"").find(m.value)?.groupValues?.get(1)
        val server = field("endpoint")?.takeIf { hostPort(it) != null } ?: return@mapNotNull null
        if (field("realm") == "steamchina") null else if (field("type") == "netfilter") PLAIN + server else server
    }.distinct().sortedBy(::rank).toList()

    /** Those that answer of a longer list than the usual way asks the directory for; empty when it says nothing itself. */
    fun directory(): List<String> = try {
        val c = Https.open("https://api.steampowered.com/ISteamDirectory/GetCMListForConnect/v1/?cellid=0&maxcount=100")
        c.connectTimeout = 3_500
        c.readTimeout = 3_500
        reachable((try { parse(c.inputStream.bufferedReader().use { it.readText() }) } finally { c.disconnect() }).take(32))
    } catch (_: Exception) { emptyList() }

    private const val KEPT_MS = 7L * 24 * 3600 * 1000

    /** The server kept in [file], for a week: after that the usual way is tried first again. */
    fun remembered(file: File, now: Long = System.currentTimeMillis()): String? = runCatching {
        val (server, at) = file.readText().trim().split(' ')
        server.takeIf { hostPort(it) != null && now - at.toLong() in 0 until KEPT_MS }
    }.getOrNull()

    /** Keeps [server] in [file]; null = the usual way works, nothing is kept. Read by two processes: never half written. */
    fun remember(file: File, server: String?, now: Long = System.currentTimeMillis()) {
        if (server == null) { file.delete(); return }
        if (server == remembered(file, now)) return  // the week is counted from the first time
        file.parentFile?.mkdirs()
        val tmp = File("${file.path}.${System.nanoTime()}.tmp")
        tmp.writeText("$server $now")
        if (!tmp.renameTo(file)) { file.delete(); tmp.renameTo(file) }
    }

    /**
     * After a host that gave [used] no answer: the server to force on Valve's client next (null = no override, let
     * Valve's client choose by itself as usual), and the new list of recently failed forced servers. An HTTPS answer
     * on port 443 does not mean the CM takes a logon, and forced web sockets have stalled where Valve's own routing
     * connected at once: a failed forced server hands the next attempt back to Valve's choice instead of bouncing
     * between forced servers; when Valve's choice fails too, another web socket not tried lately is forced.
     */
    fun nextAfterFailure(reachable: List<String>, used: String?, failed: List<String>): Pair<String?, List<String>> {
        val websockets = reachable.filter { !it.startsWith(PLAIN) && it.endsWith(":443") }
        val history = (if (used != null) failed + used else failed).distinct().takeLast(8)
        if (used != null) return null to history
        val fresh = websockets.firstOrNull { it !in history }
        if (fresh != null) return fresh to (history + fresh).takeLast(8)
        val first = websockets.firstOrNull() ?: return null to emptyList()
        return first to listOf(first)
    }

    private const val FORCE = "cm_force_change"

    /**
     * Tells Valve's client which server to use: it carries out the commands of steamconsole.cfg when it starts. Null, or one
     * without a web socket: the client chooses as always. A file with anything else in it is left alone.
     */
    fun forceForClient(home: File, server: String?) {
        for (f in listOf(File(home, "Steam/config/steamconsole.cfg"), File(home, "Steam/steamconsole.cfg"))) runCatching {
            if (f.isFile && f.readLines().any { it.isNotBlank() && !it.startsWith(FORCE) }) return@runCatching
            if (server == null || !server.endsWith(":443")) f.delete()
            else {
                f.parentFile?.mkdirs()
                f.writeText("$FORCE $server\n")
            }
        }
    }
}
