// Control-flow coverage: if/else, break/continue, short-circuit boolean
// operators, recursion, string printing, and implicit integer promotion.

fn fib(n: i64) -> i64 {
  if (n < 2) {
    return n;
  } else {
    return fib(n - 1) + fib(n - 2);
  }
}

fn classify(n: i64) -> i64 {
  if (n == 0) {
    return 0;
  } else {
    if (n > 100) {
      return 2;
    } else {
      return 1;
    }
  }
}

fn @main() -> i64 {
  print("Spatial-ML control flow");

  var i: i64 = 0;
  var hits: i64 = 0;
  while (i < 20) {
    i = i + 1;
    if (i == 3) {
      continue;
    }
    if (i == 7) {
      break;
    }
    if (i > 2 && i < 6 || i == 6) {
      hits = hits + 1;
    }
  }
  print(i);        // 7
  print(hits);     // 3 (4,5,6)

  print(fib(12));        // 144
  print(classify(0));    // 0
  print(classify(7));    // 1
  print(classify(500));  // 2

  let t: bool = true;
  let f: bool = false;
  if (t && !f) {
    print("short-circuit ok");
  }
  let z: f64 = 2;
  print(z);        // implicit i64 -> f64
  return 0;
}
