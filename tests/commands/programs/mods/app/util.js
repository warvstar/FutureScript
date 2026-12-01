export const info = (m) => ({ keys: Object.keys(m), n: m.n * 2, list: [1, [2]], ok: true, none: null });
export const mapWith = (xs, f) => xs.map((x) => f(x));
export const later = (v) => new Promise((r) => setTimeout(() => r(v), 10));
export const boom = () => { throw new Error('kaboom'); };
class Counter { n = 0; inc() { return ++this.n; } }
export const counter = () => new Counter();
export const bump = (c) => c.inc();
