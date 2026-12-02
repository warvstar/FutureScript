// Whole numbers are exact up to 2^53; the bitwise operators work on them in 64 bits.
var h = 7
for c in "abc" { h = (h * 31 + 97) & 0xffff }

test "bitwise operators on whole numbers" {
  expect 5 & 3 == 1
  expect 5 | 8 ^ 1 == 13
  expect 1 << 40 == 1099511627776
  expect ~0 == -1
  expect -16 >> 2 == -4
}
test "int truncates toward zero" { expect int(-3.7) == -3 }
test "precedence is Python's: + binds tighter than &, & tighter than ==" {
  expect (2 + 3 & 6 == 4) == true
}
test "2^53 is exact" { expect 9007199254740992 == 9007199254740992 && str(9007199254740992) == "9007199254740992" }
test "a hash masked to 16 bits in a top-level loop" { expect h == 42714 }
test "a fraction is an error" {
  expect throws { print(1.5 & 1) } == "'&' needs whole numbers, got 1.5 and 1"
}

fn mixWords(a: u32, b: u32): u32 {
  var inverted = a ^ 0xffffffff
  return ((inverted | 2) & b) * 3 + 1
}
fn signedShift(a: i32, count: u32): i32 { return (a - 1) >> count }
fn unsignedShift(a: u32, count: i32): u32 { return a >> count }
fn maskWord(a: u32, mask) { return a & mask }
fn invalidWordShift(a: u32) { return a >> 4294967296 }

test "typed word arithmetic wraps and shifts by the low five count bits" {
  expect mixWords(0, 0xffffffff) == 0xfffffffe
  expect mixWords(0xffffffff, 0xffffffff) == 7
  expect signedShift(-2147483648, 32) == 2147483647
  expect signedShift(-15, 0xffffffff) == -1
  expect unsignedShift(0x80000000, -1) == 1
  expect maskWord(15, 6) == 6
  expect throws { maskWord(15, 1.5) } == "the right side of & must be u32 (it meets one), got the number 1.5"
  expect throws { invalidWordShift(1) } == "the right side of >> must be a whole number (it meets one), got the number 4294967296"
}
