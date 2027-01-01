package com.K1rAQu.Machlator

import java.io.File
import java.io.IOException
import java.io.InputStream

/**
 * Mac games a store gives as a plain folder without an .app: a script starts them. The launcher knows a game by its .app,
 * so it writes a small one into the folder: an Info.plist and a start script that does what the game's own script does, in
 * the words [LaunchScript] reads. None of the game's files is changed. Android-free, tested on the PC (tests/test_library).
 *
 * The one there is: tModLoader, Terraria's mods, free on Steam. It is a .NET program, tModLoader.dll; its script
 * (start-tModLoader.sh, LaunchUtils) reads the .NET version from tModLoader.runtimeconfig.json, has Microsoft's installer
 * put that runtime into the folder dotnet_arm64 and starts "dotnet tModLoader.dll" there, with its libraries for the Mac on
 * DYLD_LIBRARY_PATH. It looks for Terraria in the folder beside its own.
 */
object FolderGames {
    class Game(
        val name: String,
        val steamId: Int,
        /** The game it belongs to and cannot do without: its number in Steam, and its .app as seen from this one's folder. */
        val baseSteamId: Int, val baseName: String, val baseApp: String,
        val bundleId: String,
        /** Files that tell the folder, as paths in it. */ val files: List<String>,
        /** The program .NET starts, and the file that names the .NET it wants. */ val dll: String, val config: String,
        /** The folder with its libraries for the Mac. */ val libraries: String,
        /** What the program is told besides. */ val arguments: String,
    )

    val ALL = listOf(
        Game("tModLoader", steamId = 1281930, baseSteamId = 105600, baseName = "Terraria", baseApp = "../Terraria/Terraria.app",
            bundleId = "net.tmodloader.tModLoader",
            files = listOf("tModLoader.dll", "tModLoader.runtimeconfig.json", "LaunchUtils/ScriptCaller.sh"),
            dll = "tModLoader.dll", config = "tModLoader.runtimeconfig.json", libraries = "Libraries/Native/OSX",
            // Its own word for "this copy came from Steam": it goes by a folder named steamapps, which there is none of here,
            // and would take the copy for one of GOG's.
            arguments = "-steam"),
    )

    /** Where .NET goes, as the game's own script has it on a Mac with Apple silicon. */
    const val DOTNET_DIR = "dotnet_arm64"
    const val PROGRAM = "$DOTNET_DIR/dotnet"
    /** Room .NET 8 for the Mac takes unpacked, and as it is downloaded. */
    const val DOTNET_ROOM = 110L shl 20

    fun ofSteam(appId: Int): Game? = ALL.firstOrNull { it.steamId == appId }

    /** The game whose files are among [paths] (of a store's list, in any case); null for any other. */
    fun among(paths: Iterable<String>): Game? {
        val have = paths.mapTo(HashSet()) { it.lowercase() }
        return ALL.firstOrNull { g -> g.files.all { it.lowercase() in have } }
    }

    fun inFolder(dir: File): Game? = ALL.firstOrNull { g -> g.files.all { File(dir, it).isFile } }

    /** The version of .NET a runtimeconfig.json names: { "runtimeOptions": { "framework": { "name": "Microsoft.NETCore.App", "version": "8.0.0" } } }. */
    fun dotnetVersion(config: String): String? =
        Regex("\"name\"\\s*:\\s*\"Microsoft\\.NETCore\\.App\"\\s*,\\s*\"version\"\\s*:\\s*\"(\\d+\\.\\d+\\.\\d+[0-9A-Za-z.-]*)\"").find(config)?.groupValues?.get(1)

    /** Microsoft's own archive of that runtime, the one its installer takes. */
    fun dotnetUrl(version: String): String = "https://builds.dotnet.microsoft.com/dotnet/Runtime/$version/dotnet-runtime-$version-osx-arm64.tar.gz"

    fun hasDotnet(dir: File, version: String): Boolean {
        val at = File(dir, DOTNET_DIR)
        return File(at, "shared/Microsoft.NETCore.App/$version/libcoreclr.dylib").isFile && File(at, "host/fxr/$version/libhostfxr.dylib").isFile &&
            runCatching { MachO.probe(File(dir, PROGRAM)).hasArm64 }.getOrDefault(false)
    }

    /**
     * Makes [dir] ready to start: .NET where it is missing or of another version, then the .app. [open] gives the bytes of
     * an address, [unpack] the files of an archive one by one.
     */
    fun prepare(dir: File, game: Game, open: (String) -> InputStream, unpack: (InputStream, (String, InputStream) -> Unit) -> Unit, log: (String) -> Unit) {
        val version = dotnetVersion(File(dir, game.config).readText()) ?: throw IOException("${game.config} names no version of .NET")
        if (!hasDotnet(dir, version)) {
            val part = File(dir, "$DOTNET_DIR.part")
            if (part.exists() && !part.deleteRecursively()) throw IOException("cannot clear $part")
            log("${game.name}: .NET $version is fetched from ${dotnetUrl(version)}")
            var files = 0
            var bytes = 0L
            open(dotnetUrl(version)).use { input ->
                unpack(input) { path, data ->
                    val parts = path.split('/').filter { it.isNotEmpty() && it != "." }
                    if (parts.isEmpty() || parts.any { it == ".." || '\\' in it }) throw IOException("a name that leads out of the archive: $path")
                    val to = File(part, parts.joinToString("/"))
                    to.parentFile?.mkdirs()
                    to.outputStream().use { bytes += data.copyTo(it, 1 shl 16) }
                    files++
                }
            }
            val old = File(dir, DOTNET_DIR)
            if (old.exists() && !old.deleteRecursively()) throw IOException("cannot remove $old")
            if (!part.renameTo(old)) throw IOException("cannot make $old")
            if (!hasDotnet(dir, version)) throw IOException("what came is not .NET $version for the Mac")
            log("${game.name}: .NET $version is there: $files files, $bytes bytes")
        }
        writeApp(dir, game, version)
    }

    private fun writeApp(dir: File, game: Game, version: String) {
        val contents = File(dir, "${game.name}.app/Contents")
        fun put(path: String, text: String) {
            val f = File(contents, path)
            if (f.isFile && runCatching { f.readText() }.getOrNull() == text) return
            f.parentFile?.mkdirs()
            f.writeText(text)
        }
        put("MacOS/launch.sh", """
            #!/bin/sh
            # Written by Machlator: what the game's own start script does (.NET $version)
            cd "${'$'}(dirname "${'$'}0")/../../.."
            export DYLD_LIBRARY_PATH="${'$'}(pwd)/${game.libraries}"
            export DOTNET_ROLL_FORWARD=Disable
            exec ./$PROGRAM ${game.dll} ${game.arguments} "${'$'}@"
        """.trimIndent() + "\n")
        put("Info.plist", """
            <?xml version="1.0" encoding="UTF-8"?>
            <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
            <plist version="1.0">
            <dict>
                <key>CFBundleExecutable</key>
                <string>launch.sh</string>
                <key>CFBundleIdentifier</key>
                <string>${game.bundleId}</string>
                <key>CFBundleName</key>
                <string>${game.name}</string>
                <key>CFBundlePackageType</key>
                <string>APPL</string>
            </dict>
            </plist>
        """.trimIndent() + "\n")
    }
}
