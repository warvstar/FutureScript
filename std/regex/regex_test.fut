import "./regex.fut"

// The texts of every match of pattern in s.
fn texts(pattern: str, s: str, flags?: str): list {
  var out = []
  for m in compile(pattern, flags).all(s) { out.push(m.text) }
  return out
}

test "match: position, groups, names" {
  var m = compile("(\\d+)-(?<word>\\w+)(x)?").match("at 12-ab!", 0)
  expect m.start == 3 && m.end == 8 && m.text == "12-ab"
  expect m.groups == ["12-ab", "12", "ab", nil] && m.named == {word: "ab"} && m.spans[1] == [3, 5]
  expect compile("a").match("banana", 2).start == 3 && compile("z").match("banana") == nil
  expect compile("b").matchAt("ab", 0) == nil && compile("b").matchAt("ab", 1).text == "b"
  expect compile("^\\w+$").test("hello") && !compile("^\\w+$").test("hel lo")
}

test "quantifiers: greedy, lazy, counted, empty loops" {
  expect texts("a\{2,3\}", "aaaaaaa") == ["aaa", "aaa"] && texts("a\{2,\}?", "aaaa") == ["aa", "aa"]
  expect compile("a*?b").match("aaab").text == "aaab" && texts("x*", "axxb") == ["", "xx", "", ""]
  expect compile("(a*)*b").match("aaab").groups == ["aaab", "aaa"] && compile("(a*)+").match("b").groups == ["", ""]
  expect compile("(z)((a+)?(b+)?(c))*").match("zaacbbbcac").groups == ["zaacbbbcac", "z", "ac", "a", nil, "c"]
  expect compile("a\{,2\}").test("a\{,2\}")   // not a quantifier: the text itself
}

test "classes, escapes, anchors, assertions" {
  expect texts("[^a-c]+", "abcdefabc") == ["def"] && texts("[\\w-]+@[\\w.]+", "to bob-x@ex.com now") == ["bob-x@ex.com"]
  expect texts("\\s+", " a \t b\n") == [" ", " \t ", "\n"] && texts("[\\]\\-]", "a]-b") == ["]", "-"]
  expect compile("\\x41\\u0042\\u\{43\}\\cJ").test("ABC\n") && texts("\\bfoo\\b", "foo foobar foo") == ["foo", "foo"]
  expect texts("^b", "a\nb\nb", "m") == ["b", "b"] && texts("^b", "a\nb") == [] && texts(".", "a\nb", "s") == ["a", "\n", "b"]
  expect texts(".", "aé😀") == ["a", "é", "😀"] && texts("é+", "CAFÉÉ!", "i") == ["ÉÉ"]
}

test "groups: alternation, backreferences, lookaround" {
  expect compile("(a|ab)(c|bcd)(d*)").match("abcd").groups == ["abcd", "a", "bcd", ""]
  expect texts("(\\w)\\1", "aabbcd") == ["aa", "bb"] && compile("(A)\\1", "i").test("Aa")
  expect texts("(?<q>['\"]).*?\\k<q>", "'a' \"b\" 'c\"") == ["'a'", "\"b\""]
  expect texts("(?<=\\$)\\d+", "cost $30 and $4") == ["30", "4"] && texts("(?<!\\$)\\b\\d+", "cost $30 and 4") == ["4"]
  expect compile("(?=(\\d\{3\})+$)").match("1234567").start == 1 && texts("(a)(?!b)", "ab ac a") == ["a", "a"]
  expect compile("(?:(a)|b)+").match("ab").groups == ["ab", nil]   // a group is cleared each iteration
}

test "replace, split, escape" {
  var r = compile("(\\d+)-(?<m>\\d+)")
  expect r.replace("1-2 and 3-4", "$2-$1") == "2-1 and 4-3" && r.replace("1-2 and 3-4", "[$&|$<m>|$$]", 1) == "[1-2|2|$] and 3-4"
  expect compile("o").replace("foo", "$`$'") == "ffofo" && compile("\\d").replace("a1b2", fn(m) { return "<{m.text}>" }) == "a<1>b<2>"
  expect compile("(-)").split("a-b-c") == ["a", "-", "b", "-", "c"] && compile(",").split("a,b,c", 2) == ["a", "b"]
  expect compile("").split("abc") == ["a", "b", "c"] && compile("x").split("") == [""] && compile("x*").split("") == []
  expect escape("a.b*c(d)") == "a\\.b\\*c\\(d\\)" && compile(escape("1+1=2?")).test("is 1+1=2?")
}

test "errors say what's wrong" {
  expect throws { compile("(a") } == "regex /(a/: a '(' that isn't closed"
  expect throws { compile("a)") } == "regex /a)/: unmatched ')'"
  expect throws { compile("*a") } == "regex /*a/: nothing to repeat"
  expect throws { compile("[z-a]") } == "regex /[z-a]/: range out of order in character class"
  expect throws { compile("a", "q") } == "regex /a/: unknown flag 'q'"
  expect throws { compile("\\k<x>(?<y>.)") } == "regex /\\k<x>(?<y>.)/: no group named 'x'"
  expect throws { compile("\\p\{L\}", "u") }
}
