import "./js.fut"

var nan = 0 / 0
var inf = 1 / 0

test "operators" {
  expect [truthy(0), truthy(nan), truthy(""), truthy(nil), truthy(false)] == [false, false, false, false, false]
  expect [truthy(1), truthy("0"), truthy([]), truthy({}), truthy(-1)] == [true, true, true, true, true]
  expect [rem(-7, 3), rem(7, -3), rem(-1, inf), rem(5.5, 2), rem(-5.5, 2)] == [-1, 1, -1, 1.5, -1.5]
  expect isNaN(rem(5, 0)) && isNaN(rem(inf, 2))
  expect [bor(2 ** 40, 0), bor(4294967295, 0), ushr(-1, 0), shl(1, 31), shr(-8, 1), ushr(-8, 28)] == [0, -1, 4294967295, -2147483648, -4, 15]
  expect [band(5, -2), bnot(5), bor(2.7, 0), bor(-2.7, 0), bor(1e21, 0), bor(2 ** 32 + 5, 0), bxor(5, 3)] == [4, -6, 2, -2, -559939584, 5, 6]
  expect [toInt32(nan), toInt32(-inf), toUint32(-1), shl(5, 33)] == [0, 0, 4294967295, 10]
  expect [add(1, "2"), add([1, 2], 3), add(true, 1), add(1, 2), add("a", "b")] == ["12", "1,23", 2, 3, "ab"]
}

test "types and text" {
  expect [typeof(nil), typeof(true), typeof(1), typeof("s"), typeof(print), typeof(Map), typeof([]), typeof(Map())] == ["undefined", "boolean", "number", "string", "function", "function", "object", "object"]
  expect [length("abc"), length([1, 2]), length({length: 7})] == [3, 2, 7]
  expect [string(1e21), string(1.5e300), string(-0), string(nan), string(1e-7), string([1, [2, nil], "a"]), string(-inf)] == ["1e+21", "1.5e+300", "0", "NaN", "1e-7", "1,2,,a", "-Infinity"]
  expect [string(nil), string(true), string({}), string(Error("x")), string(TypeError())] == ["undefined", "true", "[object Object]", "Error: x", "TypeError"]
  expect [toNumber(" 12 "), toNumber(""), toNumber("0x10"), toNumber([5]), toNumber([]), toNumber(true), toNumber("-Infinity")] == [12, 0, 16, 5, 0, 1, -inf]
  expect isNaN(toNumber("12px")) && isNaN(toNumber(nil)) && isNaN(toNumber({}))
}

test "errors" {
  var e = TypeError("bad", {cause: 3})
  expect isa(e, Error) && isa(e, TypeError) && !isa(Error(), TypeError)
  expect [e.name, e.message, e.cause, e.toString()] == ["TypeError", "bad", 3, "TypeError: bad"]
  var got = nil
  try { throw thrown("plain") } catch x { got = caught(x) }
  expect got == "plain"
  try { throw thrown(RangeError("r")) } catch x { got = caught(x) }
  expect isa(got, RangeError) && got.message == "r"
  try { var m = nil m.x } catch x { got = caught(x) }
  expect isa(got, TypeError) && got.message == "nil has no field 'x'"
  try { throw "fut error" } catch x { got = caught(x) }
  expect isa(got, Error) && !isa(got, TypeError) && got.message == "fut error"
  try { throw thrown(42) } catch x { got = caught(x) }
  expect got == 42
}

