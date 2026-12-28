// Swift classes below the runtime's NSObject, and values of Swift as objects. Runs with --foundation only.
import MiniCocoa

var failed = 0
func check(_ ok: Bool, _ what: String) {
  print(ok ? "ok   \(what)" : "FAIL \(what)")
  if !ok { failed += 1 }
}
// Foundation's overlay adds this on a Mac.
extension NSObject: @retroactive Hashable {
  public static func == (a: NSObject, b: NSObject) -> Bool { a.isEqual(b) != 0 }
  public func hash(into h: inout Hasher) { h.combine(hash()) }
}
func text(_ s: String) -> NSString { NSString(utf8String: s)! }

// A Swift class below NSObject
var ended: [Int] = []
class Model: NSObject {
  var id: Int
  var tags = ["x"]
  let note: String
  init(_ id: Int, note: String = "note") { self.id = id; self.note = note; super.init() }
  deinit { ended.append(id) }
  override func isEqual(_ other: Any?) -> Int8 { (other as? Model)?.id == id ? 1 : 0 }
  override func hash() -> Int { id }
  @objc func twice(_ n: AnyObject) -> AnyObject { NSNumber(integer: (n as! NSNumber).integerValue() * 2) }
}
final class Special: Model {
  var extra = [1: "one"]
  init() { super.init(100) }
}
final class Cell<T>: NSObject {
  var value: T
  init(_ value: T) { self.value = value; super.init() }
}
do {
  let m = Model(7)
  check(m.id == 7 && m.tags == ["x"] && m.note == "note", "a Swift class below NSObject keeps its variables")
  check(m.isEqual(Model(7)) != 0 && m.isEqual(Model(8)) == 0, "its own isEqual:")
  let s = Special()
  check(s.extra[1] == "one" && s.id == 100 && s is Model && (s as AnyObject) is NSObject, "a class below it")
  check(Cell([1, 2]).value.count == 2 && Cell("a").value == "a", "a generic class below NSObject")
  check(((s as AnyObject).twice?(NSNumber(integer: 21)) as? NSNumber)?.integerValue() == 42, "ObjC finds its method and calls it")
}
check(ended == [8, 7, 7, 100] || ended.sorted() == [7, 7, 8, 100], "deinit runs for each")

// ObjC's containers keep Swift's objects
do {
  ended = []
  let list = NSMutableArray()
  for i in 1...3 { list.add(Model(i)) }
  check(list.count() == 3 && ended.isEmpty, "NSMutableArray keeps them")
  check((list.object(at: 1) as? Model)?.id == 2, "and gives them back")
  let map = NSMutableDictionary()
  map.setObject(Model(9), forKey: text("nine"))
  check((map.object(forKey: text("nine")) as? Model)?.id == 9, "NSMutableDictionary too")
}
check(ended.count == 4, "they go with it")

// Any and AnyObject
let values: [Any] = [1, "two", Model(3), [4.0]]
let objects = values.map { $0 as AnyObject }
check((objects[0] as? Int) == 1 && (objects[1] as? String) == "two" && (objects[3] as? [Double]) == [4.0], "a value as an object and back")
check((objects[2] as? Model)?.id == 3 && objects[0] is NSObject, "an object stays itself")
let strange = NSMutableArray()
for o in objects { strange.add(o) }
check((strange.object(at: 1) as? String) == "two", "through NSMutableArray")

print(failed == 0 ? "all passed" : "\(failed) FAILED")
