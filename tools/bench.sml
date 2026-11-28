// Deterministic benchmark workload.
// The arithmetic loop exposes strength reduction, LICM and register
// allocation quality; the spatial loop exposes the Morton-key fast path.

entity Point {
  at:    Coord<3>;
  ext:   Coord<3>;
  score: f64;
}

space volume : Space<3, Point> = [64, 64, 16];

fn @main() -> i64 {
  let one: Coord<3> = [1, 1, 1];
  var x: i64 = 0;
  while (x < 32) {
    let p: Coord<3> = [x, 8, 4];
    let h: Handle<Point> = alloc(volume, p, one, i2f(x));
    x = x + 1;
  }

  var i: i64 = 0;
  var acc: i64 = 0;
  while (i < 400000) {
    acc = acc + i * 8;
    i = i + 1;
  }

  let lo: Coord<3> = [0, 8, 4];
  let hi: Coord<3> = [31, 8, 4];
  var r: i64 = 0;
  while (r < 200) {
    let q: Iter<Point> = range(volume, lo, hi);
    var n: i64 = 0;
    for e in q {
      n = n + 1;
    }
    acc = acc + n;
    r = r + 1;
  }
  print(acc);
  return 0;
}
