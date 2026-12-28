// The parts of Swift a program meets every minute, checked by the program itself. Only the standard library is imported.
var failed = 0
func check(_ ok: Bool, _ what: String) {
  print(ok ? "ok   \(what)" : "FAIL \(what)")
  if !ok { failed += 1 }
}

// Classes: a native one, a generic one, inheritance, deinit
class Animal {
  let name: String
  init(_ name: String) { self.name = name }
  func voice() -> String { "..." }
}
final class Dog: Animal {
  override func voice() -> String { "\(name) barks" }
}
var gone: [String] = []
final class Box<T> {
  var value: T
  init(_ value: T) { self.value = value }
  deinit { gone.append("\(T.self)") }
}
let animals: [Animal] = [Dog("Rex"), Animal("Thing")]
check(animals.map { $0.voice() } == ["Rex barks", "..."], "a method is overridden")
check(animals[0] is Dog && !(animals[1] is Dog), "is")
do {
  let b = Box([1, 2, 3])
  b.value.append(4)
  check(b.value.count == 4, "a generic class")
}
check(gone == ["Array<Int>"], "deinit runs, the type has its name")

// References: weak and unowned
final class Node {
  weak var parent: Node?
  var children: [Node] = []
}
do {
  var root: Node? = Node()
  let child = Node()
  child.parent = root
  root!.children.append(child)
  check(child.parent === root, "a weak reference")
  root = nil
  check(child.parent == nil, "is nil once the object is gone")
}

// Protocols, existentials, conditional conformance, dynamic casts
protocol Shape { var area: Double { get } }
extension Shape { var described: String { "\(type(of: self)) of \(area)" } }
struct Square: Shape { var side: Double; var area: Double { side * side } }
struct Pair<A, B> { var a: A; var b: B }
extension Pair: Equatable where A: Equatable, B: Equatable {}
extension Pair: Hashable where A: Hashable, B: Hashable {}
let shapes: [any Shape] = [Square(side: 2)]
check(shapes[0].described == "Square of 4.0", "an existential")
let anything: [Any] = [1, "two", 3.0, Square(side: 1), Pair(a: 1, b: "x"), animals[0]]
check(anything.compactMap { $0 as? any Shape }.count == 1, "as? a protocol")
check(anything.compactMap { $0 as? any Hashable }.count == 4, "as? Hashable, a conditional conformance among them")
check((anything[5] as? Animal)?.name == "Rex", "as? a class")
check(Set([Pair(a: 1, b: 2), Pair(a: 1, b: 2), Pair(a: 2, b: 1)]).count == 2, "hashing")

// Enums, errors, optionals
enum Trouble: Error, Equatable { case small, big(Int) }
func risky(_ n: Int) throws -> Int {
  if n == 0 { throw Trouble.small }
  if n < 0 { throw Trouble.big(-n) }
  return n
}
do { _ = try risky(-7); check(false, "throws") } catch let e as Trouble { check(e == .big(7), "an error is thrown and caught") } catch { check(false, "the error's type") }
check((try? risky(0)) == nil && (try? risky(5)) == 5, "try?")

// Text, numbers, collections
let text = "Привіт, 世界 👋🏽"
check(text.count == 12 && text.utf8.count == 29, "characters and bytes")
check(text.uppercased().hasPrefix("ПРИВІТ"), "upper case")
check(String(text.reversed()).first == "👋🏽", "characters stay whole")
check("\(0.1 + 0.2)" == "0.30000000000000004" && Double("2.5e3") == 2500, "numbers as text and back")
check(String(255, radix: 16) == "ff" && Int("7f", radix: 16) == 127, "in base 16")
var counts: [Character: Int] = [:]
for c in "mississippi" { counts[c, default: 0] += 1 }
check(counts.sorted { $0.key < $1.key }.map { "\($0.key)\($0.value)" }.joined() == "i4m1p2s4", "a dictionary, sorted")
check((1...10).lazy.filter { $0 % 2 == 0 }.map { $0 * $0 }.reduce(0, +) == 220, "lazy sequences")
check(Array(repeating: 0, count: 3) + [1] == [0, 0, 0, 1], "arrays")

// Closures, key paths, reflection, metatypes
func counter() -> () -> Int { var n = 0; return { n += 1; return n } }
let next = counter()
_ = next()
check(next() == 2, "a closure keeps its variable")
let path = \Square.side
var square = Square(side: 3)
square[keyPath: path] = 5
check(square.area == 25 && square[keyPath: \.area] == 25, "key paths")
check(Mirror(reflecting: Pair(a: 1, b: "z")).children.map { $0.label ?? "?" } == ["a", "b"], "a mirror")
check(String(reflecting: Pair<Int, [String]>.self).hasSuffix("Pair<Swift.Int, Swift.Array<Swift.String>>"), "a type's full name")
check(MemoryLayout<Pair<UInt8, Int>>.size == 16, "a layout")

print(failed == 0 ? "all passed" : "\(failed) FAILED")
