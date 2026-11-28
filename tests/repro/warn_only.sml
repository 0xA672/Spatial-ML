// F17: Sema emits a "module does not declare a 'main' function" WARNING.
// Without -Werror this must compile and the warning must be visible; with
// -Werror it must fail. Note: the linker will complain about a missing main,
// so this case is exercised with --emit-llvm (no toolchain invoked).
fn helper(x: i64) -> i64 {
  return x + 1;
}
