// All the programs of this folder in one, for a phone: each is a library beside this program (SwiftTest.app). Those with a
// main() that returns are called through it; the asynchronous ones say when they are done.
import _Concurrency

@_silgen_name("dlopen") func dlopen(_ path: UnsafePointer<CChar>, _ mode: Int32) -> UnsafeMutableRawPointer?
@_silgen_name("dlsym") func dlsym(_ library: UnsafeMutableRawPointer, _ name: UnsafePointer<CChar>) -> UnsafeMutableRawPointer?
@_silgen_name("dlerror") func dlerror() -> UnsafePointer<CChar>?
@_silgen_name("setvbuf") func setvbuf(_ file: UnsafeMutableRawPointer, _ buffer: UnsafeMutableRawPointer?, _ mode: Int32, _ size: Int) -> Int32

typealias Main = @convention(c) (Int32, UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>) -> Int32
typealias Part = @convention(c) (@convention(c) () -> Void) -> Void

nonisolated(unsafe) var waiting: CheckedContinuation<Void, Never>?

@main struct Program {
  static func main() async {
    // RTLD_DEFAULT, _IONBF: what was printed before a crash is in the log
    if let out = dlsym(UnsafeMutableRawPointer(bitPattern: -2)!, "__stdoutp") {
      _ = setvbuf(out.load(as: UnsafeMutableRawPointer.self), nil, 2, 0)
    }
    for (name, asynchronous) in [("language", false), ("resilience", false), ("bridge", false), ("containers", false), ("libraries", true), ("concurrency", true)] {
      print("== \(name)")
      guard let library = dlopen("@executable_path/part_\(name).dylib", 2),
            let entry = dlsym(library, asynchronous ? "run_part" : "main") else {
        print("FAIL \(name) is not loaded: \(dlerror().map { String(cString: $0) } ?? "?")")
        continue
      }
      if asynchronous {
        await withCheckedContinuation { continuation in
          waiting = continuation
          unsafeBitCast(entry, to: Part.self)({ waiting!.resume() })
        }
      } else {
        _ = unsafeBitCast(entry, to: Main.self)(CommandLine.argc, CommandLine.unsafeArgv)
      }
    }
    print("== the end")
  }
}
