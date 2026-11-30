// The translator's own tests: what it emits for a construct, the [ts-...] errors it gives, and that a runtime error
// in translated code names the .ts line. tests/run/*.ts (diff.fut) check behavior against Node.

import "std/strings"
import "./parser.fut" as ps
import "./emit.fut" as em

// The fut text of one module made from src.
fn fut(src: str): str {
  var proj = em.Project()
  var tree = ps.parse(src, "t.ts")
  var m = em.index(proj, "t", tree)
  return em.emit(proj, m, "t.ts")
}
// The convert-mode fut text of one module made from src.
fn conv(src: str): str {
  var proj = em.Project()
  var tree = ps.parse(src, "t.ts")
  var m = em.index(proj, "t", tree)
  return em.emit(proj, m, "t.ts", true)
}
// The error translating src gives ("" if none).
fn err(src: str): str {
  try { fut(src) } catch e { return e }
  return ""
}
// Runs src translated; its output and error.
fn runTs(src: str): map {
  var d = "/tmp/fut-ts-test"
  writeFile(d + "/t.fut", fut(src))
  return run(d + "/t.fut")
}

test "lexer: numbers, strings, templates, comments, regex vs division" {
  var t = ps.parse("const a = 0x1F + 0b101 + 0o17 + 1_000 + .5 + 5. + 1e3;\nconst s = 'a\\'\\u\{1F600\}\\x41';\nconst t = `x$\{a\}y$\{`z$\{1\}`\}`; // c\nconst d = a / 2 / 1;", "t.ts")
  var init = t.body[0].decls[0].init
  expect t.body[1].decls[0].init.v == "a'" + char(0x1F600) + "A"
  expect t.body[2].decls[0].init.k == "Tpl" && t.body[2].decls[0].init.quasis == ["x", "y", ""]
  expect t.comments == [{line: 3, text: "// c", block: false}]
  expect t.body[3].decls[0].init.k == "Bin"
  expect init.k == "Bin" && init.b.v == 1000
}

test "parser: TS syntax is read and set aside" {
  var t = ps.parse("let x: Array<Map<string, number[]>> = [];\nfunction f<T extends object = \{\}>(a: T, b?: (x: T) => void): asserts a is T \{\}\ntype U = \{ [k: string]: number \} | [number, string?];\ninterface I extends J<K> \{ m(): void; readonly p?: string \}\nlet y = <number>z as unknown as I;\nabstract class C<T> implements I \{ abstract m(): void; private static readonly n = 1; declare d: number \}", "t.ts")
  expect len(t.body) == 6
  expect t.body[0].decls[0].type.k == "TRef" && t.body[0].decls[0].type.args[0].args[1].k == "TArr"
  expect t.body[1].params[1].optional && t.body[1].params[1].type.k == "TFn"
  expect t.body[4].decls[0].init.k == "As"
  expect t.body[5].members[0].k == "Abstract" && len(t.body[5].members) == 2
}

test "parser: >> in types and in expressions" {
  var t = ps.parse("let a: Array<Array<number>> = [];\nlet b = x >> 2, c = y >>> 1, d = z >= 3, e = q >>= 1;", "t.ts")
  var ds = t.body[1].decls
  expect [ds[0].init.op, ds[1].init.op, ds[2].init.op, ds[3].init.op] == [">>", ">>>", ">=", ">>="]
}

test "parser: arrows, generics calls and comparisons" {
  var t = ps.parse("const f = async (a: number, \{b, c = 1\}: P, ...r: X[]): Promise<void> => \{\};\nconst g = x => x * 2;\nconst h = a < b, i = f<string>(1), j = (a) < (b);", "t.ts")
  var f = t.body[0].decls[0].init
  expect f.k == "Fn" && f.arrow && f.async && len(f.params) == 3 && f.params[2].rest
  expect t.body[1].decls[0].init.body.expr
  expect t.body[2].decls[0].init.k == "Bin" && t.body[2].decls[1].init.k == "Call" && t.body[2].decls[2].init.k == "Bin"
}

