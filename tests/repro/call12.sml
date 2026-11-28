// F2/F3: 12 integer parameters (6 register + 6 stack) must arrive intact.
// Expected: 1+2+...+12 = 78.
fn sum12(a1: i64, a2: i64, a3: i64, a4: i64, a5: i64, a6: i64,
         a7: i64, a8: i64, a9: i64, a10: i64, a11: i64, a12: i64) -> i64 {
  return a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 + a9 + a10 + a11 + a12;
}

fn @main() -> i64 {
  print(sum12(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12));
  return 0;
}
