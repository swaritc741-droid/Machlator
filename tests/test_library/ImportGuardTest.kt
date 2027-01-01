// two save imports of one game must never unpack into the shared saves_import folder at once. The decision is
// the production SaveImportGuard, run here on the PC without Android's pickers, dialogs or threads-as-UI around it.
// Run by tests/test_library/run_import_guard_test.py.

import com.K1rAQu.Machlator.SaveImportGuard
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.concurrent.thread
import kotlin.system.exitProcess

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

fun main() {
    val first = SaveImportGuard.begin("t.game")
    check("the first import of a game gets the guard", first != null)
    check("a second import of the same game is refused", SaveImportGuard.begin("t.game") == null,
        "a second guard was given")
    val otherGame = SaveImportGuard.begin("t.other-game")
    check("another game can import independently", otherGame != null)
    otherGame?.release()

    first?.release()
    val again = SaveImportGuard.begin("t.game")
    check("release lets the next import of the game begin", again != null)

    // A dialog can report cancellation through more than one callback. The stale second release must not take the
    // guard away from the import that began after the first release.
    again?.release()
    val next = SaveImportGuard.begin("t.game")
    again?.release()
    check("a repeated release of an old guard does not release the next import",
        next != null && SaveImportGuard.begin("t.game") == null,
        if (next == null) "the next import did not get the guard" else "the next import's guard was released again")
    next?.release()

    var raceFailures = 0
    repeat(100) { round ->
        val id = "t.race-$round"
        val ready = CountDownLatch(8)
        val start = CountDownLatch(1)
        val acquired = AtomicInteger()
        val winner = AtomicReference<SaveImportGuard?>()
        val threads = (0 until 8).map {
            thread(start = true) {
                ready.countDown()
                start.await()
                val g = SaveImportGuard.begin(id)
                if (g != null) {
                    acquired.incrementAndGet()
                    if (!winner.compareAndSet(null, g)) g.release()
                }
            }
        }
        ready.await()
        start.countDown()
        threads.forEach { it.join() }
        if (acquired.get() != 1) raceFailures++
        winner.get()?.release()
    }
    check("racing picker results give exactly one winner every time", raceFailures == 0, "$raceFailures/100 races")

    println(if (failures == 0) "save import guard: OK ($checks)" else "save import guard: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
