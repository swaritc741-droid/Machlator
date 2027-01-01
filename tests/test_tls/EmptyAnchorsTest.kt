// the host's certificate check honors anchorsOnly even when the game's anchor list is empty. The certificates
// are made by run_empty_anchors_test.py; the "system" trust manager here trusts only the test's first CA, so no
// real system root or Android class is involved.

import com.K1rAQu.Machlator.TrustAnchors
import java.io.File
import java.security.KeyStore
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import javax.net.ssl.X509TrustManager
import kotlin.system.exitProcess

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

private fun trustManager(vararg roots: X509Certificate): X509TrustManager {
    val ks = KeyStore.getInstance(KeyStore.getDefaultType())
    ks.load(null, null)
    roots.forEachIndexed { i, c -> ks.setCertificateEntry("root$i", c) }
    return TrustAnchors.trustManager(ks)
}

fun main(args: Array<String>) {
    val dir = File(args[0])
    val cf = CertificateFactory.getInstance("X.509")
    fun cert(name: String) = File(dir, "$name.der").inputStream().use { cf.generateCertificate(it) as X509Certificate }

    val ca = cert("ca")
    val ca2 = cert("ca2")
    val chain = arrayOf(cert("leaf"), ca)
    val otherChain = arrayOf(cert("otherleaf"), ca2)
    val system = trustManager(ca)

    fun verify(certs: Array<X509Certificate>, own: List<X509Certificate>, anchorsOnly: Boolean) =
        TrustAnchors.verify(system, own, anchorsOnly) { tm ->
            tm.checkServerTrusted(certs, "ECDHE_RSA")
            certs.toList()
        }

    val emptyOnly = verify(chain, emptyList(), anchorsOnly = true)
    check("empty anchors-only refuses a chain the system's roots trust", emptyOnly.isFailure,
          "result=${emptyOnly.getOrNull()?.size ?: emptyOnly.exceptionOrNull()}")
    check("without anchorsOnly the system's roots still trust it", verify(chain, emptyList(), anchorsOnly = false).isSuccess)
    check("a matching anchor alone trusts its own chain", verify(otherChain, listOf(ca2), anchorsOnly = true).isSuccess)
    check("a wrong anchor alone refuses the system chain", verify(chain, listOf(ca2), anchorsOnly = true).isFailure)
    check("anchors add to the system's roots when anchorsOnly is false", verify(otherChain, listOf(ca2), anchorsOnly = false).isSuccess)
    check("Only(false) after an empty array uses the system's roots again", verify(chain, emptyList(), anchorsOnly = false).isSuccess)

    println(if (failures == 0) "host trust anchors: OK ($checks)" else "host trust anchors: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
