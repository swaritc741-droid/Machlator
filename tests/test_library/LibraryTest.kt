// PC test of the launcher's bundle readers (android-app/.../Plist.kt, MacBundle.kt) over the real game bundles on
// the developer's machine. Run by tests/test_library/run_library_test.py; the game folders are only read.
//
// Arguments: <folder with generated plists> then one "<expectation name>=<path to the .app>" per game that exists.

import com.K1rAQu.Machlator.FolderGames
import com.K1rAQu.Machlator.Icns
import com.K1rAQu.Machlator.LaunchScript
import com.K1rAQu.Machlator.MacBundles
import com.K1rAQu.Machlator.MachO
import com.K1rAQu.Machlator.Plist
import java.io.File
import kotlin.system.exitProcess

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (!ok) {
        failures++
        println("FAIL  $what${if (detail.isNotEmpty()) "  ($detail)" else ""}")
    }
}

private fun <T> eq(what: String, got: T, want: T) = check(what, got == want, "got '$got', want '$want'")

private class Expect(
    val bundleId: String, val name: String, val exe: String, val version: String, val icon: String, val iconSide: Int,
    val engine: String, val store: String,
)

// Checked against the bundles on 2026-12-05 (PLAN.md, "Реальные данные трёх игр").
private val EXPECT = mapOf(
    "cp2077" to Expect("com.cdprojektred.cyberpunk.gog", "Cyberpunk 2077: Ultimate", "Cyberpunk2077", "2.5.0",
        "AppIcon.icns", 256, "REDengine 4", "GOG"),
    "lop" to Expect("com.neowiz.game.lop", "Lies of P", "LiesofP", "1.5.0", "LOP.icns", 512, "UE 4.27", "Steam"),
    // No CFBundleDisplayName, and CFBundleName repeats the executable's name: the .app's name is the title.
    "stray" to Expect("com.annapurnainteractive.Stray", "Stray", "Stray-Mac-Shipping", "1.5", "Stray.icns",
        512, "UE 4.27", ""),
)

private fun be32(v: Int) = byteArrayOf((v ushr 24).toByte(), (v ushr 16).toByte(), (v ushr 8).toByte(), v.toByte())

private fun testGame(key: String, app: File) {
    val e = EXPECT.getValue(key)
    println("-- $key: $app")
    val b = MacBundles.inspect(app)
    check("$key: bundle read", b != null)
    if (b == null) return
    eq("$key: bundle id", b.bundleId, e.bundleId)
    eq("$key: name", b.name, e.name)
    eq("$key: executable", b.executable?.name, e.exe)
    eq("$key: version", b.version, e.version)
    eq("$key: icon file", b.iconFile?.name, e.icon)
    eq("$key: architecture", b.arch.describe(), "arm64")
    eq("$key: problem", b.problem, null)
    eq("$key: engine", b.engine, e.engine)
    eq("$key: store", b.store, e.store)
    eq("$key: data root", b.dataRoot, app.absoluteFile.parentFile)
    val pic = b.iconFile?.let { Icns.bestPng(it.readBytes()) }
    check("$key: icon has a PNG", pic != null)
    if (pic != null) {
        eq("$key: icon size", maxOf(pic.width, pic.height), e.iconSide)
        check("$key: icon is a PNG file", pic.png.size > 8 && pic.png[1] == 'P'.code.toByte() && pic.png[2] == 'N'.code.toByte())
        // A smaller limit picks a smaller picture, never nothing.
        val small = Icns.bestPng(b.iconFile.readBytes(), 128)
        check("$key: icon at most 128 px", small != null && maxOf(small.width, small.height) <= 128)
    }
    // The scan finds the bundle from the folder above it and from the bundle folder itself, and nothing inside it.
    val parent = app.absoluteFile.parentFile
    val found = MacBundles.scan(parent, 1)
    check("$key: found by a scan of ${parent.name}", found.any { it.appDir == app.absoluteFile },
        found.joinToString { it.appDir.name })
    eq("$key: a scan of the .app itself", MacBundles.scan(app).map { it.bundleId }, listOf(e.bundleId))
    // Case-insensitive lookup of the bundle's own folders.
    check("$key: Contents found in another case", MacBundles.child(app, "CONTENTS")?.isDirectory == true)
}

