// F8/F9: an all-integer aggregate literal must promote element-wise to
// Tensor<f64,N> in declarations, call arguments, and assignments.
// Expected: 10, 10, 14, 10.
fn weighted(q: Tensor<f64, 4>) -> f64 {
  return sum(q);
}

fn make_tensor() -> Tensor<f64, 4> {
  return [1, 2, 3, 4];
}

fn @main() -> i64 {
  let t: Tensor<f64, 4> = [1, 2, 3, 4];
  print(weighted(t));            // 10 (let initializer)
  print(weighted([1, 2, 3, 4])); // 10 (call argument)
  var u: Tensor<f64, 4> = [0, 0, 0, 0];
  u = [2, 3, 4, 5];
  print(sum(u));                 // 14 (assignment)
  print(sum(make_tensor()));     // 10 (aggregate return)
  return 0;
}
