// Closures that share and change outer locals, callbacks, recursion, hoisting.
function counter() {
  let n = 0;
  return {
    inc: () => { n++; return n; },
    get: () => n,
  };
}
const k = counter();
k.inc(); k.inc();
console.log(k.get(), k.inc());

function makeAdders(): Array<(x: number) => number> {
  const out: Array<(x: number) => number> = [];
  for (const d of [1, 2, 3]) {
    out.push((x) => x + d);
  }
  return out;
}
console.log(makeAdders().map((f) => f(10)));

let calls = 0;
function track(): void { calls += 1; }
track(); track();
console.log("calls", calls);

function outer(): number {
  return helper(5);
  function helper(x: number): number { return x * 2; }
}
console.log(outer());

function sumWith(xs: number[], f: (x: number, i: number) => number): number {
  let s = 0;
  xs.forEach((x, i) => { s += f(x, i); });
  return s;
}
console.log(sumWith([1, 2, 3], (x, i) => x * i));

let flag = false;
const setFlag = () => { flag = true; };
setFlag();
console.log(flag);

const memo: Record<string, number> = {};
function fibm(n: number): number {
  const key = String(n);
  if (memo[key] !== undefined) return memo[key];
  const v = n < 2 ? n : fibm(n - 1) + fibm(n - 2);
  memo[key] = v;
  return v;
}
console.log(fibm(50));
