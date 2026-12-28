// async / await, tasks, actors, streams and clocks: libswift_Concurrency on the runtime's dispatch queues.
import _Concurrency

@MainActor var failed = 0
@MainActor func check(_ ok: Bool, _ what: String) {
  print(ok ? "ok   \(what)" : "FAIL \(what)")
  if !ok { failed += 1 }
}

func twice(_ n: Int) async -> Int {
  await Task.yield()
  return n * 2
}
struct Refused: Error {}
func refuses() async throws -> Int { await Task.yield(); throw Refused() }

actor Account {
  private(set) var sum = 0
  func add(_ n: Int) { sum += n }
  func addSlowly(_ n: Int) async { let before = sum; await Task.yield(); sum = max(sum, before) + n }
}
@globalActor actor Archive { static let shared = Archive() }
@Archive var archived: [Int] = []
@Archive func archive(_ n: Int) { archived.append(n) }

// What @TaskLocal writes: macros need a plugin of the toolchain.
enum Request { static let name = TaskLocal<String>(wrappedValue: "none") }

final class Token: Sendable {
  let ended: @Sendable () -> Void
  init(_ ended: @escaping @Sendable () -> Void) { self.ended = ended }
  deinit { ended() }
}

#if !PART
@main
#endif
@MainActor struct Program {
  static func main() async {
    check(await twice(21) == 42, "await")
    do { _ = try await refuses(); check(false, "an error") } catch { check(error is Refused, "an error comes through await") }

    async let a = twice(1), b = twice(2), c = twice(3)
    check(await a + b + c == 12, "async let")

    let sum = await withTaskGroup(of: Int.self) { group in
      for i in 1...1000 { group.addTask { await twice(i) } }
      var sum = 0
      for await n in group { sum += n }
      return sum
    }
    check(sum == 1_001_000, "a group of 1000 tasks")

    let account = Account()
    await withTaskGroup(of: Void.self) { group in
      for i in 1...500 { group.addTask { await account.add(i) } }
    }
    check(await account.sum == 125_250, "an actor lets one in at a time")

    await withTaskGroup(of: Void.self) { group in
      for i in 1...200 { group.addTask { await archive(i) } }
    }
    check(await archived.count == 200, "a global actor")

    let inside = await Request.name.withValue("outer") {
      await Task { await Task.yield(); return Request.name.get() }.value
    }
    check(inside == "outer" && Request.name.get() == "none", "a task-local value")

    let numbers = AsyncStream<Int> { continuation in
      Task.detached { for i in 0..<100 { continuation.yield(i); if i % 10 == 0 { await Task.yield() } }; continuation.finish() }
    }
    var got: [Int] = []
    for await n in numbers { got.append(n) }
    check(got == Array(0..<100), "a stream keeps its order")

    let answer: Int = await withCheckedContinuation { continuation in
      Task.detached(priority: .background) { continuation.resume(returning: 7) }
    }
    check(answer == 7, "a continuation is resumed from another thread")

    let clock = ContinuousClock()
    let took = await clock.measure { try? await Task.sleep(for: .milliseconds(120)) }
    check(took >= .milliseconds(120) && took < .milliseconds(500), "sleep: \(took)")

    let endless = Task { () -> Bool in
      while !Task.isCancelled { try? await Task.sleep(for: .milliseconds(5)) }
      return true
    }
    endless.cancel()
    check(await endless.value, "a task is cancelled")

    let first = await withTaskGroup(of: String.self) { group in
      group.addTask { try? await Task.sleep(for: .seconds(20)); return "slow" }
      group.addTask { try? await Task.sleep(for: .milliseconds(10)); return "fast" }
      let first = await group.next()!
      group.cancelAll()
      return first
    }
    check(first == "fast", "the first of two, the other is cancelled in its sleep")

    let freed = await withCheckedContinuation { (continuation: CheckedContinuation<Bool, Never>) in
      let token = Token { continuation.resume(returning: true) }
      Task.detached { _ = token; await Task.yield() }
    }
    check(freed, "what a task holds is let go with it")

    MainActor.assertIsolated("main runs on the main actor")
    let back = await Task.detached { await MainActor.run { MainActor.assertIsolated(); return 1 } }.value
    check(back == 1, "from another thread to the main actor and back")
    let hops = await clock.measure {
      for _ in 0..<40 { await Task.detached { await MainActor.run {} }.value }
    }
    check(hops < .milliseconds(800), "the main thread wakes when there is work: 40 times in \(hops)")
    print(failed == 0 ? "all passed" : "\(failed) FAILED")
  }
}

#if PART  // everything.swift
@_cdecl("run_part") public func runPart(_ done: @escaping @Sendable @convention(c) () -> Void) {
  Task { @MainActor in
    await Program.main()
    done()
  }
}
#endif
