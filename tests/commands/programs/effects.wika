effect Log { fn log(m: str) }
class Hero {
  var hp: num = 10
  fn hit(n: num) { self.hp -= n }
  fn shout() { print("ow") }
}
class Boss : Hero {
  override fn shout() { print("ROAR") Log.log("roared") }
}
fn add(a, b) { return a + b }
fn says(h) { h.shout() }
fn tick(h: Hero) { h.shout() h.hit(1) }
fn apply(xs, f) { for x in xs { f(x) } }
fn shows() { apply([1], fn(x) { print(x) }) }
fn passOn(g) { apply([1], g) }
fn stored(m) { m.cb() }
fn later() { fn helper() { return clock() } return helper() }
fn quiet() ! { }
fn roll() { quiet() return random() }
fn captured() { handle { print("x") } with print(t) { } }
fn sends(c) { c.send(1) }
fn spawner() { return spawn add(1, 2) }
