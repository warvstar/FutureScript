export interface Point { x: number; y: number }
export const ORIGIN: Point = { x: 0, y: 0 };
export let created = 0;
export function dist(a: Point, b: Point): number {
  return Math.hypot(a.x - b.x, a.y - b.y);
}
export class Polygon {
  static unit(): Polygon { return new Polygon([{ x: 0, y: 0 }, { x: 1, y: 0 }, { x: 1, y: 1 }, { x: 0, y: 1 }]); }
  points: Point[];
  constructor(points: Point[]) { this.points = points; created++; }
  perimeter(): number {
    let p = 0;
    for (let i = 0; i < this.points.length; i++) {
      p += dist(this.points[i], this.points[(i + 1) % this.points.length]);
    }
    return p;
  }
}
export default function centroid(ps: Point[]): Point {
  const n = ps.length;
  return { x: ps.reduce((s, p) => s + p.x, 0) / n, y: ps.reduce((s, p) => s + p.y, 0) / n };
}
