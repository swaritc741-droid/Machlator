// The other libraries of the toolchain: regular expressions, observation, atomics and locks.
import Observation
import RegexBuilder
import Synchronization
import _Concurrency
import _StringProcessing

nonisolated(unsafe) var failed = 0
func check(_ ok: Bool, _ what: String) {
  print(ok ? "ok   \(what)" : "FAIL \(what)")
  if !ok { failed += 1 }
}

// What @Observable writes
final class Model: Observable, Sendable {
  private let registrar = ObservationRegistrar()
  private let stored = Mutex(0)
  var value: Int {
    get { registrar.access(self, keyPath: \.value); return stored.withLock { $0 } }
    set { registrar.withMutation(of: self, keyPath: \.value) { stored.withLock { $0 = newValue } } }
  }
}
let hits = Atomic<Int>(0)
let total = Mutex(0)
let many = Atomic<Int>(0)

#if !PART
@main
#endif
@MainActor struct Program {
  static func main() async throws {
    let line = "2026-12-26 machlator 0.6.25 (526)"
    let date = try Regex(#"(\d{4})-(\d\d)-(\d\d)"#)
    let found = try date.firstMatch(in: line)
    check(found?.output[1].substring == "2026" && found?.output[3].substring == "26", "a regular expression made at run time")
    let version = Regex {
      Capture { OneOrMore(.digit); "."; OneOrMore(.digit); "."; OneOrMore(.digit) }
      " ("
      TryCapture { OneOrMore(.digit) } transform: { Int($0) }
      ")"
    }
    let match = line.firstMatch(of: version)
    check(match?.1 == "0.6.25" && match?.2 == 526, "one written with RegexBuilder")
    check("a1b22c333".replacing(#/\d+/#, with: { "<\($0.output.count)>" }) == "a<1>b<2>c<3>", "one written as a literal")

    let model = Model()
    withObservationTracking { _ = model.value } onChange: { hits.wrappingAdd(1, ordering: .relaxed) }
    model.value = 5
    model.value = 6
    check(hits.load(ordering: .relaxed) == 1 && model.value == 6, "a change is told once")

    await withTaskGroup(of: Void.self) { group in
      for i in 1...200 {
        group.addTask {
          for _ in 0..<100 { many.wrappingAdd(1, ordering: .relaxed) }
          total.withLock { $0 += i }
        }
      }
    }
    check(many.load(ordering: .relaxed) == 20_000, "an atomic counter")
    check(total.withLock { $0 } == 20_100, "a mutex")
    print(failed == 0 ? "all passed" : "\(failed) FAILED")
  }
}

#if PART  // everything.swift
@_cdecl("run_part") public func runPart(_ done: @escaping @Sendable @convention(c) () -> Void) {
  Task { @MainActor in
    try! await Program.main()
    done()
  }
}
#endif