private fun testGeneratedPlists(dir: File) {
    println("-- generated plists: $dir")
    // Each real Info.plist as XML and as the binary form Python's plistlib wrote from it: the same dictionary.
    val pairs = dir.listFiles { f -> f.name.endsWith(".xml.plist") }.orEmpty()
    for (xml in pairs) {
        val bin = File(dir, xml.name.replace(".xml.plist", ".bin.plist"))
        val a = Plist.parseDict(xml.readBytes())
        val b = Plist.parseDict(bin.readBytes())
        check("${xml.name}: binary form recognised", Plist.isBinary(bin.readBytes()))
        eq("${xml.name}: same keys in XML and binary", b.keys.sorted(), a.keys.sorted())
        for (k in a.keys) {
            val va = a[k]
            val vb = b[k]
            if (va is String || va is Boolean || va is Long) eq("${xml.name}: $k", vb, va)
            if (va is List<*>) eq("${xml.name}: $k (array size)", (vb as? List<*>)?.size, va.size)
            if (va is Map<*, *>) eq("${xml.name}: $k (dict keys)", (vb as? Map<*, *>)?.keys?.map { it.toString() }?.sorted(),
                va.keys.map { it.toString() }.sorted())
        }
    }
    check("at least one real plist pair", pairs.isNotEmpty() || !File(dir, "expect_real").exists())

    // Synthetic: every value type, a non-ASCII string (UTF-16 in the binary form), long strings and many keys.
    for (form in listOf("xml", "bin")) {
        val d = Plist.parseDict(File(dir, "synthetic.$form.plist").readBytes())
        eq("synthetic.$form: ascii", d["ascii"], "Stray-Mac-Shipping")
        eq("synthetic.$form: unicode", d["unicode"], "Киберпанк 2077 — «Ultimate» ✓")
        eq("synthetic.$form: escaped", d["escaped"], "a < b & c > \"d\"")
        eq("synthetic.$form: int", d["int"], 5814786L)
        eq("synthetic.$form: negative", d["negative"], -42L)
        eq("synthetic.$form: big", d["big"], 1L shl 40)
        eq("synthetic.$form: real", d["real"], 15.5)
        eq("synthetic.$form: true", d["yes"], true)
        eq("synthetic.$form: false", d["no"], false)
        eq("synthetic.$form: long string", (d["long"] as? String)?.length, 300)
        eq("synthetic.$form: array", d["array"], listOf("arm64", "x86_64"))
        eq("synthetic.$form: nested", ((d["nested"] as? Map<*, *>)?.get("inner") as? Map<*, *>)?.get("leaf"), "ok")
        eq("synthetic.$form: data", (d["data"] as? ByteArray)?.toList(), listOf<Byte>(0, 1, 2, -1))
        eq("synthetic.$form: 40 keys", (d["many"] as? Map<*, *>)?.size, 40)
    }

    // Damaged input gives FormatException (or any exception inspect() catches), never a hang.
    val bin = File(dir, "synthetic.bin.plist").readBytes()
    var rejected = 0
    val cuts = listOf(0, 7, 8, 20, bin.size / 2, bin.size - 33, bin.size - 1)
    for (cut in cuts) {
        try {
            Plist.parseDict(bin.copyOf(cut))
        } catch (_: Plist.FormatException) {
            rejected++
        }
    }
    eq("truncated binary plists rejected", rejected, cuts.size)
    val garbage = bin.copyOf()
    for (i in garbage.size - 32 until garbage.size) garbage[i] = 0xFF.toByte()
    check("binary plist with a wrecked trailer rejected", runCatching { Plist.parseDict(garbage) }.isFailure)
    check("XML without an end rejected", runCatching { Plist.parseDict("<plist><dict><key>a</key>".toByteArray()) }.isFailure)
    check("not a plist rejected", runCatching { Plist.parseDict("hello".toByteArray()) }.isFailure)
}

