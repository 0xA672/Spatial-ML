// Optimization showcase.
// -O2/-O3 should fold the entire computation to constants: SCCP propagates
// the constant bound, LICM hoists loop-invariant loads out of the loop,
// strength reduction turns x*8 into x<<3, and GVN removes repeated products.

fn scale(n: i64) -> i64 {
  return n * 8 + 3;
}

fn @main() -> i64 {
  let k: i64 = 40;
  let bound: i64 = scale(k);            // 40*8 + 3 = 323
  var sum: i64 = 0;
  var i: i64 = 0;
  while (i < 10) {
    let t: i64 = i * 8;                 // strength-reduced to shl
    let u: i64 = i * 8;                 // GVN: shared with t
    sum = sum + t + u + bound;          // bound is loop invariant
    i = i + 1;
  }
  print(sum);                           // 720 + 3230 = 3950
  let q: f64 = 8.0 / 2.0;              // folded; FDiv -> FMul reciprocal
  print(q);
  print(min(3.0, 7.0));
  print(max(3.0, 7.0));
  print(pow(2.0, 10.0));
  print(floor(3.75));
  print(fabs(-2.5));
  print(sqrt(144.0));
  return 0;
}
