package com.K1rAQu.Machlator

import android.content.Context
import android.content.ContextWrapper
import java.io.File
import java.util.Properties
import kotlin.system.exitProcess

// when both renames fail, SettingsFile.merge reports false and keeps the old file; ControlStore.save keeps
// controls.json too (the same write+rename form). The real SettingsFile.kt, ControlProfiles.kt and ControlModel.kt run
// here, with rename(2) failed by tests/test_library/rename_fault.c.

/** launcher pieces outside the write path, present so the real ControlProfiles.kt compiles */
class GameEntry(val appDir: String = "", val profileId: String = "")

object GameLibrary {
    var current: GameEntry? = null
    fun currentDir(ctx: Context): File = ctx.filesDir
}

object GameProfiles {
    fun isNintendo(appDir: File): Boolean = false
    fun hasOwnKeyboardLayout(profileId: String): Boolean = false
}

object LiveSettings {
    const val SCHEME_TOUCH = 1
    class Loaded(val controlScheme: Int = 0)
    fun load(ctx: Context): Loaded = Loaded()
}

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

private fun testContext(): TestContext {
    val field = Class.forName("sun.misc.Unsafe").getDeclaredField("theUnsafe")
    field.isAccessible = true
    val unsafe = field.get(null)
    val allocate = unsafe.javaClass.getMethod("allocateInstance", Class::class.java)
    return allocate.invoke(unsafe, TestContext::class.java) as TestContext
}

fun main(args: Array<String>) {
    val dir = File(args[0])
    dir.deleteRecursively()
    dir.mkdirs()
    TestContext.filesDirForTest = dir
    val ctx = testContext()

    val settings = File(dir, "live.settings")
    val oldSettings = "old=kept\n"
    settings.writeText(oldSettings)
    val mine = Properties().also { it.setProperty("new", "written") }
    val ok = SettingsFile.merge(settings, mine, Properties())
    check("merge reports the failed write", !ok, "got $ok, want false")
    check("the old settings file stays", settings.isFile && settings.readText() == oldSettings,
          "exists=${settings.isFile} text=<${if (settings.isFile) settings.readText() else ""}>, want <${oldSettings.trimEnd()}>")

    val controls = File(dir, "controls.json")
    val oldControls = "old controls\n"
    controls.writeText(oldControls)
    ControlStore.save(ctx, ControlProfiles(mutableListOf(), ""))
    check("the old controls file stays", controls.isFile && controls.readText() == oldControls,
          "exists=${controls.isFile} text=<${if (controls.isFile) controls.readText() else ""}>, want <${oldControls.trimEnd()}>")

    println(if (failures == 0) "atomic writes: OK ($checks)" else "atomic writes: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
