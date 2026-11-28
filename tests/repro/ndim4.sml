// F5: a 64-bit Morton key holds only 16 bits per dimension in 4-D.
// Coordinate 65540 must not decode as 4 on the specialised query path.
entity Cell4 {
  at:    Coord<4>;
  ext:   Coord<4>;
  value: f64;
}

space hyper : Space<4, Cell4> = [70000, 2, 2, 2];

fn @main() -> i64 {
  let one: Coord<4> = [1, 1, 1, 1];
  let p: Coord<4> = [65540, 0, 0, 0];
  let h: Handle<Cell4> = alloc(hyper, p, one, 1.0);
  print(h);
  let q: Iter<Cell4> = range(hyper, p, p);
  var n: i64 = 0;
  for e in q {
    n = n + 1;
  }
  print(n);
  return 0;
}
