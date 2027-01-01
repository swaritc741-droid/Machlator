// PC test of how links inside a bundle are handled (android-app/.../ImageFs.kt, BundleLinks): which links are followed
// and to what, which are refused and why, and the copies made for them in an installed bundle. No disk image is
// needed: the listing of a bundle is made up here, shaped like a real Mac framework, and the "installed" files are
// written to a folder under work/. Run by tests/test_dmg/run_dmg_test.py --links-only (and by every other mode).
//
// Argument: <empty folder to work in>

import com.K1rAQu.Machlator.BundleLinks
import com.K1rAQu.Machlator.ImageFs
import java.io.File
import kotlin.system.exitProcess

fun main(args: Array<String>) {
    var failures = 0
    var checks = 0
    fun check(what: String, ok: Boolean, detail: String = "") {
        checks++
        if (!ok) {
            failures++
            println("FAIL  $what${if (detail.isNotEmpty()) "  ($detail)" else ""}")
        }
    }

    fun dir(p: String) = ImageFs.Item(p, true, false, 0, false, 0, Unit)
    fun file(p: String, size: Long) = ImageFs.Item(p, false, false, size, false, 0, Unit)
    fun link(p: String, target: String) = ImageFs.Item(p, false, true, 0, false, 0, Unit, linkTarget = target)
    fun alias(p: String, of: String, size: Long) = ImageFs.Item(p, false, false, size, false, 0, Unit, aliasOf = of)

    val fw = "Contents/Frameworks/Foo.framework"
    val items = listOf(
        dir("Contents"), dir("Contents/MacOS"), file("Contents/MacOS/Game", 1000), file("Contents/Info.plist", 10),
        dir("Contents/Frameworks"), dir(fw), dir("$fw/Versions"), dir("$fw/Versions/A"),
        file("$fw/Versions/A/Foo", 500), dir("$fw/Versions/A/Resources"), file("$fw/Versions/A/Resources/Info.plist", 20),
        // The layout of every Mac framework: three links, two of them through the third.
        link("$fw/Versions/Current", "A"),
        link("$fw/Foo", "Versions/Current/Foo"),
        link("$fw/Resources", "Versions/Current/Resources"),
        // A link inside a folder that another link points at: the copy of that folder must hold it too.
        link("$fw/Versions/A/Resources/Alias.plist", "Info.plist"),
        // A chain of links to a file, and ".." in a target.
        link("Contents/a", "b"), link("Contents/b", "MacOS/../MacOS/Game"),
        // Links that cannot be followed.
        link("Contents/abs", "/usr/lib/libSystem.dylib"),
        link("Contents/out", "../../elsewhere"),
        link("Contents/dangling", "MacOS/NoSuchFile"),
        link("Contents/Frameworks/up", ".."),
        link("Contents/loop1", "loop2"), link("Contents/loop2", "loop1"),
        link("Contents/empty", ""),
        // A second name of a file (a hard link).
        alias("Contents/MacOS/GameAgain", "Contents/MacOS/Game", 1000),
    )
    val r = BundleLinks.resolve(items)
    val got = r.links.associate { it.path to it.target }
    fun follows(path: String, target: String) = check("$path -> $target", got[path] == target, "got ${got[path]}")
    follows("$fw/Versions/Current", "$fw/Versions/A")
    follows("$fw/Foo", "$fw/Versions/A/Foo")
    follows("$fw/Resources", "$fw/Versions/A/Resources")
    follows("$fw/Versions/A/Resources/Alias.plist", "$fw/Versions/A/Resources/Info.plist")
    follows("Contents/a", "Contents/MacOS/Game")
    follows("Contents/b", "Contents/MacOS/Game")
    follows("Contents/MacOS/GameAgain", "Contents/MacOS/Game")
    check("seven links are followed", r.links.size == 7, "${r.links.size}: ${got.keys}")
    fun refused(path: String, why: String) =
        check("$path is refused ($why)", r.skipped.any { it.startsWith("$path -> ") && it.endsWith("($why)") }, r.skipped.filter { it.startsWith("$path ") }.toString())
    refused("Contents/abs", "absolute path")
    refused("Contents/out", "leads out of the bundle or loops")
    refused("Contents/dangling", "nothing there")
    refused("Contents/Frameworks/up", "points at a folder it lies in")
    refused("Contents/loop1", "leads out of the bundle or loops")
    refused("Contents/loop2", "leads out of the bundle or loops")
    refused("Contents/empty", "no target")
    check("seven links are refused", r.skipped.size == 7, "${r.skipped.size}: ${r.skipped}")
    // Copies: Current = the folder A (Foo 500, Info 20, and its inner link's copy 20), Foo 500, Resources (20 + 20),
    // Alias.plist 20, a and b 1000 each, GameAgain 1000.
    check("bytes of the copies", r.bytes == (500L + 20 + 20) + 500 + (20 + 20) + 20 + 1000 + 1000 + 1000, "${r.bytes}")

    // The copies, in a folder that holds the real files as an installation leaves them.
    val dest = File(args[0], "Game.app")
    dest.deleteRecursively()
    for (it in items) {
        if (it.isSymlink || it.aliasOf != null) continue
        val f = File(dest, it.path)
        if (it.isDir) f.mkdirs() else {
            f.parentFile.mkdirs()
            f.writeText("contents of ${it.path}")
        }
    }
    fun text(path: String): String? = File(dest, path).takeIf { it.isFile }?.readText()
    for (round in 1..2) {  // twice: a second run (after an interruption) must leave the same result
        val left = File(dest, "$fw/Versions/.link-copy123.part")  // as a killed run leaves it
        File(left, "inside").mkdirs()
        val unmade = BundleLinks.materialize(dest, r.links)
        check("round $round: what a killed run left is gone", !left.exists())
        check("round $round: every followed link is made", unmade.isEmpty(), unmade.toString())
        check("round $round: Foo.framework/Foo", text("$fw/Foo") == "contents of $fw/Versions/A/Foo")
        check("round $round: Versions/Current/Foo", text("$fw/Versions/Current/Foo") == "contents of $fw/Versions/A/Foo")
        check("round $round: Resources/Info.plist", text("$fw/Resources/Info.plist") == "contents of $fw/Versions/A/Resources/Info.plist")
        check("round $round: the inner link is in the real folder", text("$fw/Versions/A/Resources/Alias.plist") == "contents of $fw/Versions/A/Resources/Info.plist")
        check("round $round: ... and in both copies of that folder",
            text("$fw/Resources/Alias.plist") == "contents of $fw/Versions/A/Resources/Info.plist" &&
                text("$fw/Versions/Current/Resources/Alias.plist") == "contents of $fw/Versions/A/Resources/Info.plist")
        check("round $round: chain a -> b -> Game", text("Contents/a") == "contents of Contents/MacOS/Game" && text("Contents/b") == "contents of Contents/MacOS/Game")
        check("round $round: the second name of Game", text("Contents/MacOS/GameAgain") == "contents of Contents/MacOS/Game")
        check("round $round: refused links are not made", listOf("abs", "out", "dangling", "loop1", "loop2", "empty").none { File(dest, "Contents/$it").exists() } &&
            !File(dest, "Contents/Frameworks/up").exists())
        check("round $round: no copy nested inside itself", !File(dest, "$fw/Versions/Current/Versions").exists())
    }

    // A folder that cannot be listed is not an empty one. Its copy must not be said to be made, and what was copied
    // of it before the failure must not stay behind as if it were whole.
    val good = File(dest, "Contents/Good")
    good.mkdirs()
    File(good, "file.txt").writeText("whole")
    val unlistable = File(dest, "Contents/Unlistable")
    val closed = File(unlistable, "closed")
    closed.mkdirs()
    File(unlistable, "first.txt").writeText("copied before the failure")
    File(closed, "inside.txt").writeText("not listable")
    val unreadable = closed.setReadable(false, false) && closed.listFiles() == null
    if (!unreadable) {
        println("-- this machine still lists a folder without its read permission: unlistable-folder checks skipped")
    } else {
        val bad = File(dest, "Contents/BadCopy")
        var unmade = emptyList<String>()
        val why = HashMap<String, String>()
        var threw: Exception? = null
        try {
            unmade = BundleLinks.materialize(dest, listOf(
                BundleLinks.Link("Contents/BadCopy", "Contents/Unlistable"),
                BundleLinks.Link("Contents/GoodCopy", "Contents/Good"),
            ), why)
        } catch (e: Exception) {
            threw = e
        } finally {
            closed.setReadable(true, false)
        }
        check("unlistable folder: the link stays unmade", threw == null && unmade == listOf("Contents/BadCopy"),
            "threw $threw, unmade $unmade")
        check("unlistable folder: the reason is told", why.keys == setOf("Contents/BadCopy") && "cannot list" in why.getValue("Contents/BadCopy"), why.toString())
        check("unlistable folder: no half copy is left behind", !bad.exists(), bad.list()?.toList().toString())
        check("unlistable folder: later copies are still made", text("Contents/GoodCopy/file.txt") == "whole")
    }
    dest.deleteRecursively()
    println(if (failures == 0) "links: OK, $checks checks" else "links: FAILED $failures of $checks")
    exitProcess(if (failures == 0) 0 else 1)
}
