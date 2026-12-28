// Strings, arrays, dictionaries, sets, numbers, data and errors across the border: Swift's handed to the runtime's
// Foundation, the runtime's handed to Swift, and classes a program derives from Foundation's containers with a storage of
// their own. The runtime must read what is not its own by the messages every such object answers
// (runtime/frameworks/frameworks_foreign.inl). Parts can be named: containers strings sets
import MiniCocoa

var failed = 0
func check(_ ok: Bool, _ what: String) {
  print(ok ? "ok   \(what)" : "FAIL \(what)")
  if !ok { failed += 1 }
}
// Foundation's overlay adds these on a Mac.
extension NSObject: @retroactive Hashable {
  public static func == (a: NSObject, b: NSObject) -> Bool { a.isEqual(b) != 0 }
  public func hash(into h: inout Hasher) { h.combine(hash()) }
}
@_silgen_name("$sSS12_cocoaStringSSyXl_tcfC") func swiftString(_ cocoa: __owned AnyObject) -> String
func text(_ s: String) -> NSString { NSString(utf8String: s)! }
func text(_ o: Any?) -> String { (o as? NSString).map { String(cString: $0.utf8String()!) } ?? "(no string)" }
func number(_ i: Int) -> NSNumber { NSNumber(integer: i) }
extension String: @retroactive _ObjectiveCBridgeable {
  public func _bridgeToObjectiveC() -> NSString { unsafeBitCast(_bridgeToObjectiveCImpl(), to: NSString.self) }
  public static func _forceBridgeFromObjectiveC(_ o: NSString, result: inout String?) { result = swiftString(o) }
  public static func _conditionallyBridgeFromObjectiveC(_ o: NSString, result: inout String?) -> Bool { result = swiftString(o); return true }
  public static func _unconditionallyBridgeFromObjectiveC(_ o: NSString?) -> String { o.map { swiftString($0) } ?? "" }
}
extension Int: @retroactive _ObjectiveCBridgeable {
  public func _bridgeToObjectiveC() -> NSNumber { number(self) }
  public static func _forceBridgeFromObjectiveC(_ o: NSNumber, result: inout Int?) { result = o.integerValue() }
  public static func _conditionallyBridgeFromObjectiveC(_ o: NSNumber, result: inout Int?) -> Bool { result = o.integerValue(); return true }
  public static func _unconditionallyBridgeFromObjectiveC(_ o: NSNumber?) -> Int { o?.integerValue() ?? 0 }
}
extension Array: @retroactive _ObjectiveCBridgeable {
  public func _bridgeToObjectiveC() -> NSArray { objc(self) }
  public static func _forceBridgeFromObjectiveC(_ o: NSArray, result: inout [Element]?) { _ = _conditionallyBridgeFromObjectiveC(o, result: &result) }
  public static func _conditionallyBridgeFromObjectiveC(_ o: NSArray, result: inout [Element]?) -> Bool {
    let all = [AnyObject](_immutableCocoaArray: o).compactMap { $0 as? Element }
    result = all.count == o.count() ? all : nil
    return result != nil
  }
  public static func _unconditionallyBridgeFromObjectiveC(_ o: NSArray?) -> [Element] {
    var r: [Element]?
    if let o { _forceBridgeFromObjectiveC(o, result: &r) }
    return r ?? []
  }
}
func objc<T>(_ a: [T]) -> NSArray { unsafeBitCast(a._bridgeToObjectiveCImpl(), to: NSArray.self) }
func objc<K, V>(_ d: [K: V]) -> NSDictionary { unsafeBitCast(d._bridgeToObjectiveCImpl(), to: NSDictionary.self) }
func objc<T>(_ s: Set<T>) -> NSSet { unsafeBitCast(s._bridgeToObjectiveCImpl(), to: NSSet.self) }