private fun testMachO() {
    println("-- Mach-O headers")
    fun probe(bytes: ByteArray) = MachO.probe(bytes.copyOf(4096), bytes.size)
    val thinArm = byteArrayOf(0xCF.toByte(), 0xFA.toByte(), 0xED.toByte(), 0xFE.toByte(), 0x0C, 0, 0, 1)
    val thinX86 = byteArrayOf(0xCF.toByte(), 0xFA.toByte(), 0xED.toByte(), 0xFE.toByte(), 0x07, 0, 0, 1)
    eq("thin arm64", probe(thinArm).describe(), "arm64")
    check("thin x86_64 has no arm64", !probe(thinX86).hasArm64 && probe(thinX86).isMachO)
    eq("thin x86_64", probe(thinX86).describe(), "x86_64")
    // Old games: 32-bit Intel (the number little-endian) and PowerPC (big-endian). Programs, but not for this phone.
    val thin386 = byteArrayOf(0xCE.toByte(), 0xFA.toByte(), 0xED.toByte(), 0xFE.toByte(), 0x07, 0, 0, 0)
    eq("thin i386", probe(thin386).describe(), "i386")
    eq("thin ppc", probe(be32(0xFEEDFACE.toInt()) + be32(18)).describe(), "ppc")
    check("a 32-bit program has no arm64", probe(thin386).isMachO && !probe(thin386).hasArm64)
    // Universal: x86_64 + arm64, 20-byte slice records.
    val fat = be32(0xCAFEBABE.toInt()) + be32(2) +
        be32(MachO.CPU_X86_64) + be32(3) + be32(0x4000) + be32(100) + be32(14) +
        be32(MachO.CPU_ARM64) + be32(0) + be32(0x8000) + be32(100) + be32(14)
    eq("universal", probe(fat).describe(), "x86_64 + arm64 (universal)")
    check("universal has arm64", probe(fat).hasArm64)
    val fatX86 = be32(0xCAFEBABE.toInt()) + be32(1) + be32(MachO.CPU_X86_64) + be32(3) + be32(0x4000) + be32(100) + be32(14)
    check("universal with x86_64 only has no arm64", probe(fatX86).isMachO && !probe(fatX86).hasArm64)
    // Games for Intel Macs: a switch, off by default (IntelGames.kt).
    eq("what runs here", listOf(thinArm, thinX86, thin386, fat, fatX86).map { probe(it).runs }, listOf(MachO.CPU_ARM64, null, null, MachO.CPU_ARM64, null))
    MachO.intelRuns = true
    eq("what runs with Intel games on", listOf(thinArm, thinX86, thin386, fat, fatX86).map { probe(it).runs },
        listOf(MachO.CPU_ARM64, MachO.CPU_X86_64, null, MachO.CPU_ARM64, MachO.CPU_X86_64))
    MachO.intelRuns = false
    // A Java class file starts with the same magic; its "count" is the class file version.
    val javaClass = be32(0xCAFEBABE.toInt()) + be32(52) + ByteArray(64)
    check("a Java class file is not Mach-O", !probe(javaClass).isMachO)
    check("a text file is not Mach-O", !probe("#!/bin/sh\necho".toByteArray()).isMachO)
    check("an empty file is not Mach-O", !MachO.probe(ByteArray(4096), 0).isMachO)
}

// A thin arm64 Mach-O header of the given file type (2 = MH_EXECUTE, 6 = MH_DYLIB), padded.
private fun thinArm64(fileType: Int): ByteArray {
    fun le32(v: Int) = byteArrayOf(v.toByte(), (v ushr 8).toByte(), (v ushr 16).toByte(), (v ushr 24).toByte())
    return le32(0xFEEDFACF.toInt()) + le32(MachO.CPU_ARM64) + le32(0) + le32(fileType) + ByteArray(64)
}

