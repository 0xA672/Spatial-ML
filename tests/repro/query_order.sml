// F4: a knn query must not invalidate the Morton block index used by later
// range queries. 16 point queries after one knn must find all 16 entities.
entity Cell {
  at:    Coord<3>;
  ext:   Coord<3>;
  value: f64;
}

space lattice : Space<3, Cell> = [16, 16, 4];

fn @main() -> i64 {
  let one: Coord<3> = [1, 1, 1];
  var x: i64 = 0;
  while (x < 16) {
    let p: Coord<3> = [x, 0, 0];
    let h: Handle<Cell> = alloc(lattice, p, one, i2f(x));
    x = x + 1;
  }

  // Force kd-tree construction (which used to sort the shared order array).
  let center: Coord<3> = [8, 0, 0];
  let near: Iter<Cell> = knn(lattice, center, 3);
  var kcount: i64 = 0;
  for k in near {
    kcount = kcount + 1;
  }
  print(kcount);

  var hits: i64 = 0;
  var i: i64 = 0;
  while (i < 16) {
    let lo: Coord<3> = [i, 0, 0];
    let q: Iter<Cell> = range(lattice, lo, lo);
    var n: i64 = 0;
    for e in q {
      n = n + 1;
    }
    hits = hits + n;
    i = i + 1;
  }
  print(hits);
  return 0;
}
