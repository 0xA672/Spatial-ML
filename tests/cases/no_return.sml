// EXPECT: may fall off the end without a return
fn broken(n: i64) -> i64 {
  let x: i64 = n + 1;
}

fn @main() -> i64 {
  return 0;
}
