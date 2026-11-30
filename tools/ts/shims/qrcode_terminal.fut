// qrcode-terminal for translated TypeScript: generate(text, opts?, done?). Not a QR code yet: it writes the text
// itself, framed, so whoever runs it can still copy or type it.

import "std/js"

pub fn generate(text: str, ...rest) {
  var done = nil
  for x in rest { if js.typeof(x) == "function" { done = x } }
  var out = "(no QR code in fut yet) " + text
  if done != nil { done(out) } else { print(out) }
}
pub fn setErrorLevel(level: str) {}