final class Model: NSObject {
  static var alive = 0
  let id: Int
  init(_ id: Int) { self.id = id; Model.alive += 1; super.init() }
  deinit { Model.alive -= 1 }
  override func isEqual(_ other: Any?) -> Int8 { (other as? Model)?.id == id ? 1 : 0 }
  override func hash() -> Int { id % 7 }  // several with one hash
}
// What a for-in loop of an Objective-C program does.
func walk(_ container: NSObject) -> [AnyObject] {
  var state = [UInt](repeating: 0, count: 8)
  var out: [AnyObject] = []
  let room = UnsafeMutablePointer<UnsafeRawPointer?>.allocate(capacity: 16)
  defer { room.deallocate() }
  state.withUnsafeMutableBufferPointer { s in
    while true {
      let n = container.countByEnumerating(withState: s.baseAddress!, objects: room, count: 16)
      if n == 0 { break }
      let items = UnsafePointer<UnsafeRawPointer?>(bitPattern: s[1])!
      for i in 0..<Int(n) { out.append(Unmanaged<AnyObject>.fromOpaque(items[i]!).takeUnretainedValue()) }
    }
  }
  return out
}
func drain(_ e: NSEnumerator) -> [AnyObject] {
  var out: [AnyObject] = []
  while let o = e.nextObject() { out.append(o as AnyObject) }
  return out
}
@_silgen_name("sel_registerName") func sel_registerName(_ name: UnsafePointer<CChar>) -> UnsafeRawPointer
func pool(_ run: () -> Void) {
  let p = objc_autoreleasePoolPush()
  run()
  objc_autoreleasePoolPop(p)
}
@_silgen_name("objc_autoreleasePoolPush") func objc_autoreleasePoolPush() -> UnsafeMutableRawPointer?
@_silgen_name("objc_autoreleasePoolPop") func objc_autoreleasePoolPop(_ p: UnsafeMutableRawPointer?)

let parts = CommandLine.arguments.dropFirst()
func part(_ name: String, _ run: () -> Void) { if parts.isEmpty || parts.contains(name) { pool(run) } }
let texts = [("an empty string", ""), ("a short string", "abc"), ("a long one", "a string that does not fit into sixteen bytes"),
             ("not ASCII", "Привіт, світе, 👋🏽"), ("short, not ASCII", "é👋"), ("a very long one", String(repeating: "довгий рядок ", count: 5000))]

