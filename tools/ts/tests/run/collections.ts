// Arrays, Map, Set, sorting, reduce, iteration.
const nums = [5, 3, 8, 1, 9, 2];
console.log([...nums].sort(), [...nums].sort((a, b) => a - b), nums.filter((n) => n > 4).map((n) => n * 2));
console.log(nums.reduce((s, n) => s + n, 0), nums.reduce((s, n) => Math.max(s, n)), nums.indexOf(8), nums.includes(7));
console.log(nums.find((n) => n > 5), nums.findIndex((n) => n > 100), nums.some((n) => n === 1), nums.every((n) => n > 0));
const copy = nums.slice(1, 3);
const removed = nums.splice(1, 2, 100);
console.log(copy, removed, nums, nums.length);
nums.unshift(0);
const last = nums.pop();
const first = nums.shift();
console.log(first, last, nums, [[1, [2]], [3]].flat(), [1, 2].flatMap((n) => [n, n]));
const words = ["pear", "apple", "fig", "banana"];
words.sort((a, b) => a.length - b.length || a.localeCompare(b));
console.log(words, words.join(" "), words.reverse()[0], Array.from("abc"), Array.isArray(words));
const m = new Map<string, number>();
m.set("a", 1).set("b", 2);
m.set("a", 3);
console.log(m.size, m.get("a"), m.has("b"), m.get("zz"));
m.delete("a");
for (const [k, v] of m) console.log("entry", k, v);
const st = new Set([1, 2, 2, 3]);
st.add(4);
console.log(st.size, st.has(2), [...st]);
const counts: { [w: string]: number } = {};
for (const ch of "hello") counts[ch] = (counts[ch] || 0) + 1;
console.log(counts, Object.keys(counts), Object.entries(counts).length);
const grid: number[][] = [];
for (let i = 0; i < 3; i++) {
  grid.push([]);
  for (let j = 0; j < 3; j++) grid[i].push(i * j);
}
console.log(grid, grid[2][2]);
const sparse: number[] = [];
sparse[2] = 5;
console.log(sparse.length, sparse[0], sparse[2]);
for (const i in ["x", "y"]) console.log("idx", i);
