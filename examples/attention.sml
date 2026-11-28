// Spatial attention over a 3-D coordinate memory.
// Exercises: entity/space declarations, allocation, spatial iterators,
// loops with phis, aggregate returns, function calls, floating-point kernels.

entity Feature {
  at:   Coord<3>;
  ext:  Coord<3>;
  data: Tensor<f64, 4>;
  bias: f64;
}

space grid : Space<3, Feature> = [32, 32, 8];

fn make_coord(x: i64, y: i64, z: i64) -> Coord<3> {
  return [x, y, z];
}

fn weighted(q: Tensor<f64, 4>, w: f64) -> f64 {
  return sum(q) * w + 0.5;
}

fn @main() -> i64 {
  let ext: Coord<3> = [1, 1, 1];
  let t0: Tensor<f64, 4> = [1.0, 0.0, 0.0, 0.0];
  let t1: Tensor<f64, 4> = [0.0, 1.0, 0.0, 0.0];
  let t2: Tensor<f64, 4> = [0.0, 0.0, 1.0, 0.0];

  let c0: Coord<3> = make_coord(2, 3, 0);
  let c1: Coord<3> = make_coord(3, 3, 0);
  let c2: Coord<3> = make_coord(5, 3, 0);
  let e0: Handle<Feature> = alloc(grid, c0, ext, t0, 0.25);
  let e1: Handle<Feature> = alloc(grid, c1, ext, t1, 0.50);
  let e2: Handle<Feature> = alloc(grid, c2, ext, t2, 0.75);

  let center: Coord<3> = [3, 3, 0];
  let hits: Iter<Feature> = radius(grid, center, 2.0);
  var total: f64 = 0.0;
  var count: i64 = 0;
  for e in hits {
    total = total + e.bias;
    count = count + 1;
  }
  print(count);
  print(total);

  let acc: f64 = weighted(t0, 2.0);
  print(acc);

  var i: i64 = 0;
  var fib: i64 = 1;
  var prev: i64 = 0;
  while (i < 10) {
    let next: i64 = fib + prev;
    prev = fib;
    fib = next;
    i = i + 1;
  }
  print(fib);

  let nn: Iter<Feature> = knn(grid, center, 2);
  var kcount: i64 = 0;
  for k in nn {
    kcount = kcount + 1;
  }
  print(kcount);
  print(dist(c0, c2));
  return 0;
}
