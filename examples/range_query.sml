// Compile-time range decomposition.
// With -O2/-O3 the constant box [1,2,0]..[5,6,2] is expanded by the
// spatial-specialization pass into a sorted Morton-key table; the generated
// assembly calls sml_query_codes instead of sml_query_range.

entity Cell {
  at:    Coord<3>;
  ext:   Coord<3>;
  value: f64;
}

space lattice : Space<3, Cell> = [16, 16, 4];

fn @main() -> i64 {
  let one: Coord<3> = [1, 1, 1];
  let lo: Coord<3> = [1, 2, 0];
  let hi: Coord<3> = [5, 6, 2];

  var x: i64 = 1;
  while (x <= 5) {
    let p: Coord<3> = [x, 3, 1];
    let h: Handle<Cell> = alloc(lattice, p, one, i2f(x));
    x = x + 1;
  }

  // Queries capture a snapshot at the call site, so place it after the
  // allocations. The specialised Morton path resolves geometry statically
  // and scans the dense directory lazily during iteration.
  let q: Iter<Cell> = range(lattice, lo, hi);
  var count: i64 = 0;
  var total: f64 = 0.0;
  for e in q {
    count = count + 1;
    total = total + e.value;
  }
  print(count);
  print(total);
  return 0;
}