test "parser: ASI and restricted productions" {
  var t = ps.parse("let a = 1\nlet b = a\n++b\nfunction f() \{ return\n  1 \}\nlet c = a\n(b)", "t.ts")
  expect t.body[2].e.k == "Update" && t.body[2].e.prefix
  expect t.body[3].body.body[0].e == nil
  expect t.body[4].decls[0].init.k == "Call"   // as JS: a line starting ( continues the one before
}

test "parser: errors say where" {
  expect throws { ps.parse("let x = ;", "t.ts") } == "t.ts:1: expected an expression, at ';' [ts-syntax]"
  expect throws { ps.parse("let s = 'open", "t.ts") } == "t.ts:1: a string that doesn't end [ts-syntax]"
  expect throws { ps.parse("@dec class A \{\}", "t.ts") } == "t.ts:1: decorators aren't supported, at '@' [ts-syntax]"
}

test "emit: line for line" {
  var out = fut("// one\nconst a = 1;\n\nfunction f(x: number): number \{\n  return x + a;\n\}\nconsole.log(f(2));\n").split("\n")
  expect out[1] == "var a = 1" && out[3] == "fn f(x) \{" && out[4] == "return x + a" && out[6] == "js.log(f(2))"
}

test "emit: operators by type" {
  var s = fut("let a = 1, b = 2, s = 'x', u: any = 3;\nconst r = [a + b, s + s, s + a, u + a, a % b, a | 0, a >>> 0, a & b, !s, a ** b];")
  expect s.has("a + b") && s.has("s + s") && s.has("s + js.numberText(a)") && s.has("js.add(u, a)")
  expect s.has("js.rem(a, b)") && s.has("js.toInt32(a)") && s.has("js.toUint32(a)") && s.has("js.band(a, b)") && s.has("!js.truthy(s)") && s.has("a ** b")
}

test "emit: conditions use fut's truthiness only where it agrees" {
  var s = fut("let n = 0, xs: number[] = [], b = true, o: \{a: number\} | undefined = undefined;\nif (n) \{\}\nif (xs) \{\}\nif (b && o) \{\}\nwhile (!n) \{ break \}")
  expect s.has("if js.truthy(n)") && s.has("if xs") && s.has("if (b && o)") && s.has("while !js.truthy(n)")
}

test "emit: for loops" {
  var s = fut("const xs = [1, 2];\nfor (let i = 0; i < xs.length; i++) \{ console.log(xs[i]); \}\nfor (let i = 0; i < 10; i += 2) \{\}\nfor (const x of xs) \{\}\nfor (const k in \{a: 1\}) \{\}")
  expect s.has("for i in 0..len(xs) \{") && s.has("js.log(xs[i])")
  expect s.has("while i < 10") && s.has("i += 2") && s.has("for x in xs") && s.has("for k in js.keys(")
}

test "emit: captured and changed locals live in a list" {
  var s = fut("function f() \{\n  let n = 0;\n  const inc = () => \{ n++; \};\n  inc();\n  return n;\n\}")
  expect s.has("var n = [0]") && s.has("n[0] += 1") && s.has("return n[0]")
  var t = fut("function f() \{\n  const n = 0;\n  return () => n;\n\}")
  expect t.has("var n = 0") && !t.has("[0]")
}

test "emit: async functions run in fibers; closures made before a const is set see it" {
  var s = fut("async function f(a: number) \{\n  a += 1;\n  const v = await g(a);\n  return v;\n\}")
  expect s.has("fn f(a) \{ a = [a]; return js.async(fn() \{") && s.has("var v = js.await(g(a[0]))") && s.has("\}) \}")
  var t = fut("function h() \{\n  const t = setInterval(() => clearInterval(t), 5);\n  const p = () => q();\n  const q = () => 1;\n\}")
  expect t.has("var t = [nil]; var q = [nil]") && t.has("t[0] = js.setInterval(fn() \{ return js.clearInterval(t[0]) \}, 5)") && t.has("return q[0]()")
  expect fut("const x = 1;").has("fn main() \{ js.main() \}")
}

