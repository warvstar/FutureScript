var count = 0
fn step() { return 1 }
fn label() { return "a" }
fn main() {
  var last = ""
  while label() != "end" {
    if label() != last { last = label() print(last, count) }
    count += step()
    sleep(0.005)
  }
}
