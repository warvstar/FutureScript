// Optional chains: a nil link makes the rest of the chain undefined.
type Sel = { labels: string[]; note?: string } | undefined;
const sels: Sel[] = [{ labels: ["a", "b"], note: " hi " }, undefined, { labels: [] }];
for (const sel of sels) {
  const labels = sel?.labels.join(", ") ?? "";
  const note = sel?.note?.trim();
  const n = sel?.labels.length ? sel.labels.length : -1;
  console.log(labels, note, n, sel?.labels[0]?.toUpperCase(), [sel].find(x => x)?.labels.slice(1));
}
const fns: { f?: () => number } = {};
console.log(fns.f?.(), ({ f: () => 3 } as typeof fns).f?.());
// JSON.stringify leaves out an undefined field and writes a null one (wika's nil is both: the types tell them apart)
function remoteUrl(): string | undefined { return undefined; }
interface Opt { a?: string; b: string | null }
function wire(o: Opt, sub?: string) {
  const kind = sub ? "subagent" : undefined;
  console.log(JSON.stringify({ r: remoteUrl(), kind, a: o.a, b: o.b, n: null, s: sub, c: o?.a, m: [1].find((x) => x > 5) }));
  console.log(JSON.stringify({ ...o, a: undefined }));
}
wire({ b: null }, undefined);
wire({ a: "A", b: "B" }, "s");
