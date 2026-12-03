// zod schemas as consts, which convert mode writes as wika types and plain checks (tools/ts/zodgen.wika) and run mode
// does with the shim, against zod 4.6.7 itself: zodplain.out is what that printed (Node can't load zod from here).
import { z } from "zod";
const Level = z.enum(["low", "high"]);
export const Item = z.object({ name: z.string().min(1).max(3), id: z.string().regex(/^i_[0-9]+$/), n: z.number().int().positive().optional(), level: Level.default("low"), tags: z.array(z.string()).max(2).default([]), at: z.string().nullable() }).refine((i) => i.name !== "bad", "not bad");
export type Item = z.infer<typeof Item>;
const A0 = z.discriminatedUnion("kind", [z.object({ kind: z.literal("a"), x: z.number() }), z.object({ kind: z.literal("b") })]);
console.log(JSON.stringify(Item.parse({ name: "ab", id: "i_1", at: null, extra: 1 })));
const r = Item.safeParse({ name: "", id: "x", n: 1.5, level: "mid", tags: ["a", 2, "c"] });
if (!r.success) console.log(z.prettifyError(r.error));
const s = Item.safeParse({ name: "bad", id: "i_2", at: "x" });
console.log(s.success ? "" : z.prettifyError(s.error));
const b = A0.safeParse({ kind: "c" });
console.log(b.success ? "" : z.prettifyError(b.error), JSON.stringify(A0.parse({ kind: "a", x: 1, y: 2 })));
console.log(JSON.stringify(z.toJSONSchema(Level)), JSON.stringify(z.toJSONSchema(Item, { io: "input" })));
try { Item.parse(3); } catch (e: any) { console.log(e.issues[0].message); }
const A1 = z.array(z.string()).max(2);
const A2 = z.array(z.string()).max(5);
const A3 = z.array(z.string()).min(5);
const A4 = z.array(z.string().max(1)).max(2);
const A5 = z.array(z.string()).max(2).min(1);
const S1 = z.string().max(2).regex(/^a/);
const N1 = z.number().int().max(2);
const N2 = z.number().max(2).int();
const O1 = z.object({ a: z.string() }).refine(() => false, "r");
const O2 = z.object({ a: z.string().max(1) }).refine(() => false, "r");
const A6 = z.array(z.object({ a: z.string() })).max(1);
const A7 = z.array(z.string()).min(4).max(2);
const A8 = z.array(z.string()).length(2);
const A9 = z.array(z.string()).length(4);
const A10 = z.array(z.string()).refine(() => false, "r");
const A11 = z.array(z.string()).max(2).refine(() => false, "r");
const A12 = z.array(z.string()).nonempty();
const S2 = z.string().max(2).min(5);
const O3 = z.object({ t: z.array(z.string()).max(1), u: z.number() });
const O4 = z.object({ t: z.array(z.string()).max(1) }).refine(() => false, "r");
const A13 = z.array(z.array(z.number()).max(1)).min(3);
const S3 = z.string().max(2);
const A14 = z.array(z.number().int()).min(3);
const A15 = z.array(z.number().int()).min(3).refine(() => false);
const N3 = z.number().int();
const S4 = z.string().max(3);
const E1 = z.enum(["a", "b"]).refine(() => false);
const R1 = z.record(z.string().max(2), z.number());
const D1 = z.discriminatedUnion("k", [z.object({ k: z.literal("x"), n: z.number() }), z.object({ k: z.enum(["y", "w"]) })]);
const O5 = z.object({ a: z.string().nullable(), b: z.number().nullish(), c: z.string().optional(), d: z.boolean().default(true), e: z.any() });
const U1 = z.url({ protocol: /^https$/ });
const B1 = z.base64();
const T1 = z.string().trim().min(2);
const shows: [any, any][] = [[A1, ["a", 2, "c"]], [A2, ["a", 2]], [A3, ["a", 2]], [A4, ["aa", "bb", "c"]], [A5, ["a", 2, "c"]], [S1, "bcd"], [S1, 5],
  [N1, 3.5], [N2, 3.5], [O1, { a: 1 }], [O2, { a: "xx" }], [A6, [{ a: 1 }, { a: 2 }]], [A7, ["a", 2, "c"]], [A8, ["a", 2, "c"]], [A9, ["a", 2, "c"]],
  [A10, ["a", 2]], [A11, ["a", "b", "c"]], [A12, [2]], [S2, "abc"], [O3, { t: ["a", "b"], u: "x" }], [O4, { t: ["a", "b"] }], [A13, [[1, 2], ["x"]]],
  [S3, ["a", "b", "c"]], [A1, "abc"], [A14, [1.5]], [A15, [1]], [N3, 2 ** 60], [N1, 2 ** 60], [S4, "😀😀😀"], [S3, "😀😀😀"], [E1, "c"],
  [R1, { ab: 1, abc: 2, x: "y" }], [R1, []], [D1, { k: "w" }], [D1, { k: "x" }], [D1, { k: "z" }],
  [O5, { a: null, e: 0 }], [O5, { b: null, c: null, d: null }], [O5, {}], [U1, "https://a.b/c"], [U1, "http://a.b"], [U1, "nope"], [U1, "https://"],
  [B1, "aGk="], [B1, "a"], [T1, "  a "], [T1, "  ab "], [N3, NaN], [N3, Infinity], [N3, "1"], [O5, [1]]];
for (const [s, v] of shows) {
  const r = s.safeParse(v);
  console.log(JSON.stringify(v), r.success ? "ok " + JSON.stringify(r.data) : JSON.stringify(r.error.issues));
}
for (const s of [A13, R1, D1, O5, U1, B1, T1, N2, E1]) console.log(JSON.stringify(z.toJSONSchema(s, { io: "input" })), JSON.stringify(z.toJSONSchema(s)));
