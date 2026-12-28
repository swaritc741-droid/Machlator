package com.K1rAQu.Machlator

import java.io.File
import java.io.IOException
import java.io.InputStream
import java.security.MessageDigest

/**
 * The neural network of the frame generator NFRU (runtime/graphics/nfru): Arm's file with its trained weights. The app does
 * not carry it and may not: the player downloads it here from Arm's page on Hugging Face, under Arm's own licence. Taken as it
 * is and read by the runtime (nfru_net.hpp), so it must be exactly this file.
 *
 * Android-free: tests/test_library runs it on a PC.
 */
object NfruFile {
    const val LICENSE_NAME = "Arm AI Model Community License v1.0"
    const val PAGE = "https://huggingface.co/Arm/neural-frame-rate-upscaling"
    private const val URL = "$PAGE/resolve/aeea0266467907d8f9f55d1189dd217e03712606/nfru_v1_int8.pt"
    const val BYTES = 533_925L
    private const val SHA256 = "1dff0713ce8856c5b0e8c4cd7e7f7ecd632a716ec800fe466fa29d8521bde78a"

    private fun file(filesDir: File) = File(filesDir, "nfru/nfru_v1_int8.pt")

    fun installed(filesDir: File): Boolean = file(filesDir).length() == BYTES

    /** For the runtime; "" = not there. */
    fun path(filesDir: File): String = if (installed(filesDir)) file(filesDir).path else ""

    fun delete(filesDir: File) {
        file(filesDir).parentFile!!.deleteRecursively()
    }

    /** The whole file from the server: the test gives its own. */
    fun fetch(): InputStream {
        val c = Https.open(URL)
        c.connectTimeout = 15000
        c.readTimeout = 30000
        c.setRequestProperty("Accept-Encoding", "identity")
        val code = c.responseCode
        if (code != 200) {
            c.disconnect()
            throw IOException("HTTP $code")
        }
        return c.inputStream
    }

    /** On a worker thread; what was there stays until the new file is whole. [cancelled] is asked between blocks. */
    fun install(filesDir: File, bytes: Long = BYTES, sha256: String = SHA256, cancelled: () -> Boolean, open: () -> InputStream = ::fetch,
                progress: (Float) -> Unit) {
        val to = file(filesDir)
        val tmp = File(to.path + ".new")
        to.parentFile!!.mkdirs()
        try {
            val sum = MessageDigest.getInstance("SHA-256")
            var size = 0L
            open().use { input ->
                tmp.outputStream().use { o ->
                    val buf = ByteArray(1 shl 15)
                    while (true) {
                        if (cancelled()) throw IOException("cancelled")
                        val n = input.read(buf)
                        if (n < 0) break
                        size += n
                        if (size > bytes) break
                        sum.update(buf, 0, n)
                        o.write(buf, 0, n)
                        progress(size.toFloat() / bytes)
                    }
                }
            }
            if (size > bytes) throw IOException("another file on the server")
            if (size < bytes) throw IOException("the answer ends too early")
            if (sum.digest().joinToString("") { "%02x".format(it) } != sha256) throw IOException("damaged on the way")
            to.delete()
            if (!tmp.renameTo(to)) throw IOException("cannot rename ${tmp.name}")
        } finally {
            tmp.delete()
        }
    }
}
