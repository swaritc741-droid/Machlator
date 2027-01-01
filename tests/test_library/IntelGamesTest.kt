package com.K1rAQu.Machlator

import android.content.Context
import android.content.ContextWrapper
import android.content.pm.PackageInfo
import android.content.pm.PackageManager
import android.content.res.AssetManager
import android.view.View
import android.widget.LinearLayout
import android.widget.Switch
import android.widget.TextView
import java.io.File
import java.io.IOException
import kotlin.system.exitProcess

// when name.part -> name fails, IntelGames.libraries removes the unfinished part file and says IOException; the
// caller's runCatching fallback writes the failure to MLR_X86. The real IntelGames.kt runs here, with rename(2)
// failed by tests/test_library/rename_fault.c through dyld interposition.

/** The launcher pieces outside IntelGames.libraries: not reached in this test, present so the real IntelGames.kt compiles. */
object MachO {
    var intelRuns = false
}

object LogStorage {
    const val PREFS_NAME = "machlator_prefs"
}

object StoreLog {
    fun i(tag: String, line: String) = Unit
}

object MachlatorJni {
    @JvmStatic
    fun nativeSpeedTest(program: String, order: Int): String = ""
}

object Ui {
    const val TEXT = 1
    const val MUTED = 2
}

class UiKit {
    fun note(text: String): View = TODO()
    fun section(text: String, first: Boolean = false): TextView = TODO()
    fun rows(vararg views: View): LinearLayout = TODO()
    fun action(title: String, desc: String, value: String = "", color: Int = Ui.TEXT, valueColor: Int = Ui.MUTED,
               onClick: (() -> Unit)?): LinearLayout = TODO()
    fun panelLp(): LinearLayout.LayoutParams = TODO()
    fun toggle(title: String, desc: String, checked: Boolean, onChange: (Boolean) -> Unit): Pair<LinearLayout, Switch> = TODO()
    fun stat(key: String, value: String, valueColor: Int): LinearLayout = TODO()
}

/** android.jar's constructors throw "Stub!"; the test allocates this without one (testContext below). */
class TestContext : ContextWrapper(null) {
    companion object {
        var filesDirForTest: File? = null
        var assetsForTest: AssetManager? = null
        var packageManagerForTest: PackageManager? = null
    }

    override fun getApplicationContext(): Context = this
    override fun getFilesDir(): File = filesDirForTest!!
    override fun getAssets(): AssetManager = assetsForTest!!
    override fun getPackageManager(): PackageManager = packageManagerForTest!!
    override fun getPackageName(): String = "com.K1rAQu.Machlator"
}

class PackageManager(private val updated: Long) : PackageManager() {
    override fun getPackageInfo(packageName: String, flags: Int): PackageInfo = PackageInfo().also { it.lastUpdateTime = updated }
}

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

private fun testContext(): TestContext {
    val field = Class.forName("sun.misc.Unsafe").getDeclaredField("theUnsafe")
    field.isAccessible = true
    val unsafe = field.get(null)
    val allocate = unsafe.javaClass.getMethod("allocateInstance", Class::class.java)
    return allocate.invoke(unsafe, TestContext::class.java) as TestContext
}

fun main(args: Array<String>) {
    val files = File(args[0])
    files.deleteRecursively()
    files.mkdirs()
    val build = 4242L
    val name = "libfoo.so"
    TestContext.filesDirForTest = files
    TestContext.assetsForTest = AssetManager(mapOf("x86/$name" to byteArrayOf(1, 2, 3)))
    TestContext.packageManagerForTest = PackageManager(build)
    val ctx = testContext()

    val result = runCatching { IntelGames.libraries(ctx) }
    val dir = File(files, "x86/$build")
    val part = File(dir, "$name.part")
    val file = File(dir, name)
    val failed = result.exceptionOrNull()

    check("the failed rename is an IOException", failed is IOException, "got ${failed?.javaClass?.name}, result=$result")
    check("the unfinished .part is removed", !part.exists(), "exists=${part.exists()}")
    check("no library path is handed out", result.getOrNull() == null, "got ${result.getOrNull()}, target exists=${file.exists()}")

    val caller = File(args[1]).readText().replace(Regex("\\s+"), " ")
    val call = "nativeSetIntelLibraries(runCatching { IntelGames.libraries(this) }"
    val at = caller.indexOf(call)
    val chain = if (at < 0) "" else caller.substring(at, minOf(at + 500, caller.length))
    val logAt = chain.indexOf(".onFailure { android.util.Log.w(\"MLR_X86\"")
    val defaultAt = chain.indexOf(".getOrDefault(\"\"))")
    val logged = logAt >= 0 && defaultAt > logAt
    check("the caller logs the failure it falls back from", logged)

    println(if (failures == 0) "intel games libraries: OK ($checks)" else "intel games libraries: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
