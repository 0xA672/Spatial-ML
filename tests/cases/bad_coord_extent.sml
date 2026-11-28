// EXPECT: Coord extent must not exceed 8
fn @main() -> i64 {
  let c: Coord<9> = [1, 2, 3, 4, 5, 6, 7, 8, 9];
  return 0;
}
