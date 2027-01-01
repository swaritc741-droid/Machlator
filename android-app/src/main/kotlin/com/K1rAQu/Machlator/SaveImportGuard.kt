package com.K1rAQu.Machlator

/**
 * One save import at a time for one game. No Android classes: the picker, dialog and file work stay in SavesUi, while
 * tests/test_library runs this decision on the PC. A guard is held from the picker's result until its archive has been
 * dropped or moved in; release is idempotent because Android can report a dismissed dialog through more than one callback.
 */
class SaveImportGuard private constructor(private val gameId: String) {
    private var released = false

    @Synchronized
    fun release() {
        if (released) return
        released = true
        releaseGame(gameId)
    }

    companion object {
        private val active = mutableSetOf<String>()

        @Synchronized
        fun begin(gameId: String): SaveImportGuard? {
            if (!active.add(gameId)) return null
            return SaveImportGuard(gameId)
        }

        @Synchronized
        private fun releaseGame(gameId: String) {
            active.remove(gameId)
        }
    }
}
