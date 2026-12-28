// A library built for library evolution: whoever uses it learns the size of its types when the program runs, and a class
// below one of its classes is finished then (resilience.swift).
open class Shape {
  public private(set) var name: String
  private var secret: (Int, Int, Int) = (1, 2, 3)
  public init(name: String) { self.name = name }
  open var corners: Int { 0 }
  open func describe() -> String { "\(name) with \(corners) corners, \(secret.2)" }
  open class func kind() -> String { "shape" }
}
public struct Inset {
  public var top: Double, left: Double
  var hidden: [Int] = [1, 2, 3]
  public init(top: Double, left: Double) { self.top = top; self.left = left }
  public var total: Double { top + left + Double(hidden.count) }
}
public enum Fill { case none, plain(Inset), named(String) }
open class Holder<Content> {
  public var content: Content
  public var inset: Inset
  public init(_ content: Content, inset: Inset) { self.content = content; self.inset = inset }
  open func show() -> String { "\(content) in \(inset.total)" }
}
public protocol Drawable { func draw() -> String }
extension Drawable { public func drawTwice() -> String { draw() + draw() } }

// Seen by ObjC
@objc(SKTarget) public protocol Target { @objc func act(_ n: Int) -> Int; @objc optional func later() -> Int }
@objc(SKBase) open class Base: AnyBase {
  public var count = 5
  @objc open dynamic func act(_ n: Int) -> Int { count += n; return count }
  @objc open class func make() -> Int { 11 }
}
open class AnyBase { public init() {} }
