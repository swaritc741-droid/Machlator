package android.content.res

import java.io.ByteArrayInputStream
import java.io.FileNotFoundException
import java.io.InputStream

/** The piece of android.content.res.AssetManager the host test needs; android.jar's own methods are only stubs. */
class AssetManager(private val files: Map<String, ByteArray> = emptyMap()) : AutoCloseable {
    fun list(path: String): Array<String> {
        val prefix = if (path.isEmpty()) "" else "$path/"
        return files.keys.mapNotNull { key ->
            key.removePrefix(prefix).takeIf { key.startsWith(prefix) && it.isNotEmpty() && '/' !in it }
        }.toTypedArray()
    }

    fun open(path: String): InputStream = files[path]?.let(::ByteArrayInputStream) ?: throw FileNotFoundException(path)

    override fun close() = Unit
}
