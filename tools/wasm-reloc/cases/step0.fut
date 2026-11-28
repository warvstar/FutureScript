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
