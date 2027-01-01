// PC test of three Android-free pieces of the launcher (0.2.19):
//  - DownloadControl: what a tap and the cross on a download's card do, and what becomes of a cancelled download;
//  - SteamRegions: Steam's list of download regions (app 7's client_cell_list) and their readable names;
//  - SteamRuntimePackage: Valve's client manifest, the package checksum, the unpacking rules, the token's SteamID;
//  - StoreListing (0.3.98): how a game of a store's list stands on the phone and whether the list shows it.
// Run by tests/test_library/run_store_logic_test.py. The manifest and appinfo samples are written here in the shape
// Valve's files have; no file of Valve's is used.

import com.K1rAQu.Machlator.DownloadControl
import com.K1rAQu.Machlator.DownloadControl.Phase
import com.K1rAQu.Machlator.SteamRegions
import com.K1rAQu.Machlator.SteamRuntimePackage
import com.K1rAQu.Machlator.StoreListing
import com.K1rAQu.Machlator.StoreListing.State
import com.K1rAQu.Machlator.HttpRedirect
import com.K1rAQu.Machlator.TlsNames
import com.K1rAQu.Machlator.WrapperCheck
import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

private fun <T> eq(what: String, got: T, want: T) = check(what, got == want, "got <$got>, want <$want>")

fun downloadControlTests() {
    // A tap pauses what runs or waits, continues what is paused or stopped.
    eq("tap running", DownloadControl.tap(Phase.RUNNING, stopping = false, discarding = false), DownloadControl.Tap.PAUSE)
    eq("tap preparing", DownloadControl.tap(Phase.PREPARING, false, false), DownloadControl.Tap.PAUSE)
    eq("tap queued", DownloadControl.tap(Phase.QUEUED, false, false), DownloadControl.Tap.PAUSE)
    eq("tap paused", DownloadControl.tap(Phase.PAUSED, false, false), DownloadControl.Tap.RESUME)
    eq("tap failed", DownloadControl.tap(Phase.FAILED, false, false), DownloadControl.Tap.RESUME)
    // While a pause is under way a second tap does not undo it (0.2.18: taps seemed to do nothing).
    eq("tap while pausing", DownloadControl.tap(Phase.RUNNING, stopping = true, discarding = false), DownloadControl.Tap.NONE)
    eq("tap while cancelling", DownloadControl.tap(Phase.RUNNING, true, discarding = true), DownloadControl.Tap.NONE)
    eq("tap paused, stop flag left over", DownloadControl.tap(Phase.PAUSED, stopping = true, discarding = false), DownloadControl.Tap.RESUME)
    // The cross: now for what does not run; stop first, then remove, for what runs.
    eq("cross running", DownloadControl.cross(Phase.RUNNING, false), DownloadControl.Cross.STOP_THEN_DISCARD)
    eq("cross preparing", DownloadControl.cross(Phase.PREPARING, false), DownloadControl.Cross.STOP_THEN_DISCARD)
    eq("cross paused", DownloadControl.cross(Phase.PAUSED, false), DownloadControl.Cross.DISCARD_NOW)
    eq("cross failed", DownloadControl.cross(Phase.FAILED, false), DownloadControl.Cross.DISCARD_NOW)
    eq("cross queued", DownloadControl.cross(Phase.QUEUED, false), DownloadControl.Cross.DISCARD_NOW)
    eq("cross twice", DownloadControl.cross(Phase.RUNNING, true), DownloadControl.Cross.NONE)
    // The worker ends.
    val queue = listOf("run", "a", "paused", "b", "c")
    val waits = { s: String -> s.length == 1 }
    eq("sooner: past what does not wait", DownloadControl.sooner(queue, "b", waits), listOf("run", "b", "paused", "a", "c"))
    eq("sooner: one place at a time", DownloadControl.sooner(queue, "c", waits), listOf("run", "a", "paused", "c", "b"))
    eq("sooner: the first stays", DownloadControl.sooner(queue, "a", waits), queue)
    eq("sooner: not one that does not wait", DownloadControl.sooner(queue, "paused", waits), queue)
    eq("sooner: not one that has gone", DownloadControl.sooner(queue, "z", waits), queue)
    eq("ended, cancelled", DownloadControl.afterWorker(installed = false, discarding = true), DownloadControl.After.DISCARD)
    eq("ended, paused", DownloadControl.afterWorker(false, false), DownloadControl.After.KEEP)
    eq("ended installed, cancel too late", DownloadControl.afterWorker(true, true), DownloadControl.After.INSTALLED)
    // What a cancel deletes: never anything but the store's files in a folder that was there before.
    eq("own folder: all", DownloadControl.filesToDelete(listOf("A.app/x"), createdByDownload = true), null)
    eq("folder was there: the list", DownloadControl.filesToDelete(listOf("A.app/x", "A.app/y"), false), listOf("A.app/x", "A.app/y"))
    eq("folder was there, no list: nothing", DownloadControl.filesToDelete(null, false), emptyList<String>())
    eq("unknown (before 0.2.19), list known: the list", DownloadControl.filesToDelete(listOf("a"), null), listOf("a"))
    eq("unknown, no list: the folder (as the dialog says)", DownloadControl.filesToDelete(null, null), null)
    eq("paths leaving the folder dropped", DownloadControl.filesToDelete(listOf("../x", "/etc/y", "a/../../z", "ok/f"), false), listOf("ok/f"))
}

