// Query-intensive benchmark: isolates the effect of compile-time Morton
// range decomposition. Compare -O1 (runtime geometry) with -O2/-O3
// (compiler-emitted key table).

entity Point {
  at:    Coord<3>;
  ext:   Coord<3>;
  score: f64;
}

space volume : Space<3, Point> = [256, 256, 16];

fn @main() -> i64 {
  let one: Coord<3> = [1, 1, 1];
  var x: i64 = 0;
  while (x < 256) {
    var y: i64 = 0;
    while (y < 8) {
      let p: Coord<3> = [x, y, 4];
      let h: Handle<Point> = alloc(volume, p, one, i2f(x));
      y = y + 1;
    }
    x = x + 1;
  }

  let lo: Coord<3> = [10, 2, 4];
  let hi: Coord<3> = [20, 2, 4];
  var r: i64 = 0;
  var acc: i64 = 0;
  while (r < 20000) {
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
