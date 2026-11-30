// Re-exports: names imported through a module that re-exports them (export {...} from, export * from).
import { A, double, B, P, type Shape } from "./lib/barrel.ts";
const s: Shape = { n: 3 };
console.log(A, double(4), B, new P(5).show(), s.n);