// Aspyr's Game Guide (Civilization VI): CFBundleExecutable is a launcher that execv()s GameGuide's play executable.
private fun testGameGuide(tmp: File) {
    println("-- Game Guide launcher (synthetic bundle)")
    tmp.deleteRecursively()
    val app = File(tmp, "Civ6.app")
    val macos = File(app, "Contents/MacOS").apply { mkdirs() }
    fun plist(guide: String) = File(app, "Contents/Info.plist").writeText(
        """<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict>
        <key>CFBundleExecutable</key><string>Civ6_Exe</string><key>CFBundleIdentifier</key><string>com.aspyr.civ6.steam</string>
        $guide</dict></plist>""")
    plist("""<key>GameGuide</key><dict><key>AppStorePlayExecutable</key><string>/Contents/MacOS/Civ6_Exe_Child</string>
        <key>SteamDefaultPlayExecutable</key><string>/Contents/MacOS/Civ6_Exe_Child</string></dict>""")
    File(macos, "Civ6_Exe").writeBytes(thinArm64(MachO.MH_EXECUTE))
    // Universal x86_64 + arm64, the arm64 slice at 0x1000.
    val fat = be32(0xCAFEBABE.toInt()) + be32(2) +
        be32(MachO.CPU_X86_64) + be32(3) + be32(0x800) + be32(80) + be32(12) +
        be32(MachO.CPU_ARM64) + be32(0) + be32(0x1000) + be32(80) + be32(12)
    File(macos, "Civ6_Exe_Child").writeBytes(fat + ByteArray(0x1000 - fat.size) + thinArm64(MachO.MH_EXECUTE))
    File(macos, "libtbb.dylib").writeBytes(thinArm64(6))
    File(macos, "GameCore_XP2.dll").writeBytes(thinArm64(6))
    eq("arm64 file type of a universal executable", MachO.fileType(File(macos, "Civ6_Exe_Child")), MachO.MH_EXECUTE)
    eq("arm64 file type of a dylib", MachO.fileType(File(macos, "libtbb.dylib")), 6)
    val b = MacBundles.inspect(app)
    eq("Game Guide: the game's executable", b?.executable?.name, "Civ6_Exe_Child")
    eq("Game Guide: problem", b?.problem, null)
    eq("Game Guide: launcher", MacBundles.gameGuideLauncher(app)?.name, "Civ6_Exe")
    eq("Game Guide: what can be started (no launcher, no libraries)", MacBundles.launchTargets(app).map { it.file.name },
        listOf("Civ6_Exe_Child"))
    // The play executable missing: the bundle's own executable, as before.
    File(macos, "Civ6_Exe_Child").delete()
    eq("Game Guide without its play executable", MacBundles.inspect(app)?.executable?.name, "Civ6_Exe")
    eq("no launcher then", MacBundles.gameGuideLauncher(app), null)
    // No GameGuide dictionary: CFBundleExecutable; libraries are still not offered.
    File(macos, "Other").writeBytes(thinArm64(MachO.MH_EXECUTE))
    plist("")
    eq("no Game Guide", MacBundles.inspect(app)?.executable?.name, "Civ6_Exe")
    eq("no Game Guide: what can be started", MacBundles.launchTargets(app).map { it.file.name }, listOf("Civ6_Exe", "Other"))
    tmp.deleteRecursively()
}

