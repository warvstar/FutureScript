fn three(n) {
  var a = 0
  for i in 0..n { a = (a + i * 3) % 1000003 }
  var b = 0
  for i in 0..n { b = (b + i * 7 + a) % 1000003 }
  var c = 0
  var j = 0
  while j < n { c = (c + j * 11 + b) % 1000003  j += 1 }
  return [a, b, c]
}
print(three(3000000))
