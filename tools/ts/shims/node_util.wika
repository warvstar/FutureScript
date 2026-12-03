// node:util for translated TypeScript: parseArgs (Node's rules: --name value, --name=value, -x, a boolean takes no
// value, -- ends the options, strict by default), inspect, format, promisify.

import "std/js"

pub class ParseArgsError : js.TypeError {
  var code: str = ""
}
fn fail(code: str, msg: str) {
  var e = ParseArgsError(msg)
  e.code = code
  throw e
}

pub fn parseArgs(config?: any): map {
  var c = config ?? {}
  var args = c["args"] ?? js.process.argv.slice(2, len(js.process.argv))
  var options = c["options"] ?? {}
  var strict = c["strict"] ?? true
  var allowPositionals = c["allowPositionals"] ?? !strict
  var values = {}
  var positionals = []
  var shorts = {}
  for name in js.keys(options) { if options[name]["short"] != nil { shorts[options[name]["short"]] = name } }
  var put = fn(name, v) {
    var o = options[name]
    if o != nil && o["multiple"] == true {
      if !values.has(name) { values[name] = [] }
      values[name].push(v)
    } else { values[name] = v }
  }
  var i = 0
  while i < len(args) {
    var a = args[i]
    i += 1
    if a == "--" { for j in i..len(args) { positionals.push(args[j]) } break }
    if a.len() < 2 || a[0] != "-" {
      if strict && !allowPositionals { fail("ERR_PARSE_ARGS_UNEXPECTED_POSITIONAL", "Unexpected argument '" + a + "'. This command does not take positional arguments") }
      positionals.push(a)
      continue
    }
    var name = ""
    var inline = nil
    if a[1] == "-" {
      var body = a.slice(2, a.len())
      var eq = body.find("=")
      if eq >= 0 { name = body.slice(0, eq) inline = body.slice(eq + 1, body.len()) } else { name = body }
    } else {
      // -abc: each a short boolean, or -x value (-xvalue)
      var k = 1
      var done = false
      while k < a.len() && !done {
        var ch = a[k]
        var long = shorts[ch]
        if long == nil {
          if strict { fail("ERR_PARSE_ARGS_UNKNOWN_OPTION", "Unknown option '-" + ch + "'") }
          put(ch, true)
          k += 1
          continue
        }
        if options[long]["type"] == "string" {
          var v = k + 1 < a.len() ? a.slice(k + 1, a.len()) : nil
          if v == nil {
            if i >= len(args) { fail("ERR_PARSE_ARGS_INVALID_OPTION_VALUE", "Option '-" + ch + ", --" + long + " <value>' argument missing") }
            v = args[i]
            i += 1
          }
          put(long, v)
          done = true
        } else {
          put(long, true)
          k += 1
        }
      }
      continue
    }
    var o = options[name]
    if o == nil {
      if strict { fail("ERR_PARSE_ARGS_UNKNOWN_OPTION", "Unknown option '--" + name + "'" + (allowPositionals ? ". To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--" + name + "\"" : "")) }
      put(name, inline ?? true)
      continue
    }
    if o["type"] == "string" {
      var v = inline
      if v == nil {
        if i >= len(args) || (args[i].len() > 0 && args[i][0] == "-") {
          if strict { fail("ERR_PARSE_ARGS_INVALID_OPTION_VALUE", "Option '--" + name + " <value>' argument missing") }
          put(name, true)
          continue
        }
        v = args[i]
        i += 1
      }
      put(name, v)
    } else {
      if inline != nil && strict { fail("ERR_PARSE_ARGS_INVALID_OPTION_VALUE", "Option '--" + name + "' does not take an argument") }
      put(name, true)
    }
  }
  for name in js.keys(options) { if !values.has(name) && options[name]["default"] != nil { values[name] = options[name]["default"] } }
  return {values: values, positionals: positionals}
}

pub fn inspect(v: any, opts?: any): str { return js.inspect(v, 1) }

// util.format("%s is %d", a, b)
pub fn format(f: any, ...rest): str {
  if js.typeof(f) != "string" { var all = [f, ...rest] var parts = [] for x in all { parts.push(js.typeof(x) == "string" ? x : js.inspect(x, 1)) } return parts.join(" ") }
  var out = []
  var i = 0
  var k = 0
  while i < f.len() {
    if f[i] == "%" && i + 1 < f.len() {
      var c = f[i + 1]
      if c == "%" { out.push("%") i += 2 continue }
      if (c == "s" || c == "d" || c == "i" || c == "f" || c == "j" || c == "o" || c == "O") && k < len(rest) {
        var v = rest[k]
        k += 1
        out.push(c == "s" ? (js.typeof(v) == "string" ? v : js.inspect(v, 1)) : c == "d" || c == "f" ? js.numberText(js.toNumber(v)) : c == "i" ? js.numberText(js.trunc(js.toNumber(v))) : c == "j" ? js.stringify(v) : js.inspect(v, 1))
        i += 2
        continue
      }
    }
    out.push(f[i])
    i += 1
  }
  for j in k..len(rest) { out.push(" " + (js.typeof(rest[j]) == "string" ? rest[j] : js.inspect(rest[j], 1))) }
  return out.join("")
}