test "arrays" {
  expect [slice([1, 2, 3, 4], -2), slice("abcdef", 1, -1), at([1, 2, 3], -1), at([1], 5), indexOf("abc", "c", 1), lastIndexOf([1, 2, 1], 1), lastIndexOf("abcabc", "bc")] == [[3, 4], "bcde", 3, nil, 2, 2, 4]
  expect includes([nan], nan) && indexOf([nan], nan) == -1 && includes("abc", "bc") && !includes([1, 2], 1, 1)
  var a = [1, 2, 3, 4, 5]
  expect splice(a, 1, 2, "x", "y", "z") == [2, 3] && a == [1, "x", "y", "z", 4, 5]
  a = [1, 2, 3]
  expect splice(a, -1) == [3] && a == [1, 2]
  expect splice(a, 0, 0, 9) == [] && a == [9, 1, 2]
  expect concat([1, 2], 3, [4, [5]]) == [1, 2, 3, 4, [5]] && concat("a", 1, nil) == "a1undefined"
  expect sort([10, 9, 1, 100, nil, 2]) == [1, 10, 100, 2, 9, nil]
  expect sort([3, 1, 2], fn(x, y) { return y - x }) == [3, 2, 1]
  expect sort([[1, "b"], [0, "a"], [1, "a"]], fn(p, q) { return p[0] - q[0] }) == [[0, "a"], [1, "b"], [1, "a"]]
  var big = []
  for i in 0..100 { big.push((i * 37) % 101) }
  var s = sort(big.slice(0, 100), fn(x, y) { return x - y })
  var ok = true
  for i in 1..100 { if s[i - 1] > s[i] { ok = false } }
  expect ok && len(s) == 100
  expect [flat([1, [2, [3, [4]]]]), flat([1, [2, [3, [4]]]], 2), flatMap([1, 2], fn(x) { return [x, x * 2] })] == [[1, 2, [3, [4]]], [1, 2, 3, [4]], [1, 2, 2, 4]]
  expect reduce([1, 2, 3], fn(s, x) { return s + x }) == 6 && reduceRight([[1], [2]], fn(s, x) { return concat(s, x) }, []) == [2, 1]
  expect reduce([], fn(s, x) { return s }, nil) == nil
  expect throws { reduce([], fn(s, x) { return s }) }
  expect map([1, 2], fn(x) { return x * 10 }) == [10, 20] && map(["a", "b"], fn(x, i) { return x + str(i) }) == ["a0", "b1"]
  expect filter([0, 1, "", "a", nil], fn(x) { return x }) == [1, "a"]
  expect [find([1, 2, 3], fn(x) { return x > 1 }), findIndex([1, 2], fn(x) { return x > 5 }), findLast([1, 2, 3], fn(x) { return x < 3 }), findLastIndex([1, 2, 3], fn(x) { return x < 3 })] == [2, -1, 2, 1]
  expect some([1, 2], fn(x) { return x == 2 }) && every([1, 2], fn(x) { return x > 0 }) && !every([1, 0], fn(x) { return x })
  var seen = []
  forEach(["a", "b"], fn(x, i, l) { seen.push([x, i, len(l)]) })
  expect seen == [["a", 0, 2], ["b", 1, 2]]
  var l = [1, 2]
  expect push(l, 3, 4) == 4 && pop(l) == 4 && pop([]) == nil && shift(l) == 1 && l == [2, 3] && unshift(l, 0, 1) == 4 && l == [0, 1, 2, 3]
  expect shift([]) == nil && reverse([1, 2, 3]) == [3, 2, 1] && fill([1, 2, 3], 0, 1) == [1, 0, 0] && join([1, nil, "x"]) == "1,,x" && join([1, 2], "-") == "1-2"
  expect from("aé") == ["a", "é"] && from({length: 2}) == [nil, nil] && from([1, 2], fn(x, i) { return x + i }) == [1, 3]
  expect from(Set([1, 1, 2])) == [1, 2] && from(Map([["k", 1]])) == [["k", 1]] && isArray([]) && !isArray("a")
  expect entries(["a"]) == [[0, "a"]] && entries({k: 1}) == [["k", 1]]
}

