// Values: truthiness, ||/&&/??, numbers, strings, templates, destructuring, spread, optional chaining, JSON.
const vals: any[] = [0, 1, "", "a", null, undefined, NaN, [], {}];
console.log(vals.map((v) => (v ? "T" : "F")).join(""));
const nm = "" || "default";
const zero = 0 ?? 5;
const und = undefined ?? 5;
console.log(nm, zero, und, 0 || 7, 3 && 4, "" && "x");
console.log(7 % 3, -7 % 3, 7.5 % 2, 2 ** 10, 1 / 3, 0.1 + 0.2, 1e21, -0 === 0);
console.log(5 | 0, 7 & 3, 6 ^ 3, ~5, 1 << 4, -16 >> 2, -16 >>> 28, 3.9 | 0);
console.log((255).toString(16), (3.14159).toFixed(2), parseInt("42px"), parseFloat("3.5e1"), Number("12"), String(12.5));
const s = "Hello, World";
console.log(s.length, s.toUpperCase(), s.slice(-5), s.indexOf("o"), s.includes("World"), s.split(", "), s.charAt(1));
console.log(s.replace("l", "L"), s.replaceAll("l", "L"), s.startsWith("Hell"), "  pad ".trim(), "7".padStart(3, "0"));
console.log(`sum=${1 + 2} ${s.length > 5 ? "long" : "short"} ${[1, 2]}`);
const [a, b = 10, ...rest] = [1, undefined, 3, 4];
console.log(a, b, rest);
const { x, y: why = "dflt", ...others } = { x: 1, z: 3, w: 4 } as any;
console.log(x, why, others);
let p = 1, q = 2;
[p, q] = [q, p];
console.log(p, q);
const merged = { ...{ a: 1, b: 2 }, b: 3, c: 4 };
const arr2 = [0, ...[1, 2], 3];
console.log(merged, arr2, Math.max(...arr2));
type Node1 = { val: number; next?: Node1 };
const list: Node1 = { val: 1, next: { val: 2 } };
console.log(list.next?.val, list.next?.next?.val, list.next?.next?.next);
const data = JSON.parse('{"a":[1,2,{"b":null}],"c":"x"}');
console.log(JSON.stringify(data), JSON.stringify({ k: [1, "two"] }, null, 2));
console.log(typeof 1, typeof "s", typeof true, typeof undefined, typeof {}, typeof [], typeof (() => 1));
enum Dir { Up, Down = 5, Left }
enum Color { Red = "R", Green = "G" }
console.log(Dir.Up, Dir.Down, Dir.Left, Dir[5], Color.Green);
