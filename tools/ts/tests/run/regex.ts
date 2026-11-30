// Regular expressions: literals, new RegExp, exec/test with lastIndex, and the String methods that take them.

const date = /(?<y>\d{4})-(?<m>\d\d)-(?<d>\d\d)/;
const m = date.exec("due 2024-05-17, paid 2024-06-01");
if (m) {
  console.log(m[0], m.index, m.length, m.groups!.y, m[2]);
  const [, y, mo] = m;
  console.log(y, mo);
}
console.log(date.test("none"), /^\s*$/.test("   "), /a.c/s.test("a\nc"));

// exec in a loop with a global regex
const word = /\w+/g;
let found: string[] = [];
let w: RegExpExecArray | null;
while ((w = word.exec("one two  three")) !== null) {
  found.push(`${w[0]}@${w.index}`);
}
console.log(found.join(" "), word.lastIndex);

// String methods
const s = "The year 1999 and 2024; then 3000.";
console.log(s.match(/\d+/g), s.match(/(\d)(\d+)/)![2], s.search(/and/), s.match(/xyz/g) === null);
console.log(s.replace(/\d+/g, (n) => String(Number(n) + 1)));
console.log(s.replace(/(\d+) and (\d+)/, "$2 and $1"), s.replaceAll(/[aeiou]/g, ""));
console.log("a, b,c ,d".split(/\s*,\s*/), "2024-05-17".split(/-/, 2), "x1y2z".split(/(\d)/));
for (const mm of "k1=v1;k2=v2".matchAll(/(\w+)=(\w+)/g)) {
  console.log(mm[1], "->", mm[2], "at", mm.index);
}

// new RegExp from text, escaping, flags
function escape(t: string): string {
  return t.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
}
const term = "a.b";
const re = new RegExp("^" + escape(term) + "$", "i");
console.log(re.source, re.flags, re.test("A.B"), re.test("axb"), re instanceof RegExp);
const sticky = /\d/y;
console.log(sticky.test("1a"), sticky.lastIndex, sticky.test("1a"), sticky.lastIndex);

// a small tokenizer, the way real code uses regexes
function tokens(src: string): string[] {
  const out: string[] = [];
  const tok = /\s*(?:(\d+(?:\.\d+)?)|([A-Za-z_]\w*)|(\S))/y;
  let t: RegExpExecArray | null;
  while (tok.lastIndex < src.length && (t = tok.exec(src))) {
    out.push(t[1] !== undefined ? "num:" + t[1] : t[2] !== undefined ? "id:" + t[2] : "op:" + t[3]);
  }
  return out;
}
console.log(tokens("x1 = 3.5 * (y + 42)").join(" "));
try {
  new RegExp("(unclosed");
} catch (e) {
  console.log(e instanceof SyntaxError);
}
