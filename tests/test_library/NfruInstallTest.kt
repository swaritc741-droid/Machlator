// NfruFile.install must not lose the file that was there when the rename of the new one fails.
// The JVM runs with tests/test_library/rename_fault.c interposed; run_nfru_install_test.py compiles the real
// NfruFile.kt and Https.kt with this test and runs it on this machine's JVM.

import com.K1rAQu.Machlator.NfruFile
import java.io.ByteArrayInputStream
import java.io.File
import java.security.MessageDigest
import kotlin.system.exitProcess

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

fun main(args: Array<String>) {
    val files = File(args[0])
    files.deleteRecursively()
    files.mkdirs()
    val target = File(files, "nfru/nfru_v1_int8.pt")
    target.parentFile.mkdirs()
    val oldBytes = byteArrayOf(7, 7, 7)
    target.writeBytes(oldBytes)
    val payload = ByteArray(32) { it.toByte() }
    val sha = MessageDigest.getInstance("SHA-256").digest(payload).joinToString("") { "%02x".format(it) }

    val result = runCatching {
        NfruFile.install(files, payload.size.toLong(), sha, cancelled = { false }, open = { ByteArrayInputStream(payload) }, progress = {})
    }

    check("install fails when the rename fails", result.isFailure, "result=$result")
    check("the old NFRU file stays", target.isFile && target.readBytes().contentEquals(oldBytes),
          "exists=${target.isFile} bytes=${if (target.isFile) target.readBytes().size else -1}, want 3 old bytes")

    println(if (failures == 0) "nfru install: OK ($checks)" else "nfru install: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