test "emit: calls through function values drop extra arguments; return x++" {
  var s = fut("function f(done: (n: number) => boolean, o: \{ tick?: (n: number) => void \}) \{\n  done(1);\n  o.tick?.(2);\n  const g = (a: number) => a;\n  g(3);\n  let n = 0;\n  const inc = () => n++;\n\}")
  expect s.has("js.fcall(done, 1)") && s.has("js.fcall(o.tick, 2)") && s.has("g(3)") && !s.has("js.fcall(g")
  expect s.has("var _t1 = n[0]; n[0] += 1; return _t1") || s.has("return _t")
}

test "emit: classes" {
  var s = fut("class A \{ x = 1; static n = 2; constructor(public y: number) \{ this.z = 3; \} get g() \{ return this.x; \} m() \{ return this.g; \} static s() \{ return A.n; \} \}\nclass B extends A \{ m() \{ return 5; \} \}")
  expect s.has("class A \{ var x = 1 var y = nil var z = nil") && s.has("fn get_g()") && s.has("return self.get_g()")
  expect s.has("var A_n = 2") && s.has("fn A_s()") && s.has("return A_n") && s.has("override fn m()")
}

test "emit: regex literals, and assignments in conditions" {
  var s = fut("const r = /a\\d\{2\}/gi;\nlet m: any;\nwhile ((m = r.exec('x')) !== null) \{ \}\nif (!(m = r.exec('y')) || m.x) \{ \}")
  expect s.has("var r = js.RegExp(\"a\\\\d\\\{2\\\}\", \"gi\")")
  expect s.has("while true \{ m = r.exec(\"x\"); if !(m != nil) \{ break \}") && s.has("m = r.exec(\"y\"); if (!js.truthy(m) || ")
  var t = fut("let m: any, i = 0;\nwhile (i < 3 && (m = f())) \{ i++ \}")
  expect t.has("var _t2 = i < 3; if _t2 \{ m = f(); _t2 = js.truthy(m) \}; if !_t2 \{ break \} i += 1 \}")
}

test "emit: npm packages done by shims (zod)" {
  var s = fut("import \{ z \} from 'zod';\nconst S = z.object(\{ n: z.int().catch(0), t: z.string().trim() \});\nconst u: any = S;\nconsole.log(u.trim(), S.shape.t.trim());")
  expect s.has("import \"./_shims/zod.fut\" as zod") && s.has("zod.object(\{n: zod.int_().catch_(0), t: zod.string().trim()\})")
  expect s.has("(isa(u, zod.Schema) ? u.trim() : js.trim(u))")
}

test "emit: Node's process, Buffer, for await, this in an object literal, assignments inside expressions" {
  var s = fut("async function f(xs: AsyncIterable<number>, o: \{ a?: string \}) \{\n  for await (const x of xs) console.log(x);\n  const home = process.env.HOME;\n  const b = Buffer.from(\"hi\").toString(\"base64\");\n  const obj = \{ n: 1, get() \{ return this.n; \} \};\n  let i = 0;\n  const v = o.a || (i = 2);\n  const w = \{ a: o.a, b: null \};\n  console.error(\"bad\");\n\}")
  expect s.has("for x in js.awaitEach(xs) \{ js.log(x) \}") && s.has("var home = env(\"HOME\")") && s.has("js.toString(js.bufferFrom(\"hi\"), \"base64\")")
  expect s.has("js.withThis(fn(_t2) \{ return js.assign(_t2, \{n: 1, get: fn() \{ return _t2.n \}\}) \})")
  expect s.has("var _t3 = o.a; if !js.truthy(_t3) \{ i = 2; _t3 = i \}; var v = _t3")
  expect s.has("var w = js.defined(\{a: o.a, b: nil\}, [\"a\"])") && s.has("js.logErr(\"bad\")")
}