private val APP7 = """
"7"
{
	"common"
	{
		"name"		"Steam Client"
	}
	"config"
	{
		"client_cell_list"
		{
			"1"
			{
				"loc_name"		"us_chicago"
			}
			"5"
			{
				"loc_name"		"de_frankfurt"
			}
			"7"
			{
				"loc_name"		"ru_moscow"
			}
			"31"
			{
				"loc_name"		"us_seattle"
			}
			"29"
			{
				"loc_name"		"iceland"
			}
			"73"
			{
				"loc_name"		"ua_kiev"
			}
			"127"
			{
				"loc_name"		"ua_dubai"
			}
			"4"
			{
				"loc_name"		"uk_london"
			}
			"172"
			{
				"loc_name"		"caucasus"
			}
			"25"
			{
				"loc_name"		"br_sao_paulo"
			}
		}
		"other"		"x"
	}
}
""".trimIndent()

fun regionTests() {
    val list = SteamRegions.parse(APP7)
    eq("regions read", list.size, 10)
    eq("cell 5 token", list.firstOrNull { it.cell == 5 }?.token, "de_frankfurt")
    eq("no list", SteamRegions.parse("\"7\" { \"common\" { } }").size, 0)
    fun en(c: Int) = list.first { it.cell == c }.name(false)
    fun ru(c: Int) = list.first { it.cell == c }.name(true)
    eq("Frankfurt en", en(5), "Germany – Frankfurt")
    eq("Moscow en", en(7), "Russia – Moscow")
    eq("Seattle en", en(31), "US – Seattle")
    eq("Iceland en", en(29), "Iceland")
    eq("Kyiv en", en(73), "Ukraine – Kyiv")
    eq("Dubai (Valve's ua_) en", en(127), "United Arab Emirates – Dubai")
    eq("London en", en(4), "UK – London")
    eq("Caucasus en", en(172), "Caucasus")
    eq("São Paulo en", en(25), "Brazil – São Paulo")
    eq("Frankfurt ru", ru(5), "Германия – Frankfurt")
    eq("Seattle ru", ru(31), "США – Seattle")
    eq("Caucasus ru", ru(172), "Кавказ")
    fun zh(c: Int) = list.first { it.cell == c }.nameIn("zh-CN")
    eq("Frankfurt zh", zh(5), "德国 – 法兰克福")
    eq("Moscow zh", zh(7), "俄罗斯 – 莫斯科")
    eq("Seattle zh", zh(31), "美国 – 西雅图")
    eq("Iceland zh", zh(29), "冰岛")
    eq("Kyiv zh", zh(73), "乌克兰 – 基辅")
    eq("London zh", zh(4), "英国 – 伦敦")
    eq("Caucasus zh", zh(172), "高加索地区")
    eq("São Paulo zh", zh(25), "巴西 – 圣保罗")
    eq("sorted zh", SteamRegions.sortedIn(list, "zh-CN").size, 10)
    // Kept and read back, sorted by name.
    val back = SteamRegions.decode(SteamRegions.encode(list))
    eq("encode/decode", back.map { it.cell to it.token }, list.map { it.cell to it.token })
    val sorted = SteamRegions.sorted(list, false).map { it.cell }
    eq("sorted by name", sorted.first(), 25)  // Brazil first
}

