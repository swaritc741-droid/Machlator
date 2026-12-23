// PC test of the paths of storage volumes (android-app/.../StoragePaths.kt): what a folder chosen in the system's
// picker is as a path, on the phone's storage, a memory card and a USB drive; which volume a path lies on; whether a
// drive is there. Run by tests/test_library/run_storage_paths_test.py.

import com.K1rAQu.Machlator.StoragePaths

private var checks = 0
private var failures = 0

private fun eq(what: String, got: Any?, want: Any?) {
    checks++
    if (got == want) println("ok   $what") else { failures++; println("FAIL $what: got $got, want $want") }
}

fun main() {
    val none = emptyList<Pair<String, String>>()
    eq("phone", StoragePaths.candidates("primary:Games/X", none), listOf("/storage/emulated/0/Games/X"))
    eq("phone, its top folder", StoragePaths.candidates("primary:", none), listOf("/storage/emulated/0"))
    eq("raw", StoragePaths.candidates("raw:/storage/emulated/0/Download", none), listOf("/storage/emulated/0/Download"))
    eq("raw, not a path", StoragePaths.candidates("raw:x", none), emptyList<String>())

    // The user's drive (2026-12-10): NTFS, 16 digits and no dash.
    val ntfs = "B8D8101ED80FDA10"
    eq("NTFS drive the system names", StoragePaths.candidates("$ntfs:Game", listOf(ntfs to "/mnt/media_rw/$ntfs")),
        listOf("/mnt/media_rw/$ntfs/Game", "/storage/$ntfs/Game"))
    eq("NTFS drive the system does not name", StoragePaths.candidates("$ntfs:Game", none),
        listOf("/storage/$ntfs/Game", "/mnt/media_rw/$ntfs/Game"))
    eq("a drive's top folder", StoragePaths.candidates("$ntfs:", none), listOf("/storage/$ntfs", "/mnt/media_rw/$ntfs"))
    eq("memory card", StoragePaths.candidates("1A2B-3C4D:G", listOf("1a2b-3c4d" to "/storage/1A2B-3C4D")).first(), "/storage/1A2B-3C4D/G")
    eq("another volume is not taken", StoragePaths.candidates("1A2B-3C4D:G", listOf(ntfs to "/mnt/media_rw/$ntfs")).any { ntfs in it }, false)
    val ext4 = "57f8f4bc-abf4-655f-bf67-946fc0f9f25b"
    eq("ext4 drive", StoragePaths.candidates("$ext4:G", none).last(), "/mnt/media_rw/$ext4/G")

    eq("no climbing out", StoragePaths.candidates("$ntfs:../../data", none), emptyList<String>())
    eq("no path as a volume", StoragePaths.candidates("../x:G", none), emptyList<String>())
    eq("no volume", StoragePaths.candidates("12345", none), emptyList<String>())
    eq("two dots inside a name", StoragePaths.candidates("primary:A..B", none), listOf("/storage/emulated/0/A..B"))

    eq("volume: phone", StoragePaths.volumeRoot("/storage/emulated/0/Games/X"), "/storage/emulated/0")
    eq("volume: card", StoragePaths.volumeRoot("/storage/1A2B-3C4D"), "/storage/1A2B-3C4D")
    eq("volume: USB", StoragePaths.volumeRoot("/mnt/media_rw/$ntfs/Game"), "/mnt/media_rw/$ntfs")
    eq("volume: links of the system", listOf("/storage/self/primary", "/storage/emulated").map { StoragePaths.volumeRoot(it) }, listOf(null, null))
    eq("volume: elsewhere", listOf("/data/x", "/mnt/media_rw", "/mnt/user/0", "D:\\x").map { StoragePaths.volumeRoot(it) }, listOf(null, null, null, null))

    eq("where the picker opens", listOf("/storage/emulated/0/Games/X/", "/storage/emulated/0", "/storage/1A2B-3C4D/a b", "/mnt/media_rw/$ntfs/G").map { StoragePaths.documentId(it) },
        listOf("primary:Games/X", "primary:", "1A2B-3C4D:a b", "$ntfs:G"))
    eq("no place for the picker", listOf("", "/data/x", "/Users/player/Documents", "/storage/emulated/0/../x").map { StoragePaths.documentId(it) }, listOf(null, null, null, null))
    eq("there and back", StoragePaths.candidates(StoragePaths.documentId("/storage/1A2B-3C4D/G")!!, none).first(), "/storage/1A2B-3C4D/G")

    eq("a drive's own mount point", StoragePaths.mountPath("/storage/$ntfs/Games/a b.dmg"), "/mnt/media_rw/$ntfs/Games/a b.dmg")
    eq("no other way to it", listOf("/storage/emulated/0/a.dmg", "/mnt/media_rw/$ntfs/a.dmg", "/data/a.dmg", "/storage/self/primary/a.dmg").map { StoragePaths.mountPath(it) },
        listOf(null, null, null, null))
    eq("unplugged", StoragePaths.missingVolume("/mnt/media_rw/$ntfs/Game") { false }, "/mnt/media_rw/$ntfs")
    eq("plugged in", StoragePaths.missingVolume("/mnt/media_rw/$ntfs/Game") { it == "/mnt/media_rw/$ntfs" }, null)
    eq("the phone's storage is never unplugged", StoragePaths.missingVolume("/storage/emulated/0/G") { false }, null)

    println("\n$checks checks, $failures failed")
    if (failures != 0) kotlin.system.exitProcess(1)
}
