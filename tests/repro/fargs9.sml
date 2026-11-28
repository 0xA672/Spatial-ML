// F3: 9 f64 parameters (8 in xmm0..xmm7, 1 on the stack).
// Expected: 1+2+...+9 = 45.
fn sum9(a1: f64, a2: f64, a3: f64, a4: f64, a5: f64,
        a6: f64, a7: f64, a8: f64, a9: f64) -> f64 {
  return a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 + a9;
}

fn @main() -> i64 {
  print(sum9(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0));
  return 0;
}
