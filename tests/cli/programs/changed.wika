var rate = 2
var unused = 1
class Shape {
  fn area() { return 0 }
  fn name() { return "shape" }
}
class Square : Shape {
  fn init(s) { self.s = s }
}
fn scale(x) { return x * rate }
fn add(a, b) { return a + b }
fn mul(a, b) { return a * b }
test "add" { expect add(1, 2) == 3 }
test "mul" { expect mul(2, 3) == 6 }
test "area" { expect Square(2).area() == 0 }
test "name" { expect Shape().name() == "shape" }
test "scale" { expect scale(3) == 6 }
test "clock" { expect clock() >= 0 }
