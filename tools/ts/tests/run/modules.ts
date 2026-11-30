// Modules: named, renamed, namespace and default imports; exported classes, consts, lets.
import centroid, { dist, Polygon, ORIGIN as O } from "./lib/geo.ts";
import * as geo from "./lib/geo.ts";
import { fmt, sum, pick } from "./lib/util.ts";

const sq = Polygon.unit();
console.log(sq.perimeter(), fmt(centroid(sq.points)), dist(O, { x: 3, y: 4 }));
const tri = new geo.Polygon([{ x: 0, y: 0 }, { x: 4, y: 0 }, { x: 0, y: 3 }]);
console.log(tri.perimeter(), geo.created, sum(1, 2, 3), sum());
console.log(pick({ a: 1, b: 2, c: 3 }, ["a", "c"]));
