// in wasm: the modules called from spawned isolates (in fut-mt.wasm, on other threads, each loading them itself), and a
// module declared main, which Node runs where it is called
extern util fn info(any): any
extern util fn mapWith(any, fn): any
extern util fn later(any): any
extern util fn counter(): any
extern util fn bump(any): num
extern page fn where(): str
extern m fn add(int, int): int
fn work(k) {
  var c = counter()
  bump(c)
  return [info({"n": k})["n"], mapWith([k], fn(x) { return x + 1 }), later(k), bump(c), where(), add(k, 1)]
}
fn main() {
  var ts = []
  for k in 0..4 { ts.push(spawn work(k)) }
  for t in ts { print(t.join()) }
}
