// Each test starts from the state the top level left, whatever the tests before it changed. fut test runs most tests
// one after another in one process, each rolled back after it (see testBail in fut.h), and the rest, those that reach
// something a rollback can't undo, each in a process of its own. Both must look the same: these tests change
// everything they can, and the ones after them check it was all put back. (They run in order: each pair is a change,
// then a check.)
class Counter {
  var n = 0
  var tags = []
  fn bump() { self.n += 1 }
}

var total = 10
var names = ["a", "b"]
var ages = {ann: 30}
var counter = Counter()
var buf = f64s(4)
var made = []
fn makeAdder() {
  var k = 0
  return fn() { k += 1; return k }
}
var next = makeAdder()

test "a test changes globals, lists, maps, fields, buffers and a closure's variables" {
  total = 99
  names.push("c")
  names[0] = "z"
  ages["bob"] = 41
  ages["ann"] = 31
  counter.bump()
  counter.tags.push("hot")
  counter = Counter()
  buf[2] = 7
  expect next() == 1
  expect next() == 2
  made.push(Counter())
  made[0].bump()
}
test "the next one sees none of it" {
  expect total == 10
  expect names == ["a", "b"]
  expect ages == {ann: 30}
  expect counter.n == 0
  expect counter.tags == []
  expect buf[2] == 0
  expect next() == 1
  expect made == []
}

test "a test that changes things, then makes a channel (which runs it in a process of its own)" {
  total = 5
  names.push("x")
  var ch = channel(1)
  ch.send(total)
  expect ch.recv() == 5
  expect names.len() == 3
}
test "the next one still starts from the top level's state" {
  expect total == 10
  expect names == ["a", "b"]
}

test "a test that fails after changing things" {
  total = 1
  expect throws { names.push(1 / nil) }
}
test "an error doesn't leave its changes behind" {
  expect total == 10
  expect names.len() == 2
}

test "objects a test makes itself, many of them, changed after they're made" {
  var keep = []
  for i in 0..20000 {
    var c = Counter()
    c.bump()
    c.tags.push(i)
    keep.push(c)
  }
  names = keep.len() > 0 ? ["many"] : []
  expect keep[19999].tags == [19999]
}
test "and the state after them is still the top level's" {
  expect names == ["a", "b"]
  expect counter.n == 0
}