private val MANIFEST = """
"linuxarm64"
{
	"version"		"1794536281"
	"tenfoot_images_all"
	{
		"file"		"tenfoot_images_all.zip.86419c7a"
		"size"		"6582204"
		"sha2"		"990676bc29d01736477c6b571b5048258a6156284ef242503112fc68567cbf01"
	}
	"bins_androidarm64_linuxarm64"
	{
		"file"		"bins_androidarm64_linuxarm64.zip.ec30574db5a55f379b52c6d6a6846f7f186bc24b"
		"size"		"18072653"
		"sha2"		"aeeb896e29d54952c5d4c4e239463c502b512455688903c7c8dcded2dcdd0990"
		"zipvz"		"bins_androidarm64_linuxarm64.zip.vz.faad5b16242e3b85e4a01ec22822bf671a981582_9019931"
	}
}
""".trimIndent()

fun runtimePackageTests(work: File) {
    val p = SteamRuntimePackage.parse(MANIFEST)
    check("package found", p != null)
    eq("version", p?.version, "1794536281")
    eq("size", p?.size, 18072653L)
    eq("url", p?.url, "https://client-update.steamstatic.com/bins_androidarm64_linuxarm64.zip.ec30574db5a55f379b52c6d6a6846f7f186bc24b")
    eq("no package", SteamRuntimePackage.parse(MANIFEST.replace("bins_androidarm64_linuxarm64", "bins_other")), null)
    eq("path in file name refused", SteamRuntimePackage.parse(MANIFEST.replace("\"file\"\t\t\"bins_", "\"file\"\t\t\"../bins_")), null)
    eq("bad checksum refused", SteamRuntimePackage.parse(MANIFEST.replace("aeeb896e", "zzzz896e")), null)

    eq("entry lib", SteamRuntimePackage.entryName("androidarm64/libsteamclient.so"), "libsteamclient.so")
    eq("entry other folder", SteamRuntimePackage.entryName("linuxarm64/libsteamclient.so"), null)
    eq("entry nested", SteamRuntimePackage.entryName("androidarm64/x/libevil.so"), null)
    eq("entry dotdot", SteamRuntimePackage.entryName("androidarm64/../libevil.so"), null)
    eq("entry not a library", SteamRuntimePackage.entryName("androidarm64/readme.txt"), null)

    // A package made here: the checksum and the unpacking.
    work.mkdirs()
    val zip = File(work, "pkg.zip")
    ZipOutputStream(zip.outputStream()).use { z ->
        for (n in SteamRuntimePackage.REQUIRED) { z.putNextEntry(ZipEntry("androidarm64/$n")); z.write(n.toByteArray()); z.closeEntry() }
        z.putNextEntry(ZipEntry("androidarm64/../escape.so")); z.write(byteArrayOf(1)); z.closeEntry()
        z.putNextEntry(ZipEntry("other/libx.so")); z.write(byteArrayOf(2)); z.closeEntry()
    }
    val sum = SteamRuntimePackage.sha256(zip)
    val good = SteamRuntimePackage.Package("1", "pkg.zip", zip.length(), sum)
    check("verify good", SteamRuntimePackage.verify(zip, good))
    check("verify wrong size", !SteamRuntimePackage.verify(zip, SteamRuntimePackage.Package("1", "pkg.zip", zip.length() + 1, sum)))
    check("verify wrong sum", !SteamRuntimePackage.verify(zip, SteamRuntimePackage.Package("1", "pkg.zip", zip.length(), "0".repeat(64))))
    val dest = File(work, "runtime/1")
    val names = SteamRuntimePackage.unpack(zip, dest)
    eq("unpacked", names.sorted(), SteamRuntimePackage.REQUIRED.sorted())
    check("nothing escaped", !File(work, "runtime/escape.so").exists() && !File(work, "escape.so").exists())
    // Valve's real package (client 1794536281): 20 bytes of its own before the first "PK\3\4" (0.2.36 found no entry).
    val prefixed = File(work, "prefixed.zip")
    prefixed.outputStream().use { o -> o.write(ByteArray(20) { (0x66 + it).toByte() }); o.write(zip.readBytes()) }
    eq("prefix found", SteamRuntimePackage.localHeaderStart(prefixed), 20L)
    eq("plain zip", SteamRuntimePackage.localHeaderStart(zip), 0L)
    eq("unpacked with a prefix", SteamRuntimePackage.unpack(prefixed, File(work, "runtime/3")).sorted(), SteamRuntimePackage.REQUIRED.sorted())
    // A package without the client: refused, nothing left.
    val bad = File(work, "bad.zip")
    ZipOutputStream(bad.outputStream()).use { z -> z.putNextEntry(ZipEntry("androidarm64/libtier0_s.so")); z.write(byteArrayOf(1)); z.closeEntry() }
    val refused = runCatching { SteamRuntimePackage.unpack(bad, File(work, "runtime/2")) }.isFailure
    check("incomplete package refused", refused && !File(work, "runtime/2").exists())

    // The SteamID in a refresh token (a JWT; only the middle part is read).
    val payload = java.util.Base64.getUrlEncoder().withoutPadding().encodeToString(
        "{\"iss\":\"steam\",\"sub\":\"76561198000000001\",\"aud\":[\"client\",\"web\"]}".toByteArray())
    eq("jwt sub", SteamRuntimePackage.jwtSubject("eyJhbGciOiJFZERTQSJ9.$payload.c2ln"), "76561198000000001")
    eq("not a jwt", SteamRuntimePackage.jwtSubject("abc"), null)
}

