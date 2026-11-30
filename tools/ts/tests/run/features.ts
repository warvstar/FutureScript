// Defaults, optional and rest params, generics, type guards, interfaces with methods, async/await as plain calls.
function greet(name: string, greeting = "hello", punct?: string): string {
  return `${greeting}, ${name}${punct ?? "!"}`;
}
console.log(greet("ann"), greet("bo", "hi"), greet("cy", "yo", "?"));

function first<T>(xs: T[]): T | undefined { return xs.length > 0 ? xs[0] : undefined; }
console.log(first([3, 4]), first<string>([]));

interface Animal { name: string; speak(): string }
const dog: Animal = { name: "rex", speak() { return "barks"; } };
console.log(dog.name, dog.speak());

type Shape = { kind: "circle"; r: number } | { kind: "square"; s: number };
function area(s: Shape): number {
  if (s.kind === "circle") return Math.round(Math.PI * s.r * s.r);
  return s.s * s.s;
}
console.log(area({ kind: "circle", r: 2 }), area({ kind: "square", s: 3 }));

function isStr(x: unknown): x is string { return typeof x === "string"; }
const mixed: unknown[] = [1, "two", 3, "four"];
console.log(mixed.filter(isStr).join("+"));

async function fetchValue(n: number): Promise<number> { return n * 2; }
async function main(): Promise<void> {
  const v = await fetchValue(21);
  console.log("async", v);
}

const people = [{ name: "b", age: 30 }, { name: "a", age: 25 }, { name: "c", age: 30 }];
people.sort((p, q) => q.age - p.age || p.name.localeCompare(q.name));
console.log(people.map(({ name, age }) => `${name}:${age}`).join(" "));

const byAge = new Map<number, string[]>();
for (const p of people) {
  const list = byAge.get(p.age) ?? [];
  list.push(p.name);
  byAge.set(p.age, list);
}
console.log([...byAge.entries()].map(([age, names]) => `${age}=${names.join(",")}`).join(";"));

let text = "";
for (const ch of "héllo") text = ch + text;
console.log(text, "abc".split("").reverse().join(""));

const matrix = [[1, 2], [3, 4]];
const [[a, b], [c, d]] = matrix;
console.log(a + d, b * c);
block: {
  if (a > 0) break block;
  console.log("not reached");
}
console.log(Number.isInteger(5), Number.MAX_SAFE_INTEGER, [1, 2, 3].at(-1), "x".repeat(3));
main();  // last: an un-awaited async call finishes after the code that follows it in JS
