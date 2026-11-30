function kernel() {
  let h = 0, acc = 0;
  for (let i = 0; i < 20000000; i++) {
    h = (h * 31 + i) % 1000003;
    const m = h % 7;
    if (m) acc += 1;
    acc = acc ^ ((h << 3) | 0);
  }
  return acc;
}
let best = 1e9, first = 0;
for (let r = 0; r < 5; r++) {
  const t = performance.now(); const c = kernel(); const ms = performance.now() - t;
  if (r === 0) { first = ms; console.log("check " + c); }
  if (ms < best) best = ms;
}
console.log("first " + first.toFixed(1) + "  best " + best.toFixed(1));