// Valheim (Steam): CFBundleExecutable "load" execl()s a program of the bundle Contents/Game/valheim.app.
private fun testStubLauncher(tmp: File) {
    println("-- stub launcher (synthetic bundle)")
    tmp.deleteRecursively()
    val app = File(tmp, "valheim_Steam.app")
    val inner = File(app, "Contents/Game/valheim.app")
    fun plist(dir: File, exe: String, id: String, extra: String = "") = File(dir, "Contents/Info.plist").writeText(
        """<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>$exe</string>
        <key>CFBundleIdentifier</key><string>$id</string>$extra</dict></plist>""")
    val load = File(app, "Contents/MacOS/load").apply { parentFile.mkdirs() }
    val game = File(inner, "Contents/MacOS/Valheim").apply { parentFile.mkdirs() }
    File(inner, "Contents/Frameworks").mkdirs()
    File(inner, "Contents/Frameworks/UnityPlayer.dylib").writeBytes(thinArm64(6))
    File(inner, "Contents/Frameworks/libsteam_api.dylib").writeBytes(thinArm64(6))
    plist(app, "load", "com.coffeestain.valheim-steam")
    plist(inner, "Valheim", "com.test.valheim", "<key>CFBundleGetInfoString</key><string>Unity Player version 6000.0.61f1 (abc).</string>")
    game.writeBytes(thinArm64(MachO.MH_EXECUTE))
    fun launcher(vararg strings: String) = load.writeBytes(thinArm64(MachO.MH_EXECUTE) +
        strings.joinToString("\u0000", "\u0000", "\u0000").toByteArray(Charsets.ISO_8859_1))
    fun exe() = MacBundles.inspect(app)?.executable?.absoluteFile

    launcher("xattr -cr '%s/../Game'", "%s/../Game/valheim.app/Contents/MacOS/Valheim", "_execl", "_system")
    val b = MacBundles.inspect(app)
    eq("stub: the game's executable", b?.executable?.absoluteFile, game.absoluteFile)
    eq("stub: the outer bundle stays the game's", b?.bundleId, "com.coffeestain.valheim-steam")
    eq("stub: app dir", b?.appDir, app.absoluteFile)
    eq("stub: problem", b?.problem, null)
    eq("stub: engine of the nested bundle", b?.engine, "Unity 6000.0.61f1")
    eq("stub: store of the nested bundle", b?.store, "Steam")
    eq("stub: one thing to start", MacBundles.launchTargets(app).map { it.file to it.main }, listOf(game.absoluteFile to true))
    launcher("%s/VALHEIM.app/Contents/MacOS/%s", "_execv")
    eq("stub: another case, the name a format", exe(), game.absoluteFile)
    // Not such a launcher: the bundle's own executable, as before.
    launcher("%s/../Game/valheim.app/Contents/MacOS/Valheim", "_system")
    eq("no exec import", exe(), load.absoluteFile)
    launcher("%s/../Game/other.app/Contents/MacOS/Valheim", "_execl")
    eq("the named bundle is missing", exe(), load.absoluteFile)
    launcher("%s/../Game/valheim.app/Contents/MacOS/CrashReporter", "_execl")
    File(game.parentFile, "CrashReporter").writeBytes(thinArm64(MachO.MH_EXECUTE))
    eq("a tool is not the game", exe(), load.absoluteFile)
    launcher("%s/../Game/valheim.app/Contents/MacOS/Valheim", "_execl", "x".repeat(1 shl 20))
    eq("a large executable is a game, not a launcher", exe(), load.absoluteFile)
    // The program it starts has no arm64 code: the reason names that program.
    launcher("%s/../Game/valheim.app/Contents/MacOS/Valheim", "_execl")
    game.writeBytes(byteArrayOf(0xCF.toByte(), 0xFA.toByte(), 0xED.toByte(), 0xFE.toByte(), 0x07, 0, 0, 1) + ByteArray(64))
    check("x86_64 only: the problem says so", MacBundles.inspect(app)?.problem?.contains("x86_64 only") == true)
    MachO.intelRuns = true
    eq("x86_64 only, Intel games on: no problem", MacBundles.inspect(app)?.problem, null)
    MachO.intelRuns = false
    tmp.deleteRecursively()
}

