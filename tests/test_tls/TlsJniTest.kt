package com.K1rAQu.Machlator

import java.io.ByteArrayInputStream
import java.io.File
import java.security.KeyStore
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import javax.net.ssl.TrustManagerFactory
import javax.net.ssl.X509TrustManager
import kotlin.system.exitProcess

/** The phone's check (HostNet.kt needs Android), over this JVM's authorities and the test's own one. */
object HostNet {
    lateinit var testAuthority: X509Certificate

    fun verify(certs: Array<X509Certificate>, h: String, own: List<X509Certificate>, anchorsOnly: Boolean): String = try {
        val ks = KeyStore.getInstance(KeyStore.getDefaultType()).apply { load(null, null) }
        if (!anchorsOnly) {
            val f = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm()).apply { init(null as KeyStore?) }
            (f.trustManagers.first { it is X509TrustManager } as X509TrustManager).acceptedIssuers.forEachIndexed { i, c -> ks.setCertificateEntry("s$i", c) }
            ks.setCertificateEntry("test", testAuthority)
        }
        own.forEachIndexed { i, c -> ks.setCertificateEntry("o$i", c) }
        val f = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm()).apply { init(ks) }
        (f.trustManagers.first { it is X509TrustManager } as X509TrustManager).checkServerTrusted(certs, "UNKNOWN")
        if (h.isNotEmpty() && !TlsNames.certificateMatches(certs[0], h)) "the certificate is not for $h"
        else "+" + certs[0].subjectX500Principal.name
    } catch (e: Throwable) {
        e.message ?: e.javaClass.simpleName
    }
}

object TlsJniTest {
    @JvmStatic
    external fun fetch(address: String, port: Int, host: String, flags: Int, alpn: String, anchor: ByteArray?, upload: Int): String
}

const val BREAK_ON_AUTH = 1
const val NO_VERIFY = 2
const val BLOCKING = 4
const val ANCHORS_ONLY = 8
const val HTTP = 16

/** Arguments: the library, the folder of certificates, name=port of each server, public=<host> for one on the internet. */
fun main(args: Array<String>) {
    System.load(args[0])
    val certs = File(args[1])
    val port = args.drop(2).associate { it.substringBefore('=') to it.substringAfter('=') }
    fun der(name: String) = File(certs, "$name.der").readBytes()
    HostNet.testAuthority = CertificateFactory.getInstance("X.509").generateCertificate(ByteArrayInputStream(der("ca"))) as X509Certificate

    var bad = 0
    fun case(what: String, got: String, vararg wanted: String) {
        val missing = wanted.filterNot { " $got " .contains(it) }
        if (missing.isNotEmpty()) bad++
        println((if (missing.isEmpty()) "ok   " else "FAIL ") + what + (if (missing.isEmpty()) "" else "\n     wanted $missing\n     got    $got"))
    }
    fun go(server: String, host: String = "good.test", flags: Int = 0, alpn: String = "", anchor: ByteArray? = null, upload: Int = 1000) =
        TlsJniTest.fetch("127.0.0.1", port.getValue(server).toInt(), host, flags, alpn, anchor, upload)

    val first = go("good", alpn = "http/1.1")
    println("     $first")
    case("a trusted server: TLS 1.2, ALPN, its chain, the end announced", first,
        " rc=0 ", " asked=0 ", " version=771 ", " alpn=http/1.1 ", " chain=2 ", " wrote=0 ", " end=-9805 ", " same ", "note=CN=good.test")
    case("no ALPN asked for", go("good"), " rc=0 ", " alpn= ", " same ")
    case("a name with a dot at the end", go("good", "good.test."), " rc=0 ", " same ")
    case("an address, on the certificate", go("good", "127.0.0.1"), " rc=0 ", " same ")
    case("a certificate for another name", go("good", "other.test"), " rc=-9807 ", " state=4 ", "not for other.test")
    case("an address that is not on the certificate", go("good", "127.0.0.2"), " rc=-9807 ")
    case("an expired certificate", go("expired"), " rc=-9807 ", " state=4 ")
    case("an unknown authority", go("unknown"), " rc=-9807 ", " state=4 ")
    case("a self-signed certificate", go("self"), " rc=-9807 ")
    case("the program checks the chain itself", go("unknown", flags = BREAK_ON_AUTH), " rc=0 ", " asked=1 ", " chain=2 ", " same ")
    case("the program switched the check off", go("unknown", flags = NO_VERIFY), " rc=0 ", " asked=0 ", " same ")
    case("the program's own authority", go("unknown", anchor = der("ca2")), " rc=0 ", " same ")
    case("only the program's own authority", go("unknown", flags = ANCHORS_ONLY, anchor = der("ca2")), " rc=0 ", " same ")
    case("the phone's authorities do not count then", go("good", flags = ANCHORS_ONLY, anchor = der("ca2")), " rc=-9807 ")
    case("the other name with the program's own authority", go("unknown", "other.test", ANCHORS_ONLY, anchor = der("ca2")), " rc=-9807 ")
    case("5 MB there and back", go("good", upload = 5_000_000), " rc=0 ", " wrote=0 ", " got=5000000 ", " same ", " end=-9805 ")
    case("the same on a blocking socket", go("good", flags = BLOCKING, upload = 3_000_000), " rc=0 ", " got=3000000 ", " same ", " end=-9805 ")
    case("a server that closes without a word", go("abrupt"), " rc=0 ", " same ", " end=-9816 ")
    case("a server with TLS 1.3 alone", go("tls13"), " rc=-9824 ", " state=4 ")
    case("a server that does not speak TLS", go("plain"), " rc=-9800 ", "not TLS")
    case("a server that hangs up", go("hangup"), " rc=-9806 ")
    port["public"]?.let { host ->
        val r = TlsJniTest.fetch(host, 443, host, HTTP, "http/1.1", null, 0)
        println("     $r")
        case("a public server ($host)", r, " rc=0 ", " version=771 ", " alpn=http/1.1 ", "first=HTTP/1.1 ")
        // -9824 when the server itself refuses a name it does not have, -9807 when it sends its certificate anyway.
        case("the same server under another name is refused", TlsJniTest.fetch(host, 443, "wrong.invalid", HTTP, "", null, 0), " state=4 ")
    }
    println(if (bad == 0) "TLS over JNI: all passed" else "TLS over JNI: $bad FAILED")
    exitProcess(if (bad == 0) 0 else 1)
}