test "emit: import() of a shim, and a shim's default export" {
  var s = fut("import q from \"qrcode-terminal\";\nconst load = () => import(\"sharp\").then((m) => m.default);\nq.generate(\"x\");")
  expect s.has("import \"./_shims/qrcode_terminal.fut\" as ") && s.has("; import \"./_shims/sharp.fut\" as sharp")
  expect s.has("js.promiseResolve(\{default: sharp.sharp\})")
  expect fut("import sharp from \"sharp\";\nsharp(b);").has("sharp.sharp(b)")
}

test "emit: errors for what isn't supported" {
  expect err("function f() \{ return this.x; \}").has("[ts-this]")
  expect err("let a = 1; let b = a++ + 1;").has("[ts-update]")
  expect err("import x from 'lodash';").has("[ts-import]")
  expect err("function* g() \{ yield 1; \}").has("[ts-generator]")
  expect err("let a = 1, b = (a = 2);").has("[ts-assign]")
  expect err("switch (1) \{ case 1: f(); case 2: g(); \}").has("[ts-switch]")
  expect err("const r = new WeakMap(\{\});").has("[ts-global]")
}

test "runs: a runtime error names the .ts line" {
  var r = runTs("function f(x: number) \{\n  const o: any = undefined;\n  return o.field;\n\}\nf(1);\n")
  expect r.code != 0 && r.err.has("t.fut:3") && r.err.has("at f (")
}

test "runs: finally runs on return and on throw" {
  var r = runTs("function f(t: boolean): string \{\n  try \{ if (t) throw new Error('boom'); return 'ok'; \}\n  catch (e: any) \{ return 'caught ' + e.message; \}\n  finally \{ console.log('fin'); \}\n\}\nconsole.log(f(false)); console.log(f(true));\n")
  expect r.out == "fin\nok\nfin\ncaught boom\n"
}

test "convert: TS types as fut types, on their lines, comments kept" {
  var out = conv("/** A choice. */\nexport interface Opt \{\n  label: string; // shown\n  n?: number;\n  tags: string[];\n  kind: \"a\" | \"b\";\n  next: Opt | null;\n\}\ntype M = Record<string, number>;\nexport function f(o: Opt, m?: M): string \{ return o.label \}")
  var lines = out.split("\n")
  expect lines[0] == "// A choice."
  expect lines[1] == "pub type Opt = \{"
  expect lines[2] == "label: str,   // shown" || lines[2] == "label: str,  // shown"
  expect out.has("n: num?") && out.has("tags: list<str>") && out.has("kind: \"a\" | \"b\"") && out.has("next: Opt?")
  expect out.has("type M = map<str, num>") && out.has("pub fn f(o: Opt, m?: M): str \{")
  expect !out.has("import \"std/js\"") && !out.has("fn main()")
}

test "convert: JS's meaning in fut's words, and a // js: marker where it may differ" {
  var out = conv("export function f(s: string, n: number, o?: string, x: any) \{\n  if (s) \{\}\n  if (o) \{\}\n  if (n) \{\}\n  if (x) \{\}\n  return Math.round(n) + Math.max(n, 1);\n\}\nexport const g = (xs: string[]) => xs.filter((x) => x.length > 2).map((x) => x.trim()).join(\"-\");\nexport const h = (a: number) => a % 2;")
  expect out.has("if s != \"\" ") && out.has("if (o ?? \"\") != \"\" ") && out.has("if n != 0 ")
  expect out.has("if x \{\}  // js: truthiness")
  expect out.has("floor(n + 0.5) + math.max(n, 1)") && out.has("import \"std/math\"")
  expect out.has("lists.filter(xs, fn(x) \{ return len(x) > 2 \})") && out.has(".join(\"-\")")
  expect out.has("return a % 2 \}  // js: %: fut's result takes the sign of the right side")
}

