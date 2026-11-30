// Promises, async/await, timers and microtasks, in Node's order.

const order: string[] = [];
const note = (s: string) => { order.push(s); console.log(s); };

setTimeout(() => note("timeout 0"), 0);
setTimeout((a: string, b: number) => note(`timeout args ${a} ${b}`), 1, "x", 2);
queueMicrotask(() => note("microtask"));
Promise.resolve(1).then((v) => note(`then ${v}`));

const sleep = (ms: number) => new Promise<void>((resolve) => setTimeout(resolve, ms));

async function add(a: number, b: number): Promise<number> {
  note(`add start ${a}`);
  await sleep(5);
  return a + b;
}

async function chain(): Promise<string> {
  const x = await add(1, 2);
  const y = await add(x, 10);
  let total = 0;
  for (const n of [1, 2, 3]) {
    total += await Promise.resolve(n);
  }
  return `chain ${x} ${y} ${total}`;
}

async function fails(msg: string): Promise<never> {
  await null;
  throw new Error(msg);
}

class Counter {
  count = 0;
  async bump(by: number): Promise<number> {
    await sleep(1);
    this.count += by;
    return this.count;
  }
}

async function main() {
  note(await chain());
  try {
    await fails("boom");
  } catch (e) {
    note(`caught ${(e as Error).message}`);
  } finally {
    note("finally");
  }
  const c = new Counter();
  const all = await Promise.all([c.bump(1), c.bump(2), 5]);
  note(`all ${all.join(",")} count ${c.count}`);
  const settled = await Promise.allSettled([fails("x"), Promise.resolve("ok")]);
  note(settled.map((s) => s.status).join(" "));
  const first = await Promise.race([sleep(20).then(() => "slow"), sleep(2).then(() => "fast")]);
  note(`race ${first}`);
  const r = await fails("again").catch((e: Error) => `recovered ${e.message}`);
  note(r);
  let ticks = 0;
  await new Promise<void>((resolve) => {
    const t = setInterval(() => {
      ticks++;
      if (ticks === 3) { clearInterval(t); resolve(); }
    }, 2);
  });
  note(`interval ${ticks}`);
  const cancelled = setTimeout(() => note("never"), 1);
  clearTimeout(cancelled);
  await Promise.resolve().finally(() => note("finally callback"));
  return order.length;
}

// the order of un-awaited async calls interleaving with promise jobs
async function a1() { note("a1 start"); await undefined; note("a1 after await"); }
async function a2() { note("a2 start"); await Promise.resolve(); note("a2 after await"); return "a2 done"; }
a1();
a2().then(note);
Promise.resolve().then(() => note("p1")).then(() => note("p2")).then(() => note("p3"));

main().then((n) => console.log("main done", n));
console.log("sync end");
