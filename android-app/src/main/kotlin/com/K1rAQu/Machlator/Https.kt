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

    /** The default context works, or another has taken its place. Asked once per process. */
    val ready: Boolean by lazy { check({ SSLContext.getDefault() }, ::ordinary, ::useByDefault) }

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

    internal fun ordinary(): SSLContext {
        val trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm())
        trust.init(null as KeyStore?)  // the system's certificates
        return SSLContext.getInstance("TLS").apply { init(null, trust.trustManagers, null) }
    }

    private fun useByDefault(context: SSLContext) {
        SSLContext.setDefault(context)
        HttpsURLConnection.setDefaultSSLSocketFactory(context.socketFactory)
    }
}
