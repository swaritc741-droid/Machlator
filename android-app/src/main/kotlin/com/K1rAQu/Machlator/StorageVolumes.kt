package com.K1rAQu.Machlator

import android.content.Context
import android.net.Uri
import android.os.Environment
import android.os.storage.StorageManager
import android.provider.DocumentsContract
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import java.io.File

/** Finds the path of what was chosen in the system's picker by trying the places it may be at ([StoragePaths]). */
object StorageVolumes {
    /** [path]: where it can be read (and written, when any place allows that); null when nowhere. [report]: what was tried. */
    class Found(val path: String?, val report: String)

    fun resolve(ctx: Context, docId: String, folder: Boolean): Found {
        val volumes = runCatching { ctx.getSystemService(StorageManager::class.java).storageVolumes }.getOrDefault(emptyList())
        val mounted = volumes.mapNotNull { v -> v.uuid?.let { id -> v.directory?.let { id to it.path } } }
        val readable = ArrayList<String>()
        val report = ArrayList<String>()
        var writable: String? = null
        for (p in StoragePaths.candidates(docId, mounted)) {
            val why = unreadable(p, folder)
            if (why != null) { report += "$p: $why"; continue }
            readable += p
            if (writes(p)) { writable = p; report += "$p: ok"; break }
            report += "$p: read only"
        }
        val path = writable ?: readable.firstOrNull()
        StoreLog.init(ctx)
        StoreLog.i("MLR_STORE", "storage: $docId -> ${path ?: "no path"} (${report.joinToString("; ")}); volumes: " +
            volumes.joinToString { "${it.uuid ?: "primary"} ${it.state} ${it.directory}" })
        return Found(path, report.joinToString("\n"))
    }

    /** A folder chosen in the system's picker (ACTION_OPEN_DOCUMENT_TREE). */
    fun ofTree(ctx: Context, uri: Uri): Found {
        val id = runCatching { DocumentsContract.getTreeDocumentId(uri) }.getOrNull() ?: return Found(null, uri.toString())
        val found = resolve(ctx, id, folder = true)
        if (found.path != null) return found
        // The "Downloads" entry of the picker names its folders in its own way: the top one, and a row of MediaStore.
        val path = if (id == "downloads") Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS).path
            else id.substringAfter(':', "").toLongOrNull()?.let { mediaStorePath(ctx, it) }
        return if (path != null && unreadable(path, folder = true) == null) Found(path, "$path: ok") else Found(null, found.report.ifEmpty { uri.toString() })
    }

    /**
     * A file chosen in the system's picker (ACTION_OPEN_DOCUMENT) -> its path, when it lies in storage that has paths
     * ("primary:Download/Game.dmg"); null when it has none (a cloud's file).
     */
    fun ofDocument(ctx: Context, uri: Uri): String? {
        if (uri.scheme == "file") return uri.path
        val id = runCatching { DocumentsContract.getDocumentId(uri) }.getOrNull()
        if (id != null) {
            val colon = id.indexOf(':')
            if (colon > 0) {
                val volume = id.substring(0, colon)
                val rest = id.substring(colon + 1)
                when {
                    volume == "primary" -> return "/storage/emulated/0/$rest"
                    volume == "raw" -> return rest
                    // A memory card or a USB drive: no other provider names its files "<volume>:<path>".
                    uri.authority == "com.android.externalstorage.documents" ->
                        resolve(ctx, id, folder = false).path?.let { return it }
                    // "Downloads", "Recent" and the media categories (user report, 2026-12-09:
                    // com.android.providers.media.documents/document/document:352442, and the Downloads
                    // provider's "msf:<id>"): the id is the file's row in MediaStore, whose DATA column is its path
                    // (readable with all-files access).
                    rest.all { it.isDigit() } && rest.isNotEmpty() ->
                        mediaStorePath(ctx, rest.toLong())?.takeIf { File(it).isFile }?.let { return it }
                }
            } else if (id.isNotEmpty() && id.all { it.isDigit() }) {
                // An older Downloads provider: a plain number; the provider itself may answer _data.
                queryData(ctx, uri)?.let { return it }
            }
        }
        return queryData(ctx, uri)
    }

    private fun mediaStorePath(ctx: Context, rowId: Long): String? = runCatching {
        val files = android.provider.MediaStore.Files.getContentUri("external")
        ctx.contentResolver.query(files, arrayOf(android.provider.MediaStore.MediaColumns.DATA),
            "${android.provider.BaseColumns._ID}=?", arrayOf(rowId.toString()), null)?.use { c ->
            if (c.moveToFirst()) c.getString(0) else null
        }
    }.getOrNull()?.takeIf { it.isNotEmpty() }

    private fun queryData(ctx: Context, uri: Uri): String? = runCatching {
        ctx.contentResolver.query(uri, arrayOf("_data"), null, null, null)?.use { c ->
            if (c.moveToFirst() && c.columnCount > 0) c.getString(0) else null
        }
    }.getOrNull()?.takeIf { it.isNotEmpty() && File(it).isFile }

    /** Null when [path] can be read as a folder / a file, else the system's reason. */
    private fun unreadable(path: String, folder: Boolean): String? = try {
        val st = Os.stat(path)
        when {
            folder != OsConstants.S_ISDIR(st.st_mode) -> if (folder) "not a folder" else "not a file"
            folder && File(path).list() == null -> "cannot be listed"
            !folder && !File(path).canRead() -> "cannot be read"
            else -> null
        }
    } catch (e: ErrnoException) {
        "${OsConstants.errnoName(e.errno)} (${Os.strerror(e.errno)})"
    }

    private fun writes(path: String): Boolean = runCatching { Os.access(path, OsConstants.W_OK) }.getOrDefault(false)

    /** Whether the volume of [dir] is mounted for reading only. */
    fun readOnly(dir: File): Boolean = runCatching { Os.statvfs(dir.path).f_flag and 1L /* ST_RDONLY */ != 0L }.getOrDefault(false)
}
