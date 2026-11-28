enum Shape { Circle(r: num), Square(s: num) }
class Item {
  var name: str
  var n = 0
  fn init(name: str) { self.name = name }
}
var junk = []
for k in 0..3000 { junk.push("x{k}" + "{k * k}") junk.push([k, k + 1]) junk.push({a: k}) }
fn boom() { throw "boom" }
var t = spawn boom()
try { t.join() } catch e { }
fn area(s: Shape): num { match s { Circle(r) { return r * r * 3 } Square(s) { return s * s } } }
fn describe(s: Shape): str { match s { Circle(r) { return "a circle of {r}" } Square(x) { return "square {x}" } } }
class Box {
  var items: list<Item> = []
  fn add(i: Item) { self.items.push(i) }
  fn names(): str { var out = [] for i in self.items { out.push(i.name) } return out.join(", ") }
}
var box = Box()
fn twice(f) { return fn(x) { return f(f(x)) } }
fn adder(n: num) { return fn(x) { return x + n } }
fn go(): str { box.add(Item("fresh")) return describe(Shape.Circle(2)) + box.names() + "{adder(3)(4)}" + "another constant string of some length" }
fn last(): str { return "third revision {twice(adder(1))(1)}" }
