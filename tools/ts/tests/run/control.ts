// Control flow: switch, labels, do-while, continue in for, try/catch/finally, throw.
function kind(x: number | string): string {
  switch (typeof x) {
    case "number":
      if (x === 0) return "zero";
      return "number";
    case "string":
      return "string";
    default:
      return "other";
  }
}
console.log(kind(0), kind(5), kind("a"));

function grade(n: number): string {
  let g = "";
  switch (true) {
    case n >= 90: g = "A"; break;
    case n >= 80: g = "B"; break;
    default: g = "C";
  }
  return g;
}
console.log(grade(95), grade(85), grade(10));

const found: number[][] = [];
outer: for (let i = 0; i < 5; i++) {
  for (let j = 0; j < 5; j++) {
    if (j > i) continue outer;
    if (i + j === 6) break outer;
    found.push([i, j]);
  }
}
console.log(found.length, JSON.stringify(found[found.length - 1]));

let n = 0;
do { n += 3; } while (n < 10);
console.log(n);

const odds: number[] = [];
for (let i = 0; i < 10; i++) {
  if (i % 2 === 0) continue;
  odds.push(i);
}
console.log(odds);

let w = 0;
for (let i = 10; i > 0; i -= 3) w += i;
console.log(w);

function risky(x: number): number {
  if (x < 0) throw new RangeError("negative: " + x);
  return Math.sqrt(x);
}
function safe(x: number): string {
  try {
    return "ok " + risky(x);
  } catch (e) {
    if (e instanceof RangeError) return "range " + e.message;
    throw e;
  } finally {
    console.log("finally", x);
  }
}
console.log(safe(16));
console.log(safe(-1));
try {
  const o: any = null;
  o.x = 1;
} catch (e: any) {
  console.log(e instanceof TypeError, e instanceof Error);
}
try { throw "plain"; } catch (e) { console.log(e === "plain"); }
