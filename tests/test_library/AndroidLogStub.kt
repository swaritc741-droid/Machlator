package android.util

/** android.jar's Log methods throw "Stub!" off the phone; the PC test keeps them as no-ops. */
object Log {
    @JvmStatic fun i(tag: String?, msg: String?): Int = 0
    @JvmStatic fun w(tag: String?, msg: String?): Int = 0
    @JvmStatic fun e(tag: String?, msg: String?): Int = 0
}
