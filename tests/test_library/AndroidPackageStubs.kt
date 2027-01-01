package android.content.pm

/** The piece of android.content.pm.PackageManager the host test needs; android.jar's own methods are only stubs. */
open class PackageManager {
    open fun getPackageInfo(packageName: String, flags: Int): PackageInfo = PackageInfo()
}

class PackageInfo {
    var lastUpdateTime: Long = 0L
}