// A program whose main() is SwiftUI's (Jacob Mod Manager, issue 158) is not a game.
private fun testSwiftUiProgram(tmp: File) {
    println("-- a SwiftUI program (synthetic bundle)")
    tmp.deleteRecursively()
    val app = File(tmp, "Tool.app")
    val macos = File(app, "Contents/MacOS").apply { mkdirs() }
    File(app, "Contents/Info.plist").writeText(
        """<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>Tool</string>
        <key>CFBundleIdentifier</key><string>com.test.tool</string></dict></plist>""")
    fun le32(v: Int) = byteArrayOf(v.toByte(), (v ushr 8).toByte(), (v ushr 16).toByte(), (v ushr 24).toByte())
    // Load commands: one library, and the names either behind the chained fixups or the symbol table.
    fun program(library: String, names: String, chained: Boolean, gap: Int = 0): ByteArray {
        val path = library.toByteArray() + ByteArray(8 - library.length % 8)
        val dylib = le32(0xC) + le32(24 + path.size) + le32(24) + le32(0) + le32(0) + le32(0) + path
        val text = ByteArray(gap) + names.toByteArray(Charsets.ISO_8859_1)
        val at = 32 + dylib.size + if (chained) 16 else 24
        val table = if (chained) le32(0x80000034.toInt()) + le32(16) + le32(at) + le32(text.size)
            else le32(2) + le32(24) + le32(0) + le32(0) + le32(at) + le32(text.size)
        return le32(0xFEEDFACF.toInt()) + le32(MachO.CPU_ARM64) + le32(0) + le32(MachO.MH_EXECUTE) + le32(2) +
            le32(dylib.size + table.size) + le32(0) + le32(0) + dylib + table + text
    }
    val ui = "/System/Library/Frameworks/SwiftUI.framework/Versions/A/SwiftUI"
    val main = "\u0000_\$s7SwiftUI4ViewMp\u0000_\$s7SwiftUI3AppPAAE4mainyyFZ\u0000"
    val exe = File(macos, "Tool")
    fun said(bytes: ByteArray): Boolean { exe.writeBytes(bytes); return MacBundles.inspect(app)?.problem?.contains("SwiftUI") == true }
    check("its main() is SwiftUI's", said(program(ui, main, chained = true)))
    check("the same by the symbol table", said(program(ui, main, chained = false)))
    check("the name across two pieces of the file", said(program(ui, main, chained = true, gap = (1 shl 18) - 30)))
    val b = MacBundles.inspect(app)
    check("in three languages", b?.problemRu?.contains("SwiftUI") == true && b.problemUk?.contains("SwiftUI") == true)
    check("a game that only draws a view with it", !said(program(ui, "\u0000_\$s7SwiftUI4ViewMp\u0000", chained = true)))
    check("without the library the name says nothing", !said(program("/usr/lib/libSystem.B.dylib", main, chained = true)))
    check("a file cut short", !said(program(ui, main, chained = true).copyOf(60)))
    val whole = program(ui, main, chained = true)
    val universal = byteArrayOf(0xCA.toByte(), 0xFE.toByte(), 0xBA.toByte(), 0xBE.toByte()) + be32(1) + be32(MachO.CPU_ARM64) + be32(0) +
        be32(4096) + be32(whole.size) + be32(12)
    check("a universal file", said(universal.copyOf(4096) + whole))
    File(macos, "dmhost").writeBytes(thinArm64(MachO.MH_EXECUTE))
    check("the game's program stands beside it", !said(whole))
    tmp.deleteRecursively()
}

/** A program of [size] bytes of code, made of [fill]. */
private fun programOf(f: java.io.File, size: Int, fill: (Int) -> Byte) {
    val b = java.nio.ByteBuffer.allocate(4096 + size).order(java.nio.ByteOrder.LITTLE_ENDIAN)
    b.putInt(0xFEEDFACF.toInt()).putInt(MachO.CPU_ARM64).putInt(0).putInt(2).putInt(2).putInt(152 + 24).putInt(0).putInt(0)
    b.putInt(0x19).putInt(152).put("__TEXT".toByteArray().copyOf(16)).putLong(0x100000000L).putLong(4096L + size).putLong(0).putLong(4096L + size)
    b.putInt(5).putInt(5).putInt(1).putInt(0)
    b.put("__text".toByteArray().copyOf(16)).put("__TEXT".toByteArray().copyOf(16)).putLong(0x100001000L).putLong(size.toLong()).putInt(4096)
    b.position(32 + 152)
    b.putInt(0x80000028.toInt()).putInt(24).putLong(4096).putLong(0)
    for (i in 0 until size) b.put(4096 + i, fill(i))
    f.writeBytes(b.array())
}

private fun testEncryptedProgram(tmp: java.io.File) {
    println("-- a program whose code is encrypted")
    tmp.mkdirs()
    val random = java.util.Random(7)
    val f = java.io.File(tmp, "program")
    programOf(f, 3 shl 20) { random.nextInt(256).toByte() }
    check("a program of noise is encrypted", MachO.isEncrypted(f))
    programOf(f, 3 shl 20) { (it % 97 + if (it % 5 == 0) random.nextInt(60) else 0).toByte() }
    check("ordinary code is not", !MachO.isEncrypted(f))
    programOf(f, 3 shl 20) { if (it < 70000) (it % 97).toByte() else random.nextInt(256).toByte() }
    check("a program that begins with plain code opens the rest itself", !MachO.isEncrypted(f))
}