// Swift's as Objective-C sees them
part("arrays") {
  let swift: [Model] = [Model(1), Model(2), Model(3)]
  let bridged = swift._bridgeToObjectiveCImpl()
  let array = unsafeBitCast(bridged, to: NSArray.self)
  check(array.count() == 3 && (array.object(at: 2) as? Model)?.id == 3, "a Swift array answers -count and -objectAtIndex:")
  check(bridged is NSArray, "it is an NSArray")
  let list = NSMutableArray()
  list.addObjects(fromArray: bridged)
  check(list.count() == 3 && (list.object(at: 0) as? Model)?.id == 1, "NSMutableArray takes its objects")
  check(list.isEqual(toArray: bridged) != 0 && array.isEqual(toArray: list) != 0, "isEqualToArray: both ways")
  check(list.isEqual(bridged) != 0 && array.isEqual(list) != 0 && array.hash() == list.hash(), "isEqual: and hash both ways")
  check((array.firstObject() as? Model)?.id == 1 && (array.lastObject() as? Model)?.id == 3, "-firstObject, -lastObject")
  check(array.contains(Model(2)) != 0 && array.contains(Model(9)) == 0 && array.index(of: Model(3)) == 2, "-containsObject:, -indexOfObject:")
  check(walk(array).count == 3 && drain(array.objectEnumerator()).compactMap { ($0 as? Model)?.id } == [1, 2, 3], "walked in both ways")
  check((array.subarray(with: NSRange(location: 1, length: 2)) as? NSArray)?.count() == 2, "-subarrayWithRange:")
  check((array.adding(Model(4)) as? NSArray)?.count() == 4, "-arrayByAddingObject:")
  check(NSArray(array: array).count() == 3 && NSMutableArray(array: array).count() == 3, "+arrayWithArray:, -initWithArray:")
}
part("lazy") {  // arrays whose objects are made when they are asked for
  let words = objc(["один", "two", "", "a string that does not fit into sixteen bytes"])
  check(words.count() == 4 && text(words.object(at: 0)) == "один" && text(words.lastObject()) == "a string that does not fit into sixteen bytes", "an array of Swift strings")
  check(text(words.componentsJoined(by: "|")) == "один|two||a string that does not fit into sixteen bytes", "joined: \(text(words.componentsJoined(by: "|")))")
  check(words.contains(text("two")) != 0 && words.index(of: text("two")) == 1, "a string of ours found in it")
  let same = NSMutableArray()
  for w in ["один", "two", "", "a string that does not fit into sixteen bytes"] { same.add(text(w)) }
  check(same.isEqual(words) != 0 && words.isEqual(same) != 0, "equal to an array of ours")
  let numbers = objc(Array(0..<10000))
  check(numbers.count() == 10000 && (numbers.object(at: 9999) as? NSNumber)?.integerValue() == 9999, "ten thousand numbers")
  let all = NSMutableArray()
  all.addObjects(fromArray: numbers)
  check(all.count() == 10000 && walk(numbers).count == 10000 && walk(all).count == 10000, "all of them taken and walked")
  let none = objc([String]())
  check(none.count() == 0 && none.firstObject() == nil && none.isEqual(NSMutableArray()) != 0 && walk(none).isEmpty, "an empty array")
  let sorted = objc(["b", "c", "a"]).sortedArray(using: sel_registerName("compare:"))
  check(text((sorted as? NSArray)?.componentsJoined(by: "")) == "abc", "sorted")
}
part("nested") {
  let swift = objc([["a", "b"], ["c"], []])
  let ours = NSMutableArray()
  for row in [["a", "b"], ["c"], []] {
    let list = NSMutableArray()
    for w in row { list.add(text(w)) }
    ours.add(list)
  }
  check(swift.isEqual(ours) != 0 && ours.isEqual(swift) != 0, "arrays within an array, equal both ways")
  let table = objc(["words": ["a", "b"], "none": []])
  let mine = NSMutableDictionary()
  mine.addEntries(fromDictionary: table)
  check(mine.isEqual(table) != 0 && table.isEqual(mine) != 0, "arrays within a dictionary")
  check(((mine.object(forKey: "words") as? NSArray)?.object(at: 1)).map { text($0) } == "b", "read out of ours")
}
part("strings") {
  for (what, s) in texts {
    let object = s._bridgeToObjectiveCImpl()
    let string = unsafeBitCast(object, to: NSString.self)
    let units = Array(s.utf16)
    check(string.length() == units.count, "\(what): -length")
    check(units.isEmpty || string.character(at: units.count - 1) == units.last, "\(what): -characterAtIndex:")
    check(object is NSString && string.isEqual(to: text(s)) != 0 && text(s).isEqual(to: string) != 0, "\(what): isEqualToString: both ways")
    check(string.isEqual(text(s)) != 0 && text(s).isEqual(string) != 0 && string.hash() == text(s).hash(), "\(what): isEqual: and hash both ways")
    check(String(cString: string.utf8String()!) == s, "\(what): -UTF8String")
    check(text(text("<").appending(string)) == "<" + s && text(string.appending(">")) == s + ">", "\(what): appended to ours, ours to it")
    check(text(string.copy()) == s && text(string.mutableCopy()) == s, "\(what): copies")
    let more = string.mutableCopy() as! NSMutableString
    more.append(string)
    more.append(text("!"))
    check(text(more) == s + s + "!", "\(what): a copy changed")
    check(text(string.description()) == s, "\(what): -description")
    let map = NSMutableDictionary()
    map.setObject(number(5), forKey: string)
    check((map.object(forKey: text(s)) as? NSNumber)?.integerValue() == 5, "\(what): as a key")
    map.setObject(string, forKey: text("value"))
    check(text(map.object(forKey: "value")) == s, "\(what): as a value")
  }
  let s = unsafeBitCast("Hello, World"._bridgeToObjectiveCImpl(), to: NSString.self)
  check(text(s.uppercaseString()) == "HELLO, WORLD" && s.hasPrefix("Hello") != 0 && s.hasSuffix("World") != 0, "-uppercaseString, -hasPrefix:, -hasSuffix:")
  check((s.componentsSeparated(by: ", ") as? NSArray)?.count() == 2, "-componentsSeparatedByString:")
}
part("dictionaries") {
  let numbers: [Model: NSNumber] = [Model(1): number(10), Model(2): number(20), Model(8): number(80), Model(15): number(150)]
  let dictionary = objc(numbers)
  check(dictionary.count() == 4 && (dictionary.object(forKey: Model(2)) as? NSNumber)?.integerValue() == 20, "a Swift dictionary")
  let all = NSMutableDictionary()
  all.addEntries(fromDictionary: dictionary)
  check(all.count() == 4 && (all.object(forKey: Model(8)) as? NSNumber)?.integerValue() == 80, "NSMutableDictionary takes its entries")
  check(all.isEqual(dictionary) != 0 && dictionary.isEqual(all) != 0 && all.hash() == dictionary.hash(), "isEqual: and hash both ways")
  all.removeObject(forKey: Model(1))  // Model 8 and 15 have the same hash
  check(all.count() == 3 && all.object(forKey: Model(1)) == nil && (all.object(forKey: Model(8)) as? NSNumber)?.integerValue() == 80
        && (all.object(forKey: Model(15)) as? NSNumber)?.integerValue() == 150, "a key removed, those with its hash kept")
  all.setObject(number(81), forKey: Model(8))
  check(all.count() == 3 && (all.object(forKey: Model(8)) as? NSNumber)?.integerValue() == 81, "a key put again")
  check((dictionary.allKeys() as? NSArray)?.count() == 4 && (dictionary.allValues() as? NSArray)?.count() == 4, "-allKeys, -allValues")
  check(walk(dictionary).count == 4 && walk(all).count == 3 && drain(dictionary.keyEnumerator()).count == 4, "walked")
  let named = objc(["один": 1, "two": 2, "": 3])
  check((named.object(forKey: text("один")) as? NSNumber)?.integerValue() == 1 && (named.object(forKey: text("")) as? NSNumber)?.integerValue() == 3, "keys and values that are made when asked for")
  let ours = NSMutableDictionary()
  for (k, v) in [("один", 1), ("two", 2), ("", 3)] { ours.setObject(number(v), forKey: text(k)) }
  check(ours.isEqual(named) != 0 && named.isEqual(ours) != 0, "equal to a dictionary of ours")
  let byNumber = objc([7: "seven", 8: "eight"])
  check(text(byNumber.object(forKey: number(7))) == "seven" && NSDictionary(dictionary: byNumber).count() == 2, "keys that are numbers")
  let copy = named.mutableCopy() as! NSMutableDictionary
  copy.setObject(number(4), forKey: text("four"))
  check(copy.count() == 4 && named.count() == 3, "a changed copy")
  check(text(objc(["k": "v"]).description()) == "{\n    k = v;\n}", "-description: \(text(objc(["k": "v"]).description()))")
  check(objc([String: Int]()).count() == 0 && walk(objc([String: Int]())).isEmpty, "an empty dictionary")
}
part("sets") {
  let swift: Set<Model> = [Model(1), Model(2), Model(8)]
  let set = objc(swift)
  check(set.count() == 3 && set.contains(Model(8)) != 0 && set.contains(Model(15)) == 0, "a Swift set")
  let ours = NSMutableSet()
  for i in [1, 2, 8] { ours.add(Model(i)) }
  check(ours.isEqual(set) != 0 && set.isEqual(ours) != 0 && set.hash() == ours.hash(), "isEqual: and hash both ways")
  ours.union(objc(Set([Model(8), Model(15)])))
  check(ours.count() == 4, "-unionSet:")
  ours.remove(Model(1))
  check(ours.count() == 3 && ours.contains(Model(8)) != 0 && ours.contains(Model(15)) != 0 && ours.contains(Model(1)) == 0, "one removed, those with its hash kept")
  ours.minus(set)
  check(ours.count() == 1 && ours.contains(Model(15)) != 0, "-minusSet:")
  check((set.allObjects() as? NSArray)?.count() == 3 && walk(set).count == 3 && walk(ours).count == 1, "-allObjects, walked")
  let words = objc(Set(["a", "б", ""]))
  check(words.contains(text("б")) != 0 && NSSet(array: objc(["", "б", "a", "a"])).isEqual(words) != 0, "a set of Swift strings, +setWithArray:")
}
part("numbers") {
  let list = objc([1, 2, 3])
  check(list.isEqual(objc([1, 2, 3])) != 0 && list.isEqual(objc([1, 2, 4])) == 0, "arrays of numbers compared")
}
// The same objects given to CoreFoundation's functions.
@_silgen_name("CFArrayGetCount") func CFArrayGetCount(_ a: AnyObject) -> Int
@_silgen_name("CFArrayGetValueAtIndex") func CFArrayGetValueAtIndex(_ a: AnyObject, _ i: Int) -> UnsafeRawPointer?
@_silgen_name("CFDictionaryGetCount") func CFDictionaryGetCount(_ d: AnyObject) -> Int
@_silgen_name("CFDictionaryGetValue") func CFDictionaryGetValue(_ d: AnyObject, _ k: AnyObject) -> UnsafeRawPointer?
@_silgen_name("CFStringGetLength") func CFStringGetLength(_ s: AnyObject) -> Int
@_silgen_name("CFStringGetCString") func CFStringGetCString(_ s: AnyObject, _ out: UnsafeMutablePointer<CChar>, _ room: Int, _ encoding: UInt32) -> UInt8
@_silgen_name("CFEqual") func CFEqual(_ a: AnyObject, _ b: AnyObject) -> UInt8
part("cf") {
  let words = objc(["один", "two"])
  let second = CFArrayGetValueAtIndex(words, 1).map { Unmanaged<NSString>.fromOpaque($0).takeUnretainedValue() }
  check(CFArrayGetCount(words) == 2 && text(second) == "two", "CFArray functions on a Swift array")
  let map = objc([Model(1): number(5)])
  let five = CFDictionaryGetValue(map, Model(1)).map { Unmanaged<NSNumber>.fromOpaque($0).takeUnretainedValue() }
  check(CFDictionaryGetCount(map) == 1 && five?.integerValue() == 5, "CFDictionary functions on a Swift dictionary")
  let s = "Привіт, світе"
  let string = s._bridgeToObjectiveCImpl()
  var room = [CChar](repeating: 0, count: 64)
  check(CFStringGetLength(string) == s.utf16.count && CFStringGetCString(string, &room, 64, 0x08000100) != 0 && String(cString: room) == s, "CFString functions on a Swift string")
  check(CFEqual(string, text(s)) != 0 && CFEqual(text(s), string) != 0 && CFEqual(words, objc(["один", "two"])) != 0, "CFEqual")
}
enum Trouble: Error { case plain, other }
part("errors") {
  let error = unsafeBitCast(_bridgeErrorToNSError(Trouble.other), to: NSError.self)
  check((error as AnyObject) is NSError && error.code() == 1 && text(error.domain()).hasSuffix("Trouble"), "a Swift error: \(text(error.domain())) \(error.code())")
  check(error.localizedDescription() is NSString, "it is described: \(text(error.localizedDescription()))")
}
// Copies made on the way in must go with the call, and what is held must be given back.
part("lifetimes") {
  let before = Model.alive
  pool {
    let list = NSMutableArray()
    for _ in 0..<50 {
      let swift = objc([Model(1), Model(2)])
      list.addObjects(fromArray: swift)
      _ = swift.lastObject()
      _ = swift.adding(Model(3))
      _ = walk(swift)
      let map = objc([Model(1): Model(2)])
      let all = NSMutableDictionary()
      all.addEntries(fromDictionary: map)
      _ = map.allKeys()
      _ = map.mutableCopy()
      let set = NSMutableSet()
      set.union(objc(Set([Model(1), Model(2)])))
    }
  }
  check(Model.alive == before, "all objects gone: \(Model.alive - before) left")
}

