package com.K1rAQu.Machlator

import java.net.HttpURLConnection
import java.net.URL
import java.security.KeyStore
import javax.net.ssl.HttpsURLConnection
import javax.net.ssl.SSLContext
import javax.net.ssl.TrustManagerFactory

/**
 * The launcher's connections (Android-free, tested on the PC: tests/test_library).
 *
 * Every one of them takes the system's default TLS context, and on a vivo phone with Android 17 the system could not make
 * it: "Error constructing implementation (algorithm: Default, provider: AndroidOpenSSL ...)", so no file could be
 * downloaded (issue 184). An ordinary context, made with the same certificates of the system, does not go through the part
 * that failed: it takes the default one's place before the first connection. Nothing is checked less than before.
 */
object Https {
    /** Where the reason goes; set by [MachlatorApp]. */
    @Volatile var log: (String) -> Unit = {}

    fun open(url: String): HttpURLConnection {
        ready
        return URL(url).openConnection() as HttpURLConnection
    }

    /**
     * The default context works, or another has taken its place. Asked until it succeeds: a failure is not kept,
     * because another thread may be changing the security providers right now (see [ordinary]), and a connection
     * opened in that moment must not leave the whole process without HTTPS.
     */
    @Volatile private var readyDone = false
    private val readyLock = Any()
    val ready: Boolean
        get() {
            if (readyDone) return true
            synchronized(readyLock) {
                if (readyDone) return true
                return check({ SSLContext.getDefault() }, ::ordinary, ::useByDefault).also { if (it) readyDone = true }
            }
        }

    /** What went wrong, down to its first cause. */
    fun reason(e: Throwable): String =
        generateSequence(e) { it.cause }.take(8).map { it.toString() }.distinct().joinToString("; caused by ")

    fun check(default: () -> SSLContext, ordinary: () -> SSLContext, use: (SSLContext) -> Unit): Boolean {
        val broken = runCatching { default() }.exceptionOrNull() ?: return true
        log("https: the system's default TLS context cannot be made: ${reason(broken)}")
        return runCatching { use(ordinary()) }
            .onSuccess { log("https: an ordinary TLS context is used in its place") }
            .onFailure { log("https: an ordinary TLS context cannot be made either: ${reason(it)}") }
            .isSuccess
    }

    /**
     * The system's certificates. On Android they are taken from AndroidCAStore, not through the default KeyStore
     * type: it is BKS, supplied by the "BC" provider, which is taken out for a moment while JavaSteam's full
     * Bouncy Castle is put in its place at the start (2026-12-29, Lenovo tablet: "BKS not found" right then left
     * HTTPS broken for the whole process). On a PC there is no AndroidCAStore; the usual system store is used.
     */
    internal fun ordinary(): SSLContext {
        val trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm())
        val system = runCatching { KeyStore.getInstance("AndroidCAStore").apply { load(null, null) } }.getOrNull()
        trust.init(system)
        return SSLContext.getInstance("TLS").apply { init(null, trust.trustManagers, null) }
    }

    private fun useByDefault(context: SSLContext) {
        SSLContext.setDefault(context)
        HttpsURLConnection.setDefaultSSLSocketFactory(context.socketFactory)
    }
}
