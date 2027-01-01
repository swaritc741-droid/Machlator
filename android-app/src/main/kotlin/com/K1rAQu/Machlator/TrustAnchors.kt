package com.K1rAQu.Machlator

import java.security.KeyStore
import java.security.cert.X509Certificate
import javax.net.ssl.TrustManagerFactory
import javax.net.ssl.X509TrustManager

/**
 * The trust managers a SecTrust check chooses between: the phone's own, or one made of the game's anchors. When
 * [anchorsOnly] is true the game's list is the whole list -- also when it is empty. No Android classes:
 * tests/test_tls/run_empty_anchors_test.py runs it on the PC.
 */
object TrustAnchors {
    fun trustManager(ks: KeyStore?): X509TrustManager {
        val tmf = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm())
        tmf.init(ks)
        return tmf.trustManagers.filterIsInstance<X509TrustManager>().first()
    }

    fun anchorTrust(anchors: List<X509Certificate>): X509TrustManager {
        val ks = KeyStore.getInstance(KeyStore.getDefaultType())
        ks.load(null, null)
        anchors.forEachIndexed { i, c -> ks.setCertificateEntry("anchor$i", c) }
        return trustManager(ks)
    }

    /** Runs [check] with the trust manager the anchor settings choose, with the same fallback shape as HostNet. */
    fun verify(systemTrust: X509TrustManager, own: List<X509Certificate>, anchorsOnly: Boolean,
               check: (X509TrustManager) -> List<X509Certificate>): Result<List<X509Certificate>> {
        return when {
            anchorsOnly -> runCatching { check(anchorTrust(own)) }
            else -> runCatching { check(systemTrust) }.recoverCatching {
                if (own.isEmpty()) throw it
                check(anchorTrust(own))
            }
        }
    }
}
