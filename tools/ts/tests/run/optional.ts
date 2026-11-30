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