test "strings" {
  expect [substring("abc", 2, 0), substring("abc", -1, nan), substr("abcdef", -3, 2), padStart("5", 3, "ab"), padEnd("x", 6, "123"), trim(" \t a b \n")] == ["ab", "", "de", "ab5", "x12312", "a b"]
  expect split("a,b,,c", ",", 2) == ["a", "b"] && split("abc", "") == ["a", "b", "c"] && split("abc") == ["abc"]
  expect [replace("aXbX", "X", "[$&$$]"), replaceAll("aXbX", "X", fn(m, i) { return i }), replaceAll("abc", "", "-"), replace("x-y", "-", "$`$'")] == ["a[X$]bX", "a1b3", "-a-b-c-", "xxyy"]
  expect [charAt("abc", 1), charAt("abc", 9), charCodeAt("abc", 1), codePointAt("é", 0), codePointAt("abc", 1), fromCharCode(104, 105), fromCharCode(233)] == ["b", "", 98, 233, 98, "hi", "é"]
  expect isNaN(charCodeAt("abc", 5)) && codePointAt("a", 3) == nil
  expect startsWith("abc", "bc", 1) && !startsWith("abc", "bc") && endsWith("abc", "ab", 2) && !endsWith("abc", "ab")
  expect [toUpperCase("aB1"), toLowerCase("aB1"), repeat("ab", 2), localeCompare("a", "b"), trimStart("  x "), trimEnd(" x  ")] == ["AB1", "ab1", "abab", -1, "x ", " x"]
  expect throws { repeat("a", -1) }
}

test "objects and numbers" {
  var m = {a: 1}
  expect assign(m, {b: 2}, nil, {a: 3}) == {a: 3, b: 2} && keys(m) == ["a", "b"] && values(m) == [3, 2] && keys([7, 8]) == ["0", "1"]
  expect fromEntries([["x", 1], ["y", 2]]) == {x: 1, y: 2} && hasOwn(m, "a") && !hasOwn(m, "z")
  expect [isInteger(5), isInteger(5.5), isInteger("5"), isInteger(inf), isSafeInteger(2 ** 53), isFinite(1), isFinite(inf), isFinite("1"), isNaN(nan), isNaN("x")] == [true, false, false, false, false, true, false, false, true, false]
  expect [parseFloat("  3.14abc"), parseFloat(".5"), parseFloat("-.5e2x"), parseFloat("5."), parseFloat("-Infinityx"), parseFloat("1e"), parseFloat("1.5e3"), parseFloat("+2E-1")] == [3.14, 0.5, -50, 5, -inf, 1, 1500, 0.2]
  expect isNaN(parseFloat("e5")) && isNaN(parseFloat("")) && isNaN(parseInt("")) && isNaN(parseInt("12", 1))
  expect [parseInt("  -0x1F"), parseInt("08"), parseInt("z", 36), parseInt("12px"), parseInt("101", 2), parseInt(15.99)] == [-31, 8, 35, 12, 5, 15]
  expect [toFixed(1.005, 2), toFixed(0.125, 2), toFixed(-1.5, 0), toFixed(2.5, 0), toFixed(1e20, 2), toFixed(-0.0001, 2), toFixed(9.995, 2), toFixed(123.456), toFixed(0, 3), toFixed(99.5, 0)] == ["1.00", "0.13", "-2", "3", "100000000000000000000.00", "-0.00", "9.99", "123", "0.000", "100"]
  expect [toFixed(1e21, 2), toFixed(nan, 1)] == ["1e+21", "NaN"]
  expect [toString(255, 16), toString(-255, 2), toString(0.5, 2), toString(3.75, 16), toString(1.5), toString(0, 7)] == ["ff", "-11111111", "0.1", "3.c", "1.5", "0"]
  expect [round(-2.5), round(2.5), round(0.49999999999999994), max(), min(1, -2), max(3, 7, 5)] == [-2, 3, 0, -inf, -2, 7]
  expect isNaN(max(1, nan)) && isNaN(min(nan))
}