// A game that comes as a folder without an .app (tModLoader): .NET is put beside it and an .app that starts it.
private fun testFolderGame(tmp: File) {
    println("-- a game without an .app (synthetic folder)")
    tmp.deleteRecursively()
    val dir = File(tmp, "Games/tModLoader")
    val g = FolderGames.ofSteam(1281930)!!
    fun put(path: String, text: String) = File(dir, path).apply { parentFile.mkdirs() }.writeText(text)
    val config = { v: String -> "{\n  \"runtimeOptions\": {\n    \"tfm\": \"net8.0\",\n    \"framework\": {\n      \"name\": \"Microsoft.NETCore.App\",\n      \"version\": \"$v\"\n    },\n    \"configProperties\": {}\n  }\n}\n" }
    put("tModLoader.dll", "MZ")
    check("not without its other files", FolderGames.inFolder(dir) == null)
    put("tModLoader.runtimeconfig.json", config("8.0.0"))
    put("LaunchUtils/ScriptCaller.sh", "#!/usr/bin/env bash\n")
    check("told by its files", FolderGames.inFolder(dir) === g)
    check("told by a store's list, in any case", FolderGames.among(listOf("a", "TMODLOADER.dll", "tmodloader.runtimeconfig.json", "LaunchUtils/scriptcaller.sh")) === g)
    check("another game is not", FolderGames.among(listOf("Terraria.app/Contents/Info.plist")) == null)
    eq("the version of .NET", FolderGames.dotnetVersion(config("8.0.11")), "8.0.11")
    eq("a version that is a path is none", FolderGames.dotnetVersion(config("../8.0")), null)
    var asked = ArrayList<String>()
    fun prepare(names: (String) -> List<String>) = FolderGames.prepare(dir, g, { url -> asked += url; ByteArray(0).inputStream() },
        { _, each -> for (n in names(asked.last().substringAfter("/Runtime/").substringBefore('/'))) each(n, thinArm64(MachO.MH_EXECUTE).inputStream()) }) {}
    val whole = { v: String -> listOf("./dotnet", "./host/fxr/$v/libhostfxr.dylib", "./shared/Microsoft.NETCore.App/$v/libcoreclr.dylib") }
    check("a name that leads out of the archive is refused", runCatching { prepare { listOf("../../evil") } }.isFailure && !File(tmp, "Games/evil").exists())
    check("an archive without the runtime is refused", runCatching { prepare { listOf("./LICENSE.txt") } }.isFailure)
    asked = ArrayList()
    prepare(whole)
    eq("asked of Microsoft", asked.toList(), listOf("https://builds.dotnet.microsoft.com/dotnet/Runtime/8.0.0/dotnet-runtime-8.0.0-osx-arm64.tar.gz"))
    val b = MacBundles.scan(File(tmp, "Games")).singleOrNull()
    eq("one game is found", b?.name, "tModLoader")
    eq("by its own id", b?.bundleId, "net.tmodloader.tModLoader")
    // Read as on the phone, where a path has no drive letter.
    val script = LaunchScript.parse(File(b!!.appDir, "Contents/MacOS/launch.sh").readText(), "/sdcard/Games/tModLoader/tModLoader.app/Contents/MacOS/launch.sh")
    eq("it starts .NET", script.executable, "/sdcard/Games/tModLoader/dotnet_arm64/dotnet")
    eq("with the game", script.args, listOf("tModLoader.dll", "-steam"))
    eq("in its folder", script.workDir, "/sdcard/Games/tModLoader")
    eq("with its libraries", script.env, linkedMapOf("DYLD_LIBRARY_PATH" to "/sdcard/Games/tModLoader/Libraries/Native/OSX", "DOTNET_ROLL_FORWARD" to "Disable"))
    eq("every word of the script is understood", script.notes, emptyList<String>())
    prepare(whole)
    eq("nothing is fetched twice", asked.size, 1)
    put("tModLoader.runtimeconfig.json", config("8.0.22"))
    prepare(whole)
    check("another version takes its place", asked.size == 2 && FolderGames.hasDotnet(dir, "8.0.22") && !FolderGames.hasDotnet(dir, "8.0.0"))
    tmp.deleteRecursively()
}

