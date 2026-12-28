// Classes below a class of another library, generic classes with such fields, and what ObjC sees of them. The size of an
// object, where its variables lie and its method table are settled when the program first asks for the class.
import shapeskit

var failed = 0
func check(_ ok: Bool, _ what: String) {
  print(ok ? "ok   \(what)" : "FAIL \(what)")
  if !ok { failed += 1 }
}

class Triangle: Shape {
  var sides = [3, 4, 5]
  var inset = Inset(top: 1, left: 2)
  var label = "t"
  init() { super.init(name: "triangle") }
  override var corners: Int { sides.count }
  override func describe() -> String { super.describe() + " / \(sides) \(inset.total) \(label)" }
  override class func kind() -> String { "triangle, a " + super.kind() }
}
final class Right: Triangle, Drawable {
  let angle: Double = 90
  func draw() -> String { "|\\" }
  override func describe() -> String { "\(angle): " + super.describe() }
}
let right = Right()
check(right.describe() == "90.0: triangle with 3 corners, 3 / [3, 4, 5] 6.0 t", "variables behind those of another library")
check((right as Shape).corners == 3 && type(of: right as Shape).kind() == "triangle, a shape", "its methods, a class method")
check((right as Any as? Drawable)?.drawTwice() == "|\\|\\", "a protocol of another library")
check(String(describing: type(of: right)) == "Right" && right is Triangle, "its type")
check(Mirror(reflecting: right).superclassMirror?.children.map { $0.label ?? "" } == ["sides", "inset", "label"], "a mirror of its parent")

final class Framed<T>: Holder<T> {
  var border = 1.5
  var fill = Fill.plain(Inset(top: 2, left: 2))
  override func show() -> String {
    if case .plain(let i) = fill { return "[" + super.show() + "] \(border) \(i.total)" }
    return ""
  }
}
check(Framed("x", inset: Inset(top: 0, left: 0)).show() == "[x in 3.0] 1.5 7.0", "a generic class below one of another library")
check(Framed([1: "a"], inset: Inset(top: 1, left: 0)).show() == "[[1: \"a\"] in 4.0] 1.5 7.0", "the same with another type")
check(MemoryLayout<Fill>.size >= MemoryLayout<Inset>.size, "an enum of another library")

// ObjC
class Counter: Base, Target {
  var step = 10
  @objc override dynamic func act(_ n: Int) -> Int { super.act(n * step) }
  @objc override class func make() -> Int { super.make() + 1 }
}
final class Quiet: Base {}
let counter = Counter()
let target: AnyObject = counter
check((target as? Target)?.act(2) == 25, "a message through an ObjC protocol")
check((target as? Target)?.later?() == nil, "an optional method nobody wrote")
check((Quiet() as AnyObject) as? Target == nil, "a class that does not promise the protocol")
check(target.act?(1) == 35, "a message to AnyObject")
check(Counter.make() == 12, "a class method through ObjC")
weak var watched: AnyObject?
do { let short = Counter(); watched = short; check(watched != nil, "a weak AnyObject") }
check(watched == nil, "is nil once the object is gone")
let mixed: [AnyObject] = [right, counter, Quiet()]
check(mixed.filter { $0 is Base }.count == 2, "is, among objects of all kinds")
check(ObjectIdentifier(type(of: counter)) == ObjectIdentifier(Counter.self), "one address for one class")

print(failed == 0 ? "all passed" : "\(failed) FAILED")