test "JSON" {
  expect stringify({a: 1, b: [1, "x\n\"", nil, true, print], c: {}, d: nil, e: nan, f: [], g: print}) == "\{\"a\":1,\"b\":[1,\"x\\n\\\"\",null,true,null],\"c\":\{},\"d\":null,\"e\":null,\"f\":[]}"
  expect stringify({a: [1, {b: 2}], c: {}}, nil, 2) == "\{\n  \"a\": [\n    1,\n    \{\n      \"b\": 2\n    }\n  ],\n  \"c\": \{}\n}"
  expect stringify(defined({a: nil, b: nil, c: 1}, ["a"])) == "\{\"b\":null,\"c\":1}"
  expect stringify({a: 1, b: 2, c: 3}, ["c", "a"]) == "\{\"c\":3,\"a\":1}"
  expect stringify({a: 1, b: "x"}, fn(k, v) { return typeOf(v) == "number" ? v * 10 : v }) == "\{\"a\":10,\"b\":\"x\"}"
  expect stringify(char(1)) == "\"\\u0001\"" && stringify(nil) == "null" && stringify(1e21) == "1e+21" && stringify([1], nil, "--") == "[\n--1\n]"
  expect throws { stringify(Map()) }
  expect parse("\{\"a\": [1, 2], \"b\": 3}", fn(k, v) { return typeOf(v) == "number" ? v + 1 : v }) == {a: [2, 3], b: 4}
  expect parse("[1, null]") == [1, nil]
  var err = nil
  try { parse("[1,") } catch e { err = e }
  expect isa(err, SyntaxError) && err.message == "parseJson(): not JSON, at byte 3"
}

test "Map and Set" {
  var m = Map([["a", 1], [1, "one"]])
  expect m.size == 2 && m.get("a") == 1 && m.get(1) == "one" && m.get("1") == nil && m.has(1) && !m.has("1")
  var k = [1]
  m.set(k, "list").set("a", 2)
  expect m.size == 3 && m.get(k) == "list" && m.get([1]) == nil && m.get("a") == 2
  expect m.delete("a") && !m.delete("a") && m.size == 2 && m.keys() == [1, k] && m.values() == ["one", "list"]
  var seen = []
  m.forEach(fn(v, key) { seen.push(v) })
  expect seen == ["one", "list"] && m.entries() == [[1, "one"], [k, "list"]]
  m.clear()
  expect m.size == 0 && m.keys() == []
  var s = Set([3, 1, 3])
  expect s.size == 2 && s.has(3) && s.values() == [3, 1] && s.add(1).add(2).size == 3 && s.delete(3) && s.entries() == [[1, 1], [2, 2]]
  var total = 0
  s.forEach(fn(v) { total += v })
  expect total == 0
  var o = Map([["a", 1], ["b", 2], ["c", 3]])
  o.delete("a")
  o.set("a", 4)
  expect o.keys() == ["b", "c", "a"]
  var big = Map()
  for i in 0..20 { big.set(i, i * i) }
  for i in 0..15 { big.delete(i) }
  expect big.size == 5 && big.keys() == [15, 16, 17, 18, 19] && big.get(17) == 289 && big.get(3) == nil
  var grow = Map([[0, 0]])
  grow.forEach(fn(v, k, mm) { if k < 3 { mm.set(k + 1, v + 1) } })
  expect grow.keys() == [0, 1, 2, 3]
}

test "promises, async and timers run in Node's order" {
  var log = []
  setTimeout(fn(a) { log.push("timeout " + a) }, 0, "x")
  queueMicrotask(fn() { log.push("micro") })
  promiseResolve(1).then(fn(v) { log.push("then {v}") return v + 1 }).then(fn(v) { log.push("then {v}") })
  var f = fn(x) { return async(fn() {
    log.push("start {x}")
    var v = await(Promise(fn(res) { setTimeout(res, 1, x * 2) }))
    if v > 10 { throw thrown(Error("big")) }
    return v
  }) }
  f(3).then(fn(v) { log.push("f {v}") })
  f(30).catch_(fn(e) { log.push("caught " + e.message) })
  promiseAll([f(1), 5]).then(fn(vs) { log.push("all {vs}") })
  var t = setInterval(fn() { log.push("tick") }, 1)
  setTimeout(fn() { clearInterval(t) }, 1)
  log.push("sync")
  runEvents()
  expect log == ["start 3", "start 30", "start 1", "sync", "micro", "then 1", "then 2", "timeout x", "f 6", "caught big",
    "all [2, 5]", "tick"]
  expect await(promiseResolve(7)) == 7
  var got = nil
  try { await(promiseReject("no")) } catch e { got = caught(e) }
  expect got == "no"
}
