// mandelbrot with its types written
fn pixel(cx: num, cy: num): i32 {
  var x: num = 0
  var y: num = 0
  var i: i32 = 0
  while i < 200 {
    var x2 = x * x
    var y2 = y * y
    if x2 + y2 > 4 { return i }
    y = 2 * x * y + cy
    x = x2 - y2 + cx
    i += 1
  }
  return i
}
fn kernel() {
  var size = 1000
  var total = 0
  for py in 0..size {
    for px in 0..size { total += pixel(px * 3.0 / size - 2, py * 3.0 / size - 1.5) }
  }
  return total
}