// Classes of the program's own below Foundation's, with a storage of their own
final class Squares: NSArray {
  var n = 0
  override func count() -> Int { n }
  override func object(at i: Int) -> Any { number(i * i) }
}
final class Repeated: NSString {
  var unit: UInt16 = 0, n = 0
  override func length() -> Int { n }
  override func character(at i: Int) -> UInt16 { unit }
}
final class Growing: NSMutableArray {
  var items: [Any] = []
  override func count() -> Int { items.count }
  override func object(at i: Int) -> Any { items[i] }
  override func add(_ o: Any) { items.append(o) }
  override func insert(_ o: Any, at i: Int) { items.insert(o, at: i) }
  override func removeObject(at i: Int) { items.remove(at: i) }
}
final class Lookup: NSDictionary {
  override func count() -> Int { 2 }
  override func object(forKey k: Any) -> Any? { ["x", "y"].contains(text(k)) ? number(text(k) == "x" ? 1 : 2) : nil }
  override func keyEnumerator() -> NSEnumerator { objc(["x", "y"]).objectEnumerator() }
}
final class Zeros: NSData {
  let memory = UnsafeMutablePointer<UInt8>.allocate(capacity: 4)
  override func length() -> Int { 4 }
  override func bytes() -> UnsafeRawPointer? { memory.initialize(repeating: 7, count: 4); return UnsafeRawPointer(memory) }
}
part("own") {
  let squares = Squares()
  squares.n = 5
  let list = NSMutableArray()
  list.addObjects(fromArray: squares)
  check(list.count() == 5 && (list.object(at: 4) as? NSNumber)?.integerValue() == 16, "a program's own NSArray, taken over")
  check((squares.lastObject() as? NSNumber)?.integerValue() == 16 && walk(squares).count == 5 && squares.isEqual(toArray: list) != 0, "its inherited methods")
  let line = Repeated()
  line.unit = 0x44f; line.n = 3
  check(text(line) == "яяя" && text(text("<").appending(line)) == "<яяя" && line.isEqual(to: text("яяя")) != 0, "a program's own NSString: \(text(line))")
  let growing = Growing()
  growing.add(text("c"))
  growing.add(text("a"))
  growing.addObjects(fromArray: objc(["b"]))
  check(growing.items.count == 3 && text(growing.componentsJoined(by: "")) == "cab", "a program's own NSMutableArray gets what is added")
  growing.sort(using: sel_registerName("compare:"))
  check(growing.items.map { text($0) } == ["a", "b", "c"], "and is sorted in place")
  growing.removeLastObject()
  growing.replaceObject(at: 0, with: text("z"))
  check(growing.items.map { text($0) } == ["z", "b"], "a change it has no method for")
  growing.removeAllObjects()
  check(growing.items.isEmpty, "and emptied")
  let lookup = Lookup()
  let all = NSMutableDictionary()
  all.addEntries(fromDictionary: lookup)
  check(all.count() == 2 && (all.object(forKey: "y") as? NSNumber)?.integerValue() == 2 && (lookup.allKeys() as? NSArray)?.count() == 2, "a program's own NSDictionary")
  let data = NSMutableData()
  data.append(Zeros())
  check(data.length() == 4 && data.isEqual(Zeros()) != 0, "a program's own NSData")
}

