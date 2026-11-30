// Classes: fields, parameter properties, inheritance, overrides, getters/setters, statics, instanceof.
abstract class Shape {
  static count = 0;
  name: string;
  constructor(name: string) {
    this.name = name;
    Shape.count++;
  }
  abstract area(): number;
  describe(): string {
    return `${this.name} with area ${this.area().toFixed(2)}`;
  }
}

class Circle extends Shape {
  constructor(private r: number) {
    super("circle");
  }
  area(): number {
    return Math.PI * this.r * this.r;
  }
  get diameter(): number {
    return this.r * 2;
  }
  set diameter(d: number) {
    this.r = d / 2;
  }
}

class Rect extends Shape {
  w: number;
  h: number;
  tags: string[] = [];
  constructor(w: number, h: number) {
    super("rect");
    this.w = w;
    this.h = h;
  }
  area(): number {
    return this.w * this.h;
  }
  describe(): string {
    return "[" + super.describe() + "]";
  }
  static square(s: number): Rect {
    return new Rect(s, s);
  }
}

const shapes: Shape[] = [new Circle(1), new Rect(2, 3), Rect.square(4)];
for (const s of shapes) {
  console.log(s.describe());
}
const c = new Circle(2);
console.log(c.diameter);
c.diameter = 10;
console.log(c.diameter, c.area() > 78);
console.log(Shape.count, shapes[1] instanceof Rect, shapes[0] instanceof Rect, c instanceof Shape);
const r = Rect.square(1);
r.tags.push("small");
console.log(r.tags, r.tags.length);
const area = r.area;
console.log(typeof area, shapes.map((s) => s.name).join("/"));
