// Contracts in the tiers: a function with requires/ensures, and a method of a class with invariants, tier up with
// their checks (the tiering parse finds the clauses in the function's own text; fut -v).
fn isqrt(x)
  requires x >= 0
  ensures result * result <= x
{ var r = 0  while (r + 1) * (r + 1) <= x { r += 1 } return r }
fn grow(a, b)
  ensures result >= old(a)
{ a = a + b * b  return a }
fn positive(n) { return n > 0 }
fn halve(n)
  requires positive(n)
{ return n / 2 }
fn liar(n)
  ensures result > n
{ if n > 1500 { return n } return n + 1 }
class Shape {
  var area = 0
  invariant self.area >= 0
}
class Account: Shape {
  var balance = 0
  invariant self.balance >= 0
  fn init(b) { self.balance = b }
  fn deposit(n) { self.balance += n  return self.balance }
  fn withdraw(n) { self.balance -= n  return self.balance }
  fn move(n) { self.withdraw(n * 2)  self.deposit(n)  return self.balance }  // checked once, as move returns
}
var t = 0
for i in 0..1200 { t += isqrt(i) + grow(i, 2) + halve(i + 1) }
print(t) // expect: 1111615
var a = Account(1)
for i in 0..1200 { a.deposit(5)  a.withdraw(1)  a.move(3) }
print(a.balance) // expect: 1201
try { isqrt(-1) } catch e { print(e) } // expect: the caller broke isqrt()'s contract: requires x >= 0 (x is -1)
try { halve(0) } catch e { print(e) } // expect: the caller broke halve()'s contract: requires positive(n)
try { for i in 0..2000 { liar(i) } } catch e { print(e) } // expect: liar() broke its contract: ensures result > n (result is 1501, n is 1501)
try { a.move(5000) } catch e { print(e) } // expect: Account.move() broke Account's invariant: self.balance >= 0 (self.balance is -3799)
fn long(n)
  requires n >= 0
  ensures result == n * (n - 1) / 2
{ var s = 0  for i in 0..n { s += i } return s }
print(long(3000000)) // expect: 4499998500000
