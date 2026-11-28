// EXPECT: assignment to immutable binding
fn @main() -> i64 {
  let x: i64 = 1;
  x = 2;
  return x;
}