// Objective-C's as Swift sees them
part("array") {
  let list = NSMutableArray()
  for i in 0..<20 { list.add(Model(i)) }
  let swift = [AnyObject](_immutableCocoaArray: list)
  check(swift.count == 20 && (swift[19] as? Model)?.id == 19, "an NSArray as an Array")
  check(swift.compactMap { ($0 as? Model)?.id }.reduce(0, +) == 190, "walked through")
  let words = NSMutableArray()
  for w in ["один", "two", ""] { words.add(text(w)) }
  check(((words as Any) as? [String]) == ["один", "two", ""], "cast to [String]")
}
part("string") {
  for (_, s) in texts {
    let swift = swiftString(text(s))
    check(swift == s && swift.hashValue == s.hashValue && swift.count == s.count, "an NSString as a String: \(s.count) characters")
    check(Array(swift.utf8) == Array(s.utf8) && Array(swift.utf16) == Array(s.utf16) && swift + "!" == s + "!", "its UTF-8 and UTF-16")
  }
  let changing = NSMutableString()
  changing.append(text("before"))
  let swift = swiftString(changing)
  changing.append(text(" and after"))
  check(swift == "before", "an NSMutableString is copied")
}
part("dictionary") {
  let map = NSMutableDictionary()
  for i in 0..<30 { map.setObject(number(i * i), forKey: Model(i)) }
  let dictionary = [Model: NSNumber](_immutableCocoaDictionary: map)
  check(dictionary.count == 30 && dictionary[Model(7)]?.integerValue() == 49, "an NSDictionary as a Dictionary")
  check(dictionary.values.map { $0.integerValue() }.reduce(0, +) == 8555, "walked through")
  let named = NSMutableDictionary()
  for (k, v) in [("один", 1), ("two", 2), ("", 3)] { named.setObject(number(v), forKey: text(k)) }
  let swift = [NSString: NSNumber](_immutableCocoaDictionary: named)
  check(swift[text("один")]?.integerValue() == 1 && swift[text("")]?.integerValue() == 3 && swift.keys.map { text($0).count }.reduce(0, +) == 7, "with strings for keys")
}
part("set") {
  let ours = NSMutableSet()
  for w in ["a", "б", ""] { ours.add(text(w)) }
  check(Swift.Set(Set<NSString>(_immutableCocoaSet: ours).map { text($0) }) == ["a", "б", ""], "an NSSet of strings as a Set")
  let models = NSMutableSet()
  for i in 0..<30 { models.add(Model(i)) }
  let swift = Set<Model>(_immutableCocoaSet: models)
  check(swift.count == 30 && swift.contains(Model(29)) && !swift.contains(Model(30)) && swift.map { $0.id }.reduce(0, +) == 435, "as a Set, walked through")
}

print(failed == 0 ? "all passed" : "\(failed) FAILED")
