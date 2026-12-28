package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.provider.OpenableColumns
import android.widget.Toast
import java.io.File

/**
 * Components shared by every game, kept in the app's own storage: Vulkan driver packages ([DriverStore]) and the
 * player's Lossless.dll for LSFG frame generation. The launcher's Components tab installs and removes them; a game's
 * screen chooses among what is installed, and can install and remove a driver itself.
 */
object Components {
    /** The player's own Lossless.dll, copied into the app's data (never part of the APK). */
    /** Arm's Mali: the GPU's device file. Its own Vulkan driver loses the device in games that PanVK gets through (2026-12-22). */
    fun hasMali(): Boolean = File("/dev/mali0").exists() || File("/sys/class/misc/mali0").exists()

    /** Where the authors of PanVK builds for Android publish them (the owner's links). */
    val MALI_DRIVERS = listOf(
        "PanVK (faux123)" to "https://github.com/faux123/panvk-faux123-driver-rg556/releases",
        "PanVK (zenithblue)" to "https://github.com/zenithblue-oss/panvk-kbase-android/releases",
    )

    fun lsfgDll(ctx: Context): File = File(GameLibrary.sharedLsfgDir(ctx), "Lossless.dll")

    fun displayName(ctx: Context, uri: Uri): String {
        ctx.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(0)?.let { return it }
        }
        return uri.lastPathSegment?.substringAfterLast('/') ?: "file"
    }

    /** The system's file picker for a driver package; the answer comes to onActivityResult. */
    fun pickDriver(activity: Activity, request: Int) = activity.startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
        addCategory(Intent.CATEGORY_OPENABLE)
        type = "*/*"
        putExtra(Intent.EXTRA_MIME_TYPES, arrayOf("application/zip", "application/x-zip-compressed", "application/octet-stream"))
    }, request)

    /**
     * Unpacks an adrenotools driver package picked by the player; [then] runs on the UI thread after either outcome, also
     * when the screen was turned meanwhile and [activity] is gone.
     */
    fun installDriver(activity: Activity, uri: Uri, then: (DriverStore.Driver?) -> Unit) {
        val app = activity.applicationContext
        val name = displayName(activity, uri)
        val progress = AlertDialog.Builder(activity)
            .setTitle(str(R.string.installing_the_driver))
            .setMessage(str(R.string.unpacking, name))
            .setCancelable(false)
            .show()
        Thread {
            val result = runCatching { DriverStore.install(app, uri, name) }
            Handler(Looper.getMainLooper()).post {
                val there = !activity.isFinishing && !activity.isDestroyed
                if (there) progress.dismiss()
                result.onSuccess { d ->
                    Toast.makeText(app, str(R.string.installed, d.name), Toast.LENGTH_LONG).show()
                    then(d)
                }.onFailure { e ->
                    val why = "$name\n\n${e.message ?: e.javaClass.simpleName}"
                    if (there) AlertDialog.Builder(activity)
                        .setTitle(str(R.string.could_not_install))
                        .setMessage(why)
                        .setPositiveButton(str(android.R.string.ok), null)
                        .show()
                    else Toast.makeText(app, why, Toast.LENGTH_LONG).show()
                    then(null)
                }
            }
        }.start()
    }

    /** What [d] has left in the shader caches of all games. Off the UI thread: folders of thousands of files. */
    private fun cachesOf(ctx: Context, d: DriverStore.Driver): List<DriverCaches.Found> {
        fun owner(x: DriverStore.Driver) = DriverCaches.Owner(x.id, x.libraryName, x.isMesa, DriverCaches.idsIn(x.dir))
        val gone = owner(d)
        val others = DriverStore.list(ctx).filter { it.id != d.id }.map { owner(it) }
        return File(ctx.filesDir, "games").listFiles().orEmpty().map { File(it, "data/shader_cache") }.filter { it.isDirectory }
            .map { DriverCaches.find(it, gone, others) }.filter { !it.nothing }
    }

    /** Asks, then removes the driver and the shaders and pipelines built for it (user, 2026-12-22); [then] on the UI thread. */
    fun confirmDeleteDriver(activity: Activity, d: DriverStore.Driver, then: () -> Unit) {
        val app = activity.applicationContext
        val text = str(R.string.the_driver_s_files_will_be, d.name)
        val ask = AlertDialog.Builder(activity)
            .setTitle(str(R.string.delete_the_driver))
            .setMessage(text)
            .setPositiveButton(str(R.string.delete)) { _, _ -> deleteDriver(activity, d, then) }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
        Thread {
            val bytes = runCatching { cachesOf(app, d).sumOf { it.bytes } }.getOrDefault(0L)
            if (bytes > 0) activity.runOnUiThread {
                if (ask.isShowing && !activity.isDestroyed) ask.setMessage(text + "\n\n" + str(R.string.shaders_built_for_it, sizeText(bytes)))
            }
        }.start()
    }

    private fun deleteDriver(activity: Activity, d: DriverStore.Driver, then: () -> Unit) {
        val app = activity.applicationContext
        val progress = AlertDialog.Builder(activity).setMessage(str(R.string.deleting_the_driver, d.name)).setCancelable(false).show()
        Thread {
            // Its ids stand in its own folder: looked up before that is gone.
            val left = runCatching { cachesOf(app, d) }.getOrDefault(emptyList())
            val bytes = left.sumOf { it.bytes }
            val gone = DriverStore.delete(app, d.id)
            val clean = gone && left.map { it.remove() }.all { it }
            Handler(Looper.getMainLooper()).post {
                val there = !activity.isFinishing && !activity.isDestroyed
                if (there) progress.dismiss()
                Toast.makeText(app, when {
                    !gone -> str(R.string.could_not_delete)
                    !clean -> str(R.string.some_cache_files_could_not_be)
                    bytes > 0 -> str(R.string.driver_deleted_with_shaders, sizeText(bytes))
                    else -> str(R.string.driver_deleted)
                }, Toast.LENGTH_LONG).show()
                then()
            }
        }.start()
    }

    /** Copies the picked file into the app's data after checking that it is a Windows DLL; [then] on the UI thread. */
    fun installLsfgDll(activity: Activity, uri: Uri, then: () -> Unit) {
        val name = displayName(activity, uri)
        Thread {
            val result = runCatching {
                val dir = GameLibrary.sharedLsfgDir(activity).apply { mkdirs() }
                val tmp = File(dir, "Lossless.dll.tmp")
                activity.contentResolver.openInputStream(uri)?.use { input -> tmp.outputStream().use { input.copyTo(it) } }
                    ?: error(str(R.string.the_file_cannot_be_opened))
                val head = ByteArray(2)
                tmp.inputStream().use { it.read(head) }
                if (tmp.length() < 64 * 1024 || head[0] != 'M'.code.toByte() || head[1] != 'Z'.code.toByte()) {
                    tmp.delete()
                    error(str(R.string.this_is_not_lossless_dll_no))
                }
                val target = lsfgDll(activity)
                target.delete()
                // The translated shaders belong to the previous file.
                File(dir, "shaders.cache").delete()
                if (!tmp.renameTo(target)) error(str(R.string.could_not_save_the_file))
                target.length()
            }
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                result.onSuccess { size ->
                    Toast.makeText(activity, str(R.string.installed_2, name, sizeText(size)),
                        Toast.LENGTH_LONG).show()
                }.onFailure { e ->
                    AlertDialog.Builder(activity).setTitle("Lossless.dll").setMessage("$name: ${e.message}")
                        .setPositiveButton(str(android.R.string.ok), null).show()
                }
                then()
            }
        }.start()
    }

    fun deleteLsfg(ctx: Context) {
        GameLibrary.sharedLsfgDir(ctx).deleteRecursively()
    }

    /** Asks first, like the drivers: the file is the player's own and has to be found again to bring LSFG back. */
    fun confirmDeleteLsfg(activity: Activity, then: () -> Unit) {
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.delete_lossless_dll))
            .setMessage(str(R.string.the_file_and_the_shaders_translated))
            .setPositiveButton(str(R.string.delete)) { _, _ ->
                deleteLsfg(activity)
                then()
            }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    /** The sets of QNN libraries for FSR 4 Lite on the NPU ([NpuPacks]): downloaded here or installed from a file. */
    fun npuArch(): String? = NpuFiles.archOf(SocNames.model)
    fun npuPacks(ctx: Context): List<NpuPacks.Pack> = NpuPacks.list(ctx.filesDir)
    fun npuPack(ctx: Context): NpuPacks.Pack? = NpuPacks.active(ctx.filesDir, npuArch())

    /** The phone may have an NPU the files are for: any Qualcomm chip, whether or not its model is known here. */
    fun npuPossible(): Boolean = npuArch() != null || SocNames.vendor == "Qualcomm"

    /** Said of a set that is not made for this chip's NPU; null when it is, or when the chip is not known. */
    fun npuWarning(arch: String): String? {
        val chip = npuArch()
        return if (chip == null || chip == arch) null
        else str(R.string.for_hexagon_v_and_this_phone, arch, chip)
    }

    /** Which of the installed sets to use. */
    fun chooseNpuPack(activity: Activity, then: () -> Unit) {
        val packs = npuPacks(activity)
        val current = npuPack(activity)?.id
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.npu_files))
            .setSingleChoiceItems(packs.map { npuLabel(it) }.toTypedArray(), packs.indexOfFirst { it.id == current }) { dialog, which ->
                NpuPacks.choose(activity.filesDir, packs[which].id)
                dialog.dismiss()
                then()
            }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    private fun npuLabel(p: NpuPacks.Pack) =
        p.title + (if (p.downloaded) "" else str(R.string.from_a_file))

    /** The Hexagon version to download the files for, when the phone's own is not known here or another is to be tried. */
    fun chooseNpuArch(activity: Activity, then: () -> Unit) {
        val chip = npuArch()
        val archs = NpuFiles.archs
        val items = archs.map {
            "Hexagon V$it · " + sizeText(NpuFiles.downloadBytes(it)) +
                (if (it == chip) str(R.string.this_phone) else "")
        }
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.version_of_the_npu))
            .setItems(items.toTypedArray()) { _, which -> downloadNpu(activity, archs[which], then) }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    /** Installs a set from a picked archive and makes it the one in use; [then] runs on the UI thread after either outcome. */
    fun installNpuPack(activity: Activity, uri: Uri, then: () -> Unit) {
        val name = displayName(activity, uri)
        val cancelled = java.util.concurrent.atomic.AtomicBoolean(false)
        val dialog = AlertDialog.Builder(activity)
            .setTitle(str(R.string.installing_the_npu_files))
            .setMessage(name).setCancelable(false)
            .setNegativeButton(str(R.string.cancel)) { _, _ -> cancelled.set(true) }
            .show()
        Thread({
            var shown = -1
            val result = runCatching {
                val total = activity.contentResolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)?.use { c ->
                    if (c.moveToFirst() && !c.isNull(0)) c.getLong(0) else 0L
                } ?: 0L
                val input = activity.contentResolver.openInputStream(uri)
                    ?: error(str(R.string.the_file_cannot_be_opened))
                val pack = input.use {
                    NpuPacks.install(activity.filesDir, name, it, total, npuArch(), { cancelled.get() || activity.isDestroyed }) { share ->
                        val percent = (share * 100).toInt()
                        if (percent != shown) {
                            shown = percent
                            activity.runOnUiThread { if (dialog.isShowing) dialog.setMessage("$name\n\n$percent %") }
                        }
                    }
                }
                NpuPacks.choose(activity.filesDir, pack.id)
                pack
            }
            result.onFailure { android.util.Log.w("MLR_NPU", "QNN files from a file: $it") }
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                if (dialog.isShowing) dialog.dismiss()
                result.onSuccess { p ->
                    val warning = npuWarning(p.arch)
                    if (warning == null) Toast.makeText(activity, str(R.string.installed, p.title), Toast.LENGTH_LONG).show()
                    else AlertDialog.Builder(activity).setTitle(p.title).setMessage(warning).setPositiveButton(str(android.R.string.ok), null).show()
                }.onFailure { e ->
                    if ((e as? NpuPacks.Refused)?.why != NpuPacks.Why.CANCELLED) AlertDialog.Builder(activity)
                        .setTitle(str(R.string.could_not_install))
                        .setMessage("$name\n\n${npuReason(e)}")
                        .setPositiveButton(str(android.R.string.ok), null)
                        .show()
                }
                then()
            }
        }, "mlr-npu-pack").start()
    }

    private fun npuReason(e: Throwable): String {
        val r = e as? NpuPacks.Refused ?: return e.message ?: e.javaClass.simpleName
        return when (r.why) {
            NpuPacks.Why.NOT_ARCHIVE -> str(R.string.this_is_not_an_archive_the)
            NpuPacks.Why.MISSING -> str(R.string.the_archive_has_no, r.what)
            NpuPacks.Why.WRONG_FILE -> str(R.string.is_not_for_an_android_phone, r.what)
            NpuPacks.Why.DAMAGED -> str(R.string.the_archive_is_damaged, r.what).trim()
            NpuPacks.Why.TOO_BIG -> str(R.string.is_too_big, r.what)
            NpuPacks.Why.CANCELLED -> str(R.string.cancelled)
        }
    }

    /** Says what will be downloaded, from where and under which licence, and does it on a yes; [then] on the UI thread. */
    fun downloadNpu(activity: Activity, arch: String, then: () -> Unit) {
        val down = sizeText(NpuFiles.downloadBytes(arch))
        val disk = sizeText(NpuFiles.diskBytes(arch))
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.download_the_npu_files) + " · V$arch")
            .setMessage(str(R.string.qualcomm_s_qnn_runtime_to_download, NpuFiles.VERSION, down, disk, NpuFiles.LICENSE_NAME))
            .setPositiveButton(str(R.string.accept_and_download)) { _, _ -> fetchNpu(activity, arch, then) }
            .setNeutralButton(str(R.string.page_of_the_package)) { _, _ ->
                runCatching { activity.startActivity(android.content.Intent(android.content.Intent.ACTION_VIEW, Uri.parse(NpuFiles.PAGE))) }
            }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    private fun fetchNpu(activity: Activity, arch: String, then: () -> Unit) {
        val cancelled = java.util.concurrent.atomic.AtomicBoolean(false)
        val title = str(R.string.downloading_the_npu_files)
        val dialog = AlertDialog.Builder(activity).setTitle(title).setMessage("0 %").setCancelable(false)
            .setNegativeButton(str(R.string.cancel)) { _, _ -> cancelled.set(true) }
            .show()
        val dir = NpuPacks.downloadDir(activity.filesDir, arch)
        Thread({
            var shown = -1
            val result = runCatching {
                NpuFiles.install(dir, arch, NpuFiles.Http(), { cancelled.get() || activity.isDestroyed },
                    { NpuPacks.describe(it, NpuFiles.VERSION, arch, "") }) { share ->
                    val percent = (share * 100).toInt()
                    if (percent != shown) {
                        shown = percent
                        activity.runOnUiThread { if (dialog.isShowing) dialog.setMessage("$percent %") }
                    }
                }
            }
            result.onSuccess { NpuPacks.choose(activity.filesDir, dir.name) }
            result.onFailure { if (!cancelled.get()) StoreLog.i("MLR_STORE", "npu files: v$arch: ${Https.reason(it)}") }
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                if (dialog.isShowing) dialog.dismiss()
                result.onSuccess {
                    Toast.makeText(activity, str(R.string.the_npu_files_are_installed), Toast.LENGTH_LONG).show()
                }.onFailure { e ->
                    if (!cancelled.get()) AlertDialog.Builder(activity)
                        .setTitle(str(R.string.could_not_download))
                        .setMessage(e.message ?: e.javaClass.simpleName)
                        .setPositiveButton(str(android.R.string.ok), null)
                        .show()
                }
                then()
            }
        }, "mlr-npu-files").start()
    }

    /** The network of the frame generator NFRU: what it is, whose and under which licence; downloaded on a yes. */
    fun downloadNfru(activity: Activity, then: () -> Unit) {
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.download_the_nfru_network))
            .setMessage(str(R.string.arm_s_network_to_download, sizeText(NfruFile.BYTES), NfruFile.LICENSE_NAME))
            .setPositiveButton(str(R.string.accept_and_download)) { _, _ -> fetchNfru(activity, then) }
            .setNeutralButton(str(R.string.page_of_the_package)) { _, _ ->
                runCatching { activity.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(NfruFile.PAGE))) }
            }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    private fun fetchNfru(activity: Activity, then: () -> Unit) {
        val cancelled = java.util.concurrent.atomic.AtomicBoolean(false)
        val dialog = AlertDialog.Builder(activity).setTitle(str(R.string.downloading_the_nfru_network)).setMessage("0 %").setCancelable(false)
            .setNegativeButton(str(R.string.cancel)) { _, _ -> cancelled.set(true) }
            .show()
        Thread({
            var shown = 0
            val result = runCatching {
                NfruFile.install(activity.filesDir, cancelled = { cancelled.get() || activity.isDestroyed }) { share ->
                    val percent = (share * 100).toInt()
                    if (percent != shown) {
                        shown = percent
                        activity.runOnUiThread { if (dialog.isShowing) dialog.setMessage("$percent %") }
                    }
                }
            }
            result.onFailure { if (!cancelled.get()) StoreLog.i("MLR_STORE", "nfru network: ${Https.reason(it)}") }
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                if (dialog.isShowing) dialog.dismiss()
                result.onSuccess {
                    Toast.makeText(activity, str(R.string.installed, "NFRU"), Toast.LENGTH_LONG).show()
                }.onFailure { e ->
                    if (!cancelled.get()) AlertDialog.Builder(activity)
                        .setTitle(str(R.string.could_not_download))
                        .setMessage(e.message ?: e.javaClass.simpleName)
                        .setPositiveButton(str(android.R.string.ok), null)
                        .show()
                }
                then()
            }
        }, "mlr-nfru-file").start()
    }

    fun confirmDeleteNfru(activity: Activity, then: () -> Unit) {
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.delete_the_nfru_network))
            .setPositiveButton(str(R.string.delete)) { _, _ ->
                NfruFile.delete(activity.filesDir)
                then()
            }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    fun confirmDeleteNpu(activity: Activity, pack: NpuPacks.Pack, then: () -> Unit) {
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.delete_the_npu_files))
            .setMessage(npuLabel(pack) + "\n\n" + str(R.string.without_files_for_this_phone_s))
            .setPositiveButton(str(R.string.delete)) { _, _ ->
                NpuPacks.delete(activity.filesDir, pack.id)
                then()
            }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

}
