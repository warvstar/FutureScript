import type { Point } from "./geo.ts";
export type Pair<T> = [T, T];
export function fmt(p: Point): string { return `(${p.x}, ${p.y})`; }
export const sum = (...xs: number[]): number => xs.reduce((a, b) => a + b, 0);
export function pick<T, K extends keyof T>(o: T, keys: K[]): Partial<T> {
  const out: Partial<T> = {};
  for (const k of keys) out[k] = o[k];
  return out;
}
