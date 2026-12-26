package com.K1rAQu.Machlator

import java.net.URL

/**
 * Where an HTTP answer sends a request, as Foundation follows it. Android's own following stays within one scheme, and
 * servers move http:// addresses to https:// ones. No Android classes: tests/test_store_logic runs it on the PC.
 */
object HttpRedirect {
    /** As many as Android's HTTP client follows. */
    const val MOST = 20

    /** [withBody]: the method and the body go along; else the next request has neither the body nor the headers about it. */
    class Next(val url: String, val method: String, val withBody: Boolean, val sameHost: Boolean)

    enum class Refused { NOT_A_REDIRECT, TO_PLAIN_HTTP }

    private val CODES = setOf(300, 301, 302, 303, 307, 308)
    private val BODY_HEADERS = setOf("content-type", "content-encoding", "content-language", "content-location")
    private val SIGN_IN_HEADERS = setOf("authorization", "cookie", "proxy-authorization")

    private fun port(u: URL) = if (u.port > 0) u.port else u.defaultPort

    /** The request after an answer [code] with [location] to [method] [url]: a [Next], or a [Refused]. */
    fun next(code: Int, method: String, url: String, location: String?): Any {
        if (code !in CODES || location.isNullOrBlank()) return Refused.NOT_A_REDIRECT
        val from = URL(url)
        val to = runCatching { URL(from, location.trim()) }.getOrNull() ?: return Refused.NOT_A_REDIRECT
        val secure = to.protocol.equals("https", true)
        if (!secure && !to.protocol.equals("http", true) || to.host.isNullOrEmpty()) return Refused.NOT_A_REDIRECT
        val wasSecure = from.protocol.equals("https", true)
        if (wasSecure && !secure) return Refused.TO_PLAIN_HTTP
        // From http to https of a host its port changes too, from one usual one to the other.
        val samePort = port(from) == port(to) || (!wasSecure && secure && port(from) == 80 && port(to) == 443)
        val toGet = method == "POST" && code <= 302 || code == 303 && method != "HEAD" && method != "GET"
        return Next(to.toString(), if (toGet) "GET" else method, !toGet, from.host.equals(to.host, true) && samePort)
    }

    /** Whether header [name] of the request goes along: a sign-in is for the host it was given for. */
    fun keeps(name: String, next: Next): Boolean {
        val n = name.lowercase()
        return (next.withBody || n !in BODY_HEADERS) && (next.sameHost || n !in SIGN_IN_HEADERS)
    }
}