fun tlsNameTests() {
    // RFC 6125 name matching of the game's SecTrust checks (HostNet.verifyChain).
    redirects()
    check("exact", TlsNames.patternMatches("api.epicgames.dev", "API.EpicGames.dev"))
    check("wildcard one label", TlsNames.patternMatches("*.epicgames.dev", "api.epicgames.dev"))
    check("wildcard not the bare domain", !TlsNames.patternMatches("*.epicgames.dev", "epicgames.dev"))
    check("wildcard not two labels", !TlsNames.patternMatches("*.epicgames.dev", "a.b.epicgames.dev"))
    check("wildcard too wide", !TlsNames.patternMatches("*.com", "epicgames.com"))
    check("other host", !TlsNames.patternMatches("api.epicgames.dev", "api.epicgames.dev.evil.com"))
    check("trailing dot", TlsNames.patternMatches("api.epicgames.dev.", "api.epicgames.dev"))
    check("empty", !TlsNames.patternMatches("", "a.b"))
    eq("empty der not apple root", TlsNames.appleRootTrustName(ByteArray(0)), null)
    eq("arbitrary der not apple root", TlsNames.appleRootTrustName(byteArrayOf(0x30, 0x03, 0x01, 0x01, 0x00)), null)
}

fun storeListingTests() {
    fun state(result: Int?, wrapper: String = "", reason: String = "", declared: Boolean = false, failed: Boolean = false, intel: Boolean = false) =
        StoreListing.state(result, wrapper, reason, declared, failed, intel)
    // What the files said.
    eq("arm64", state(StoreListing.ARM64), State.ARM)
    eq("Intel only", state(StoreListing.INTEL_ONLY), State.INTEL)
    eq("Intel only though sold as Apple silicon", state(StoreListing.INTEL_ONLY, declared = true), State.CONFLICT)
    eq("Intel games on", state(StoreListing.INTEL_ONLY, intel = true), State.TRANSLATED)
    eq("Intel games on, a 32-bit one", state(StoreListing.INTEL_ONLY, reason = StoreListing.REASON_32_BIT, intel = true), State.INTEL)
    eq("Intel games on, an arm64 one", state(StoreListing.ARM64, intel = true), State.ARM)
    eq("Intel games on, a wrapper", state(StoreListing.INTEL_ONLY, wrapper = "Wine", intel = true), State.WRAPPER)
    check("a translated one is listed after those that run", StoreListing.shown(State.TRANSLATED, false, false) && !StoreListing.runs(State.TRANSLATED) &&
        !StoreListing.hopeless(State.TRANSLATED) && StoreListing.rank(State.TRANSLATED) == 1)
    eq("a wrapper with an arm64 program", state(StoreListing.ARM64, wrapper = "eON"), State.WRAPPER)
    val eonFiles = listOf("Game.app/Contents/Resources/eonJitIntel64.cache", "Game.app/Contents/Resources/eonJitArm64.cache", "game.vpfs",
        "Game.app/Contents/Frameworks/libxed.dylib")
    val eon = WrapperCheck.check(eonFiles)!!
    val oldEon = WrapperCheck.check(eonFiles.filter { "Arm64" !in it })!!
    eq("eON with its own arm64 translator", eon.kind to eon.translatesForArm, "eON" to true)
    eq("eON without it", oldEon.kind to oldEon.translatesForArm, "eON" to false)
    eq("... may be tried with an arm64 program", state(StoreListing.ARM64, wrapper = "eON", reason = eon.evidence.joinToString("; ")), State.EON)
    eq("... not with an Intel one", state(StoreListing.INTEL_ONLY, wrapper = "eON", reason = eon.evidence.joinToString("; ")), State.WRAPPER)
    eq("... an older port stays marked", state(StoreListing.ARM64, wrapper = "eON", reason = oldEon.evidence.joinToString("; ")), State.WRAPPER)
    eq("... another wrapper too", WrapperCheck.translatesForArm("Wine", "eonJitArm64.cache"), false)
    eq("not owned", state(StoreListing.NOTHING, reason = "no .app among the files; 2694493: Steam gave no key (not owned)"), State.NOT_OWNED)
    eq("no depot", state(StoreListing.NOTHING, reason = "no macOS depot to download for X"), State.NO_FILES)
    eq("no .app", state(StoreListing.NOTHING, reason = StoreListing.REASON_NO_APP), State.NO_APP)
    check("a Linux version", StoreListing.forLinux(listOf("SaintsRow3.i386", "libsteam_api.so", "libSDL2-2.0.so.0", "packfiles/data.vpp_pc")))
    check("... not by its data", !StoreListing.forLinux(listOf("Bin/Sam3", "Content/All_01.gro", "readme.sof")))
    check("... not a Mac's folder with a few such files", !StoreListing.forLinux(listOf("Bin/game", "Bin/libsteam_api.dylib", "linux/libsteam_api.so")) &&
        !StoreListing.forLinux(listOf("G.app/Contents/MacOS/G", "tools/x.x86_64")))
    eq("a program that cannot be judged", state(StoreListing.NOTHING, reason = "X.app/Contents/MacOS/X is not a program for the Mac"), State.UNCLEAR)
    // What is known without them.
    eq("not looked at", state(null), State.CHECKING)
    eq("not looked at, sold as Apple silicon", state(null, declared = true), State.DECLARED)
    eq("the look failed", state(null, failed = true), State.UNREAD)
    eq("the look failed, sold as Apple silicon", state(null, declared = true, failed = true), State.DECLARED)

    // The short list: everything but what is known not to run. The long one: everything.
    val short = State.entries.filter { StoreListing.shown(it, all = false, declaredArm = false) }
    eq("the short list", short.toSet(), setOf(State.ARM, State.EON, State.TRANSLATED, State.DECLARED, State.CONFLICT, State.UNREAD, State.UNCLEAR))
    eq("the order of the long list", State.entries.sortedBy { StoreListing.rank(it) }.take(3), listOf(State.ARM, State.DECLARED, State.EON))
    check("the long list holds every game", State.entries.all { StoreListing.shown(it, all = true, declaredArm = false) })
    check("a game sold as Apple silicon is never left out without a word",
        listOf(State.NOT_OWNED, State.NO_FILES, State.NO_APP).all { StoreListing.shown(it, all = false, declaredArm = true) })
    check("nothing that may run is greyed", State.entries.none { StoreListing.hopeless(it) && StoreListing.shown(it, false, false) })

    // When a game is looked at again: never for a processor that was read by the current rules.
    check("no result yet", StoreListing.toCheck(null, 0, again = false))
    check("a result of older rules", StoreListing.toCheck(StoreListing.ARM64, 1, again = false))
    check("settled", !StoreListing.toCheck(StoreListing.INTEL_ONLY, StoreListing.RULE, again = true))
    check("a processor read by the rules before these: not again", !StoreListing.toCheck(StoreListing.ARM64, 2, again = true) && StoreListing.believed(StoreListing.ARM64, "", 2) && StoreListing.believed(StoreListing.INTEL_ONLY, "", 1))
    check("what they could not judge is not believed", !StoreListing.believed(StoreListing.NOTHING, "", 2) && !StoreListing.believed(StoreListing.ARM64, "eON", 2))
    check("what these say is", StoreListing.believed(StoreListing.NOTHING, "", StoreListing.RULE) && StoreListing.believed(StoreListing.ARM64, "eON", StoreListing.RULE))
    check("nothing found: left alone", !StoreListing.toCheck(StoreListing.NOTHING, StoreListing.RULE, again = false))
    check("nothing found: tried again with the list read anew", StoreListing.toCheck(StoreListing.NOTHING, StoreListing.RULE, again = true))

    // Online services by their libraries.
    eq("no services", StoreListing.notes(listOf("X.app/Contents/MacOS/X")), "")
    eq("EOS", StoreListing.notes(listOf("X.app/Contents/Frameworks/libEOSSDK-Mac-Shipping.dylib", "X.app/Contents/PlugIns/libEOSSDK-Mac-Shipping.dylib")), "EOS")
    eq("EOS and EAC", StoreListing.notes(listOf("X.app/Contents/EasyAntiCheat/settings.json", "X.app/libeossdk.dylib")), "EAC,EOS")

    // Which bundles are looked into.
    fun plist(vararg apps: String) = apps.map { "$it/Contents/Info.plist" }
    eq("the only bundle", StoreListing.bundles(plist("Game.app"), emptyList()), listOf("Game.app"))
    eq("the one the store starts comes first", StoreListing.bundles(plist("A.app", "bin/Game.app"), listOf("bin/game.app")), listOf("bin/Game.app", "A.app"))
    eq("tools are not the game", StoreListing.bundles(plist("Game.app", "Uninstall Game.app", "Game Launcher.app", "CrashReporter.app"), emptyList()), listOf("Game.app"))
    eq("a lone launcher is the game", StoreListing.bundles(plist("Game Launcher.app"), emptyList()), listOf("Game Launcher.app"))
    eq("a bundle inside another one", StoreListing.bundles(plist("Game.app", "Game.app/Contents/Frameworks/Helper.app"), emptyList()), listOf("Game.app"))
    eq("... unless there is no other", StoreListing.bundles(plist("Data.app/Contents/Resources/Game.app"), emptyList()), listOf("Data.app/Contents/Resources/Game.app"))
    eq("any case", StoreListing.bundles(listOf("Game.APP/contents/info.plist"), emptyList()), listOf("Game.APP"))
    eq("no bundle", StoreListing.bundles(listOf("hl2_osx", "bin/Info.plist"), listOf("Game.app")), emptyList<String>())
}

