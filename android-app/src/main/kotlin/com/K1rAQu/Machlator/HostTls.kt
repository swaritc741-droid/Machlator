package com.K1rAQu.Machlator

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.DataOutputStream
import java.net.Socket
import java.nio.ByteBuffer
import java.security.cert.CertificateException
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong
import javax.net.ssl.SNIHostName
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLEngine
import javax.net.ssl.SSLEngineResult
import javax.net.ssl.SSLException
import javax.net.ssl.TrustManager
import javax.net.ssl.X509ExtendedTrustManager

/**
 * One TLS client session without a socket, on the phone's own TLS (SSLEngine): the runtime's Secure Transport
 * (runtime/frameworks/secure_transport.cpp) carries the bytes over the game's connection.
 *
 * [check] looks at the server's chain while the handshake runs: "+" and what the log shows when it is trusted, else why
 * not, which ends the handshake. null: the program checks the chain itself ([chain]) before it sends anything. A
 * session is made for one connection and never resumed: a resumed one would come without certificates to check.
 *
 * Android-free, tested on the PC against real servers (tests/test_tls/run_tls_test.py).
 */
class TlsSession(host: String, alpn: List<String>, minVersion: Int, maxVersion: Int,
                 private val check: ((Array<X509Certificate>) -> String)?) {
    class Step(@JvmField val status: Int, @JvmField val connected: Boolean, @JvmField val toNet: ByteArray,
               @JvmField val plain: ByteArray, @JvmField val message: String)

    @Volatile var chain: List<X509Certificate> = emptyList()
        private set
    private var verdict: String? = null  // [check]'s answer
    private var begun = false
    private var connected = false

    private val engine: SSLEngine
    private var inbound = ByteArray(0)  // received and not yet taken by the engine
    private var netBuf: ByteBuffer
    private var appBuf: ByteBuffer

    init {
        val context = SSLContext.getInstance("TLS")
        context.init(null, arrayOf<TrustManager>(Trust()), null)
        engine = if (host.isEmpty()) context.createSSLEngine() else context.createSSLEngine(host, 443)
        engine.useClientMode = true
        val versions = engine.enabledProtocols.filter { (VERSIONS[it] ?: 0) in minVersion..maxVersion }
        if (versions.isEmpty()) throw SSLException("no TLS version of the phone is one the program allows")
        engine.enabledProtocols = versions.toTypedArray()
        val p = engine.sslParameters
        // An address is no server name (RFC 6066).
        val name = if (host.isEmpty() || TlsNames.isIpLiteral(host)) null else runCatching { SNIHostName(host.trimEnd('.')) }.getOrNull()
        p.serverNames = listOfNotNull(name)
        if (alpn.isNotEmpty()) p.applicationProtocols = alpn.toTypedArray()
        engine.sslParameters = p
        netBuf = ByteBuffer.allocate(engine.session.packetBufferSize)
        appBuf = ByteBuffer.allocate(engine.session.applicationBufferSize)
    }

    private inner class Trust : X509ExtendedTrustManager() {
        private fun look(c: Array<X509Certificate>) {
            chain = c.toList()
            val v = (check ?: return)(c)
            verdict = v
            if (!v.startsWith("+")) throw CertificateException(v)
        }
        override fun checkServerTrusted(c: Array<X509Certificate>, authType: String) = look(c)
        override fun checkServerTrusted(c: Array<X509Certificate>, authType: String, socket: Socket?) = look(c)
        override fun checkServerTrusted(c: Array<X509Certificate>, authType: String, engine: SSLEngine?) = look(c)
        private fun noClients(): Nothing = throw CertificateException("a client's session")
        override fun checkClientTrusted(c: Array<X509Certificate>, authType: String) = noClients()
        override fun checkClientTrusted(c: Array<X509Certificate>, authType: String, socket: Socket?) = noClients()
        override fun checkClientTrusted(c: Array<X509Certificate>, authType: String, engine: SSLEngine?) = noClients()
        override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
    }

    private fun seen(r: SSLEngineResult) {
        if (r.handshakeStatus == SSLEngineResult.HandshakeStatus.FINISHED) finished()
    }

    private fun finished() {
        if (connected) return
        // Never without the check it was made with, whatever way the engine took to the end of the handshake.
        if (check != null && verdict?.startsWith("+") != true) throw SSLException("the server's certificate was not checked")
        connected = true
    }

    /** Encrypts what is left of [src] (nothing: a message of the handshake) into [net]. false = the engine is closed. */
    private fun wrap(src: ByteBuffer, net: ByteArrayOutputStream): Boolean {
        while (true) {
            netBuf.clear()
            val r = engine.wrap(src, netBuf)
            net.write(netBuf.array(), 0, netBuf.position())
            seen(r)
            when (r.status) {
                SSLEngineResult.Status.BUFFER_OVERFLOW -> netBuf = ByteBuffer.allocate(maxOf(netBuf.capacity() * 2, engine.session.packetBufferSize))
                SSLEngineResult.Status.CLOSED -> return false
                else -> return true
            }
        }
    }

    /** Takes received bytes. false = nothing more to do with what is there. */
    private fun unwrap(plain: ByteArrayOutputStream): Boolean {
        if (inbound.isEmpty()) return false
        val src = ByteBuffer.wrap(inbound)
        appBuf.clear()
        val r = engine.unwrap(src, appBuf)
        plain.write(appBuf.array(), 0, appBuf.position())
        inbound = if (src.hasRemaining()) inbound.copyOfRange(src.position(), inbound.size) else ByteArray(0)
        seen(r)
        return when (r.status) {
            SSLEngineResult.Status.BUFFER_OVERFLOW -> {
                appBuf = ByteBuffer.allocate(maxOf(appBuf.capacity() * 2, engine.session.applicationBufferSize))
                true
            }
            SSLEngineResult.Status.OK -> r.bytesConsumed() > 0 || r.bytesProduced() > 0
            else -> false
        }
    }

    /** Goes on until the engine waits for the server or has nothing left to do. */
    private fun pump(net: ByteArrayOutputStream, plain: ByteArrayOutputStream) {
        while (true) {
            when (engine.handshakeStatus) {
                SSLEngineResult.HandshakeStatus.NEED_TASK -> while (true) (engine.delegatedTask ?: break).run()
                SSLEngineResult.HandshakeStatus.NEED_WRAP -> if (!wrap(ByteBuffer.allocate(0), net)) return
                else -> if (!unwrap(plain)) return
            }
        }
    }

    @Synchronized
    fun step(op: Int, data: ByteArray): Step {
        val net = ByteArrayOutputStream()
        val plain = ByteArrayOutputStream()
        val was = connected
        return try {
            when (op) {
                OP_HANDSHAKE -> if (!begun) {
                    begun = true
                    engine.beginHandshake()
                }
                OP_RECEIVED -> inbound = if (inbound.isEmpty()) data else inbound + data
                OP_SEND -> {
                    if (!connected) throw SSLException("the handshake is not complete")
                    val src = ByteBuffer.wrap(data)
                    while (src.hasRemaining()) {
                        val taken = src.position()
                        val sent = net.size()
                        if (!wrap(src, net)) throw SSLException("the session is closed")
                        if (src.position() == taken && net.size() == sent) throw SSLException("the session takes no data now")
                    }
                }
                OP_CLOSE -> engine.closeOutbound()
            }
            pump(net, plain)
            val note = if (connected && !was) verdict?.removePrefix("+").orEmpty() else ""
            Step(if (engine.isInboundDone && op != OP_CLOSE) PEER_CLOSED else OK, connected, net.toByteArray(), plain.toByteArray(), note)
        } catch (e: Exception) {
            // The alert that tells the server why.
            runCatching { while (engine.handshakeStatus == SSLEngineResult.HandshakeStatus.NEED_WRAP) if (!wrap(ByteBuffer.allocate(0), net)) break }
            val refused = verdict?.takeIf { !it.startsWith("+") }
            Step(if (refused != null) NOT_TRUSTED else FAILED, connected, net.toByteArray(), plain.toByteArray(),
                refused ?: e.message ?: e.javaClass.simpleName)
        }
    }

    val version: Int get() = VERSIONS[engine.session.protocol] ?: 0
    val cipher: Int get() = CIPHERS[engine.session.cipherSuite.removePrefix("TLS_").removePrefix("SSL_")] ?: 0
    val alpn: String get() = engine.applicationProtocol.orEmpty()

    companion object {
        const val OP_HANDSHAKE = 0
        const val OP_RECEIVED = 1
        const val OP_SEND = 2
        const val OP_CLOSE = 3
        const val OK = 0
        const val PEER_CLOSED = 1
        const val NOT_TRUSTED = 2
        const val FAILED = 3

        private val VERSIONS = mapOf("TLSv1" to 0x0301, "TLSv1.1" to 0x0302, "TLSv1.2" to 0x0303, "TLSv1.3" to 0x0304)
        private val CIPHERS = mapOf(
            "AES_128_GCM_SHA256" to 0x1301, "AES_256_GCM_SHA384" to 0x1302, "CHACHA20_POLY1305_SHA256" to 0x1303,
            "ECDHE_ECDSA_WITH_AES_128_GCM_SHA256" to 0xC02B, "ECDHE_ECDSA_WITH_AES_256_GCM_SHA384" to 0xC02C,
            "ECDHE_RSA_WITH_AES_128_GCM_SHA256" to 0xC02F, "ECDHE_RSA_WITH_AES_256_GCM_SHA384" to 0xC030,
            "ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256" to 0xCCA9, "ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256" to 0xCCA8,
            "ECDHE_ECDSA_WITH_AES_128_CBC_SHA" to 0xC009, "ECDHE_ECDSA_WITH_AES_256_CBC_SHA" to 0xC00A,
            "ECDHE_RSA_WITH_AES_128_CBC_SHA" to 0xC013, "ECDHE_RSA_WITH_AES_256_CBC_SHA" to 0xC014,
            "RSA_WITH_AES_128_GCM_SHA256" to 0x009C, "RSA_WITH_AES_256_GCM_SHA384" to 0x009D,
            "RSA_WITH_AES_128_CBC_SHA" to 0x002F, "RSA_WITH_AES_256_CBC_SHA" to 0x0035,
        )
    }
}

