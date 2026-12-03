extern fn hypot(num, num): num
extern fn clientTriple(num): num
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
class Bag { }
var bags = []
for k in 0..50 { var b = Bag() b.x = k b.y = "y{k}" if k % 2 == 0 { b.z = [k] } bags.push(b) }
type User = {name: str, age: num?}
fn greet(u: User): str { return "hi {u.name}" }
var g1 = greet({name: "ann", age: 3})
effect Log {
  fn log(msg: str)
  fn level(): num
}
fn work() ! Log {
  Log.log("start")
  if Log.level() > 1 { Log.log("detail") }
  return "done"
}
fn runWork() ! {
  var lines = []
  var r = nil
  handle { r = work() } with Log.log(m) { lines.push(m) } with Log.level() { return 2 }
  return lines.join(",")
}
var w = runWork()
shared var hits = 0
atomic { hits = hits + 1 }
class Acct {
  var bal = 0
  fn take(n: num): num
    requires n > 0
    ensures result == old(self.bal) - n
  { self.bal = self.bal - n return self.bal }
}
var a = Acct()
a.bal = 10
var left = a.take(3)
var m = {}
for k in 0..200 { m["k{k}"] = k }
fn setq(o) { o.qq = 1 }
for b in bags { setq(b) }
fn report(s) { print(s) return s }
var v0 = report("s0 {hypot(3, 4)} {clientTriple(5)} {area(Shape.Circle(1))} {g1} {w} {left} {len(bags)}")
var v1 = report("s1 {go()}")
var v2 = report("s2 {go()} {last}")
