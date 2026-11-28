// Minimal end-to-end check of the Spatial-ML compiler pipeline.
entity Feature {
  at:   Coord<3>;
  ext:  Coord<3>;
  data: Tensor<f64, 4>;
  bias: f64;
}

space grid : Space<3, Feature> = [16, 16, 8];

fn @main() -> i64 {
  let a: Coord<3> = [2, 3, 0];
  let x: Coord<3> = [1, 1, 1];
  let d: Tensor<f64, 4> = [1.0, 0.0, 0.0, 0.0];
  let id: Handle<Feature> = alloc(grid, a, x, d, 0.75);
  print(id);
  let h: Handle<Feature> = at(grid, a);
  print(h);
  let q: f64 = dot(d, d);
  print(q);
  return 0;
}