/**
 * The sessions of the running game, for the runtime (host_tls_jni.inl reads these answers): each call is one step, on the
 * game's own thread. Nothing is logged here and nothing is kept after [close].
 */
object HostTls {
    private val sessions = ConcurrentHashMap<Long, TlsSession>()
    private val next = AtomicLong(1)

    /** Throws when no session can be made. */
    @JvmStatic
    fun open(host: ByteArray, alpn: Array<ByteArray>, minVersion: Int, maxVersion: Int, checkTrust: Boolean,
             anchors: Array<ByteArray>, anchorsOnly: Boolean): Long {
        val name = String(host, Charsets.UTF_8)
        val cf = CertificateFactory.getInstance("X.509")
        val own = anchors.map { cf.generateCertificate(ByteArrayInputStream(it)) as X509Certificate }
        val check: ((Array<X509Certificate>) -> String)? =
            if (checkTrust) ({ chain -> HostNet.verify(chain, name, own, anchorsOnly) }) else null
        val session = TlsSession(name, alpn.map { String(it, Charsets.UTF_8) }, minVersion, maxVersion, check)
        val id = next.getAndIncrement()
        sessions[id] = session
        return id
    }

    /** status, connected (a byte each), the length (4 bytes, big-endian) and bytes for the network, the same for the plain data, the message. */
    @JvmStatic
    fun step(id: Long, op: Int, data: ByteArray): ByteArray? {
        val r = (sessions[id] ?: return null).step(op, data)
        val out = ByteArrayOutputStream(r.toNet.size + r.plain.size + 64)
        DataOutputStream(out).apply {
            writeByte(r.status)
            writeByte(if (r.connected) 1 else 0)
            writeInt(r.toNet.size)
            write(r.toNet)
            writeInt(r.plain.size)
            write(r.plain)
            write(r.message.toByteArray())
        }
        return out.toByteArray()
    }

    /** version, cipher (2 bytes each), the length (1 byte) and name of the ALPN protocol, the chain: count (2), each length (4) and DER. */
    @JvmStatic
    fun peer(id: Long): ByteArray? {
        val s = sessions[id] ?: return null
        val out = ByteArrayOutputStream()
        DataOutputStream(out).apply {
            writeShort(s.version)
            writeShort(s.cipher)
            val alpn = s.alpn.toByteArray()
            writeByte(alpn.size)
            write(alpn)
            writeShort(s.chain.size)
            for (c in s.chain) c.encoded.let { writeInt(it.size); write(it) }
        }
        return out.toByteArray()
    }

    @JvmStatic
    fun close(id: Long) {
        sessions.remove(id)
    }
}
