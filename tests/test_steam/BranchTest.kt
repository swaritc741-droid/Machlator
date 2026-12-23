// The branches of a game on Steam ("betas"), as SteamSession.kt reads them and SteamDownload.kt downloads them. Without
// arguments: a description written out here, no network. With app ids: also what Steam says of those (anonymous).

import com.K1rAQu.Machlator.SteamDownload
import com.K1rAQu.Machlator.SteamSession
import `in`.dragonbra.javasteam.types.KeyValue
import kotlin.system.exitProcess

private var checks = 0
private var failed = 0
private fun check(what: String, ok: Boolean) { checks++; if (!ok) { failed++; println("FAIL  $what") } }

private const val APP = """
"appinfo"
{
    "common" { "name" "Example" "type" "Game" "oslist" "windows,macos" }
    "config" { "launch" {
        "0" { "executable" "Example.app" "type" "default" "config" { "oslist" "macos" } }
        "1" { "executable" "Test/Example Test.app/Contents/MacOS/x" "description" "Test" "config" { "oslist" "macos" "betakey" "pre-release" } }
        "2" { "executable" "Example.exe" "config" { "oslist" "windows" } } } }
    "depots"
    {
        "11" { "config" { "oslist" "macos" } "manifests" {
            "public" { "gid" "100" "size" "10000000" } "pre-release" { "gid" "200" "size" "12000000" } "secret" { "gid" "300" "size" "1" }
            "before the Mac" { "gid" "400" "size" "0" } } }
        "12" { "manifests" { "public" { "gid" "101" "size" "10" } } }
        "13" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "102" "size" "5" } "pc only" { "gid" "302" "size" "6" } } }
        "14" { "config" { "oslist" "macos" } "manifests" { "pre-release" { "gid" "205" "size" "7" } } }
        "branches"
        {
            "public" { "buildid" "1" "timeupdated" "1700000000" }
            "pre-release" { "buildid" "2" "description" "Tests: a|b;c, d" "timeupdated" "1710000000" }
            "secret" { "buildid" "3" "pwdrequired" "1" "timeupdated" "1720000000" }
            "pc only" { "buildid" "4" "timeupdated" "1705000000" }
            "before the Mac" { "buildid" "5" "timeupdated" "1600000000" }
        }
    }
}
"""

private fun depots(g: SteamSession.Game, branch: String) =
    SteamDownload.depotsOf(g, SteamDownload.Choice(branch = branch)).first.map { "${it.depot.id}:${it.depot.manifestId}@${it.depot.branch}" }

fun main(args: Array<String>) {
    val g = SteamSession.game(1, KeyValue.loadFromString(APP)!!)!!
    check("a branch with a password and the public one are not listed: ${g.branches.map { it.name }}", g.branches.map { it.name } == listOf("pre-release", "pc only", "before the Mac"))
    // "pc only" has nothing for a Mac, "before the Mac" an empty list of Mac files: as an update it would delete the game.
    check("only a branch with Mac files is offered: ${g.macBranches.map { it.name }}", g.macBranches.map { it.name } == listOf("pre-release"))
    check("the description is kept", g.branches[0].description == "Tests: a|b;c, d")
    check("the usual version: ${depots(g, "public")}", depots(g, "public") == listOf("11:100@public", "12:101@public"))
    // A depot the branch has nothing of its own for is the public one's there; one only the branch has comes with it.
    check("the branch: ${depots(g, "pre-release")}", depots(g, "pre-release") == listOf("11:200@pre-release", "12:101@public", "14:205@pre-release"))
    check("a branch that is gone or closed is the usual version", depots(g, "secret") == depots(g, "public") && depots(g, "gone") == depots(g, "public"))
    val b = g.on("pre-release")
    check("its size and its day", b.macBytes == 12000000L + 10 + 7 && b.publishedAt == 1710000000L && g.publishedAt == 1700000000L)
    check("what is started: ${b.macLaunch.map { it.app }}", b.macLaunch.map { it.app } == listOf("Test/Example Test.app", "Example.app") && g.macLaunch.map { it.app } == listOf("Example.app"))
    check("back from the branch's description to the game's", depots(g.on("pre-release"), "public") != depots(g, "public") && depots(g, "public").size == 2)
    // The list kept on the phone.
    val builds = g.depots[0].builds
    val kept = SteamSession.unpackBuilds(SteamSession.packBuilds(builds))
    check("the builds are read back", kept.keys == setOf("pre-release", "before the Mac") && kept.getValue("pre-release").let { it.manifest == 200L && it.bytes == 12000000L })
    val text = SteamSession.packBranches(g.branches)
    check("nothing in them parts the fields of the list: $text", text.none { it in "|;\t\n" } && SteamSession.packBuilds(mapOf("a|b;c,d:e" to SteamSession.Build(1, 2))).none { it in "|;\t\n" })
    check("the branches are read back", SteamSession.unpackBranches(text).map { Triple(it.name, it.description, it.updatedAt) } == g.branches.map { Triple(it.name, it.description, it.updatedAt) })
    check("nothing is read back as nothing", SteamSession.unpackBuilds("").isEmpty() && SteamSession.unpackBranches("").isEmpty())
    // A newer build of a branch is news too.
    val later = SteamSession.game(1, KeyValue.loadFromString(APP.replace("\"200\"", "\"201\""))!!)!!
    check("a new build of a branch shows", later.state != g.state && SteamSession.game(1, KeyValue.loadFromString(APP)!!)!!.state == g.state)
    check("the plain choice", SteamDownload.Choice().plain && !SteamDownload.Choice(branch = "pre-release").plain)
    println("branches: $checks checks, $failed failed")
    if (failed > 0) exitProcess(1)
    if (args.isEmpty()) exitProcess(0)

    val s = SteamSession { println(it) }
    if (!s.connect() || s.logOnAnonymous() != "OK") { println("FAIL  no connection to Steam"); exitProcess(1) }
    for (a in s.describe(args.map { it.toInt() })) {
        println("${a.appId}  ${a.name}: ${a.branches.size} open branches, with Mac files: ${a.macBranches.joinToString { "${it.name} (${it.description})" }.ifEmpty { "none" }}")
        println("   public: ${depots(a, "public")}")
        for (x in a.macBranches) println("   ${x.name}: ${depots(a, x.name)}, ${a.on(x.name).macBytes shr 20} MiB")
    }
    s.close()
    exitProcess(0)
}