private fun testIcns() {
    println("-- icns")
    check("not an icns", Icns.bestPng("hello, this is not an icon".toByteArray()) == null)
    // "icns" with a chunk whose length runs past the end: no picture, no exception.
    val bad = "icns".toByteArray() + be32(100) + "ic07".toByteArray() + be32(1 shl 20) + ByteArray(40)
    check("icns with a chunk past the end", Icns.bestPng(bad) == null)
    val zero = "icns".toByteArray() + be32(16) + "ic07".toByteArray() + be32(0)
    check("icns with a zero-length chunk ends", Icns.bestPng(zero) == null)

    fun chunk(type: String, data: ByteArray) = type.toByteArray() + be32(data.size + 8) + data
    fun icns(vararg c: ByteArray): ByteArray {
        val body = c.fold(ByteArray(0)) { a, b -> a + b }
        return "icns".toByteArray() + be32(body.size + 8) + body
    }
    // One plane of n equal bytes, packed in runs of up to 130.
    fun run(value: Int, n: Int): ByteArray {
        var out = ByteArray(0)
        var left = n
        while (left > 0) {
            val k = if (left > 130 && left - 130 < 3) 127 else minOf(left, 130)
            out += byteArrayOf((0x80 + k - 3).toByte(), value.toByte())
            left -= k
        }
        return out
    }
    fun decode(p: Icns.Picture?): java.awt.image.BufferedImage? =
        p?.let { javax.imageio.ImageIO.read(java.io.ByteArrayInputStream(it.png)) }
    val n128 = 128 * 128
    val mask = ByteArray(n128) { if (it < 128) 0 else 0xFF.toByte() }
    val it32 = chunk("it32", ByteArray(4) + run(0x11, n128) + run(0x22, n128) + run(0x33, n128))
    val big = decode(Icns.bestPng(icns(it32, chunk("t8mk", mask))))
    eq("it32: size", big?.width to big?.height, 128 to 128)
    eq("it32: colour", big?.getRGB(5, 5)?.let { "%08x".format(it) }, "ff112233")
    eq("it32: the mask is its alpha", big?.getRGB(5, 0)?.ushr(24), 0)
    // Bytes as they are: 32 x 32 in pieces of 128, no mask: opaque.
    val literal = ByteArray(3 * 1024) { (it % 251).toByte() }
    val packed = (0 until literal.size step 128).fold(ByteArray(0)) { a, o -> a + byteArrayOf(127) + literal.copyOfRange(o, o + 128) }
    val small = decode(Icns.bestPng(icns(chunk("il32", packed))))
    eq("il32: a pixel", small?.getRGB(7, 3)?.let { "%08x".format(it) },
        "ff%02x%02x%02x".format((103 % 251), (1024 + 103) % 251, (2048 + 103) % 251))
    val argb = decode(Icns.bestPng(icns(chunk("ic04", "ARGB".toByteArray() + run(0x80, 256) + run(1, 256) + run(2, 256) + run(3, 256)))))
    eq("ic04: a pixel", argb?.getRGB(1, 1)?.let { "%08x".format(it) }, "80010203")
    check("it32 cut short", Icns.bestPng(icns(it32.copyOf(60).also { be32(60).copyInto(it, 4) })) == null)
    val png = Icns.bestPng(icns(it32))!!.png
    check("a PNG called .icns", Icns.bestPng(png)?.width == 128)
    check("a larger PNG is taken first", Icns.bestPng(icns(chunk("il32", packed), chunk("ic07", png)))?.png.contentEquals(png))
    check("describe", Icns.describe(icns(it32)).startsWith("it32:"), Icns.describe(icns(it32)))
}

fun main(args: Array<String>) {
    val generated = File(args[0])
    testMachO()
    testIcns()
    testGeneratedPlists(generated)
    testGameGuide(File(generated, "gameguide"))
    testStubLauncher(File(generated, "stub"))
    testSwiftUiProgram(File(generated, "swiftui"))
    testFolderGame(File(generated, "folder_game"))
    testEncryptedProgram(File(generated, "encrypted"))
    var games = 0
    for (arg in args.drop(1)) {
        val (key, path) = arg.split("=", limit = 2)
        testGame(key, File(path))
        games++
    }
    println("\n$checks checks, $failures failed, $games of ${EXPECT.size} game bundles read")
    exitProcess(if (failures == 0) 0 else 1)
}