test "convert: z.infer<typeof X> is the fut type schema X checks for" {
  var out = conv("import \{ z \} from \"zod\";\nconst Level = z.enum([\"low\", \"high\"]);\nexport type Level = z.infer<typeof Level>;\nconst Item = z.object(\{ name: z.string().min(1), n: z.number().int().optional(), level: Level.default(\"low\"), tags: z.array(z.string()).default([]), at: z.string().nullable() \});\nexport type Item = z.infer<typeof Item>;\nexport type ItemIn = z.input<typeof Item>;\nexport const More = Item.extend(\{ extra: z.boolean() \}).omit(\{ at: true \});\nexport type More = z.infer<typeof More>;")
  expect out.has("pub type Level = \"low\" | \"high\"\n")
  expect out.has("pub type Item = \{name: str, n: num?, level: Level, tags: list<str>, at: str?\}\n")
  expect out.has("pub type ItemIn = \{name: str, n: num?, level: \"low\" | \"high\" | nil, tags: list<str>?, at: str?\}")
  expect out.has("pub type More = \{name: str, n: num?, level: Level, tags: list<str>, extra: bool\}\n")
  expect !out.has("type Item = Item") && !out.has("_shims/zod")
}

test "convert: a zod schema is plain fut checks, zod's issues and messages" {
  var out = conv("import \{ z \} from \"zod\";\nexport const Pick = z.object(\{\n  id: z.string().regex(/^p_[0-9]+$/),\n  n: z.number().int().positive().default(1),\n  tags: z.array(z.string().max(3)).max(2),\n\}).refine((p) => p.n < 10, \"too many\");\nexport type Pick = z.infer<typeof Pick>;\nexport function f(v: unknown) \{\n  const r = Pick.safeParse(v);\n  return r.success ? Pick.parse(r.data) : z.prettifyError(r.error);\n\}\nconsole.log(JSON.stringify(z.toJSONSchema(Pick, \{ io: \"input\" \})));")
  // the type on the schema's lines, its regex and refine beside it; no zod
  expect out.has("pub type Pick = \{\nid: str, \nn: num, \ntags: list<str>\}; var pickIdPattern = regex.compile(\"^p_[0-9]+$\"); fn pickRule(p) \{\nreturn p.n < 10 \}\n")
  expect out.has("var r = safeParsePick(v)") && out.has("parsePick(r.data)") && out.has("zodPretty(r.error.issues)")
  expect out.has("print(json(jsonSchemaPick(\"input\")))")
  expect out.has("pub fn checkPick(v: any, has: bool, at: list, ctx: map): any \{") && out.has("pub fn parsePick(v: any): Pick \{")
  expect out.has("    if !v.has(\"n\") \{\n      n = 1\n    \} else \{")
  expect out.has("\} else if len(tags) > 2 \{\n      zodStop(ctx, ")
  expect out.has("fn zodStop(") && out.has("fn zodPretty(") && !out.has("import \"./_shims/zod.fut\"")
  // and they run, as zod does
  var d = "/tmp/fut-ts-test"
  writeFile(d + "/z.fut", out + "\nfn main() \{\n  print(f(\{id: \"p_1\", tags: [\"a\"]\}))\n  print(f(\{id: \"x\", n: 1.5, tags: [\"abcd\", 1]\}))\n  print(f(\{id: \"p_2\", n: 12, tags: [1, 2, 3]\}))\n  print(f(\{id: \"p_2\", n: 12, tags: []\}))\n\}\n")
  var r = run(d + "/z.fut")
  expect r.err == ""
  expect r.out.has("\{id: \"p_1\", n: 1, tags: [\"a\"]\}\n✖ Invalid string: must match pattern /^p_[0-9]+$/\n  → at id\n✖ Invalid input: expected int, received number\n  → at n\n✖ Too big: expected string to have <=3 characters\n  → at tags[0]\n✖ Invalid input: expected string, received number\n  → at tags[1]\n✖ Too big: expected array to have <=2 items\n  → at tags\n✖ too many\n")
}
