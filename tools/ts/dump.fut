// Prints the syntax tree the parser makes of a .ts file, one node per line, for working on the translator.
//   fut tools/ts/dump.fut <file.ts>

import "./parser.fut" as ps
var tree = ps.parse(readFile(args()[0]), args()[0])
fn show(n, depth) {
  var pad = ""
  for i in 0..depth { pad += "  " }
  if typeOf(n) == "list" { for x in n { show(x, depth) } return }
  if typeOf(n) != "map" { print(pad + str(n)) return }
  var head = []
  var kids = []
  for k in n.keys() {
    if k == "line" || k == "end" || k == "comments" { continue }
    var v = n[k]
    if typeOf(v) == "map" || (typeOf(v) == "list" && len(v) > 0 && typeOf(v[0]) == "map") { kids.push(k) } else { head.push("{k}={v}") }
  }
  print("{pad}{n.k ?? ""} @{n.line} {head.join(" ")}")
  for k in kids { print("{pad}  .{k}:") show(n[k], depth + 2) }
}
show(tree.body, 0)
