// Exported leaf for the callee-saved ABI probe. Has a real (non-inlined)
// call at -O0 plus several live values, so the generated prologue/epilogue
// and the caller-saved save/restore sequence are both exercised.
fn square(n: i64) -> i64 {
  return n * n;
}

fn @sml_abi_probe(x: i64) -> i64 {
  let a: i64 = x + 1;      // 42
  let b: i64 = a + a;      // 84  (kept live by the expression below)
  let c: i64 = b - a;      // 42
  let d: i64 = square(2);  // 4
  return c + d - 4;        // 42
}
