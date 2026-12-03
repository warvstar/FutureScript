// qrcode-terminal 0.12.0 for translated TypeScript: generate(text, opts?, done?) draws text's QR code with std/qr, the
// same symbol and the same characters as the package (two spaces on an ANSI black or white background per module, or
// with {small: true} half blocks, two rows per line), and prints it, or passes it to done instead.

import "std/js"
import "std/qr"

var level = "L"

var black = "\u{1b}[40m  \u{1b}[0m"
var white = "\u{1b}[47m  \u{1b}[0m"

pub fn generate(text: str, ...rest) {
  var opts = nil
  var done = nil
  for x in rest {
    if js.typeof(x) == "function" { done = x } else if typeOf(x) == "map" { opts = x }
  }
  var m = qr.encodeLegacy(text, level)
  var out = opts != nil && js.truthy(opts.small) ? small(m) : large(m)
  if done != nil { done(out) } else { print(out) }
}

// The package's setErrorLevel: "L", "Q" or "H" changes the level; anything else, "M" too (0 to it, so falsy), doesn't.
pub fn setErrorLevel(level_: str) {
  if level_ == "L" || level_ == "Q" || level_ == "H" { level = level_ }
}

fn repeat(s: str, n: num): str {
  var parts = []
  for i in 0..n { parts.push(s) }
  return parts.join("")
}

fn large(m: list): str {
  var border = repeat(white, m.len() + 2)
  var lines = [border]
  for row in m {
    var cells = [white]
    for dark in row { cells.push(dark ? black : white) }
    cells.push(white)
    lines.push(cells.join(""))
  }
  lines.push(border)
  return lines.join("\n")
}

fn small(m: list): str {
  var n = m.len()
  var odd = n % 2 == 1
  var rows = m.slice(0, n)
  if odd { var blank = [] for i in 0..n { blank.push(false) } rows.push(blank) }
  var parts = [repeat("\u{2584}", n + 2), "\n"]
  var r = 0
  while r < n {
    parts.push("\u{2588}")
    for c in 0..n {
      var top = rows[r][c]
      var bottom = rows[r + 1][c]
      parts.push(!top && !bottom ? "\u{2588}" : (!top ? "\u{2580}" : (!bottom ? "\u{2584}" : " ")))
    }
    parts.push("\u{2588}\n")
    r += 2
  }
  if !odd { parts.push(repeat("\u{2580}", n + 2)) }
  return parts.join("")
}