fun main(args: Array<String>) {
    val work = File(args.firstOrNull() ?: "work/test_store_logic")
    downloadControlTests()
    regionTests()
    runtimePackageTests(work)
    tlsNameTests()
    storeListingTests()
    println("\n$checks checks, $failures failed")
    if (failures > 0) kotlin.system.exitProcess(1)
}

private fun redirects() {
    fun next(code: Int, method: String, url: String, to: String?) = HttpRedirect.next(code, method, url, to)
    fun go(code: Int, method: String, url: String, to: String?) = next(code, method, url, to) as HttpRedirect.Next
    val up = go(301, "GET", "http://a.example/x?q=1", "https://a.example/x?q=1")
    eq("http to https is followed", up.url, "https://a.example/x?q=1")
    check("the same host", up.sameHost && HttpRedirect.keeps("Authorization", up))
    eq("https to http is not", next(302, "GET", "https://a.example/x", "http://a.example/x"), HttpRedirect.Refused.TO_PLAIN_HTTP)
    eq("another scheme is not", next(302, "GET", "https://a.example/x", "ftp://a.example/x"), HttpRedirect.Refused.NOT_A_REDIRECT)
    eq("no place to go", next(302, "GET", "https://a.example/x", null), HttpRedirect.Refused.NOT_A_REDIRECT)
    eq("an answer that is no redirect", next(200, "GET", "https://a.example/x", "/y"), HttpRedirect.Refused.NOT_A_REDIRECT)
    eq("not modified is none", next(304, "GET", "https://a.example/x", "/y"), HttpRedirect.Refused.NOT_A_REDIRECT)
    eq("a path", go(302, "GET", "https://a.example/x/y?q", "/z").url, "https://a.example/z")
    eq("a name beside it", go(302, "GET", "https://a.example/x/y?q", "z").url, "https://a.example/x/z")
    for (code in listOf(301, 302, 303)) {
        val n = go(code, "POST", "https://a.example/x", "/y")
        check("$code: POST becomes GET without a body", n.method == "GET" && !n.withBody)
        check("$code: nor headers about it", !HttpRedirect.keeps("Content-Type", n) && HttpRedirect.keeps("Accept", n))
    }
    for (code in listOf(307, 308)) {
        val n = go(code, "POST", "https://a.example/x", "/y")
        check("$code: the method and the body stay", n.method == "POST" && n.withBody && HttpRedirect.keeps("Content-Type", n))
    }
    eq("HEAD stays HEAD", go(303, "HEAD", "https://a.example/x", "/y").method, "HEAD")
    val away = go(302, "GET", "https://a.example/x", "https://b.example/x")
    check("a sign-in stays at its host", !HttpRedirect.keeps("authorization", away) && !HttpRedirect.keeps("Cookie", away) && HttpRedirect.keeps("Accept", away))
    check("another port is another host", !go(302, "GET", "https://a.example/x", "https://a.example:8443/x").sameHost)
    check("from a port of its own to https", !go(302, "GET", "http://a.example:8080/x", "https://a.example/x").sameHost)
}
