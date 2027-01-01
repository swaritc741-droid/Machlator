package com.K1rAQu.Machlator

import android.content.Context
import android.content.ContextWrapper
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.net.URLConnection
import java.net.URLStreamHandler
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlin.system.exitProcess

// when current.tmp -> current fails, the client that was installed stays installed and the failure is told.
// The real SteamHost.kt runs here. Its package download is answered by a test URLStreamHandler (no network, nothing of
// Valve's read), and rename(2) is failed by tests/test_library/rename_fault.c through dyld interposition.

/** The launcher pieces outside SteamRuntime.download: not reached in this test, present so the real SteamHost.kt compiles. */
object GameRemoval {
    fun gameRunning(ctx: Context): Boolean = false
}

object L10n {
    fun load(ctx: Context) {}
}

class LibraryActivity

/** android.jar's constructors throw "Stub!"; the test allocates this without one (testContext below). */
class TestContext : ContextWrapper(null) {
    companion object { var filesDirForTest: File? = null }
    override fun getApplicationContext(): Context = this
    override fun getFilesDir(): File = filesDirForTest!!
}

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

private class MemoryConnection(url: URL, private val bytes: ByteArray) : HttpURLConnection(url) {
    override fun connect() {}
    override fun disconnect() {}
    override fun usingProxy(): Boolean = false
    override fun getInputStream() = ByteArrayInputStream(bytes)
    override fun getResponseCode() = 200
}

private object MemoryHttps {
    val bodies = mutableMapOf<String, ByteArray>()
    fun install() {
        URL.setURLStreamHandlerFactory { protocol ->
            if (protocol != "https") null else object : URLStreamHandler() {
                override fun openConnection(url: URL): URLConnection {
                    val bytes = bodies[url.toString()] ?: throw IllegalStateException("no test answer for $url")
                    return MemoryConnection(url, bytes)
                }
            }
        }
    }
}

private fun zipOfPackage(): ByteArray {
    val out = ByteArrayOutputStream()
    ZipOutputStream(out).use { z ->
        for (name in SteamRuntimePackage.REQUIRED) {
            z.putNextEntry(ZipEntry(SteamRuntimePackage.FOLDER + name))
            z.write(byteArrayOf(1, 2, 3, 4))
            z.closeEntry()
        }
    }
    return out.toByteArray()
}

private fun testContext(): TestContext {
    val field = Class.forName("sun.misc.Unsafe").getDeclaredField("theUnsafe")
    field.isAccessible = true
    val unsafe = field.get(null)
    val allocate = unsafe.javaClass.getMethod("allocateInstance", Class::class.java)
    return allocate.invoke(unsafe, TestContext::class.java) as TestContext
}

private fun waitForDownload() {
    val until = System.currentTimeMillis() + 10_000
    while (SteamRuntime.busy != null && System.currentTimeMillis() < until) Thread.sleep(20)
    check("download worker ends", SteamRuntime.busy == null, "busy=${SteamRuntime.busy}")
}

fun main(args: Array<String>) {
    MemoryHttps.install()
    val files = File(args[0])
    files.deleteRecursively()
    files.mkdirs()
    TestContext.filesDirForTest = files
    val ctx = testContext()

    val zip = zipOfPackage()
    val p = SteamRuntimePackage.Package("2", "pkg.zip", zip.size.toLong(), SteamRuntimePackage.sha256(ByteArrayInputStream(zip)))
    MemoryHttps.bodies[p.url] = zip
    val available = SteamRuntime::class.java.getDeclaredField("available")
    available.isAccessible = true
    available.set(null, p)

    // Client 1 is installed before the update. Only runtime/current's rename is failed, so unpacking writes client 2.
    val runtime = File(files, "steam/runtime")
    val old = File(runtime, "1")
    old.mkdirs()
    for (name in SteamRuntimePackage.REQUIRED) File(old, name).writeBytes(byteArrayOf(9))
    File(runtime, "current").writeText("1")
    check("test setup: client 1 installed", SteamRuntime.installedVersion(ctx) == "1", "got ${SteamRuntime.installedVersion(ctx)}")

    SteamRuntime.download(ctx)
    waitForDownload()

    check("the failed update is told", SteamRuntime.lastError != null, "lastError=${SteamRuntime.lastError}")
    check("client 1 stays installed", SteamRuntime.installedVersion(ctx) == "1", "got ${SteamRuntime.installedVersion(ctx)}, want 1")
    check("client 1's files stay", SteamRuntimePackage.REQUIRED.all { File(old, it).isFile },
          "missing ${SteamRuntimePackage.REQUIRED.filter { !File(old, it).isFile }}")

    println(if (failures == 0) "steam runtime install: OK ($checks)" else "steam runtime install: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
