# Spatial-ML Language Specification

**Version 1.0** · All normative text in this document is English.

Spatial-ML is a statically typed, expression-oriented systems language. Its
defining abstraction is that **memory is a spatial coordinate system**: a
`space` declaration binds an N-dimensional integer lattice to a nominal
`entity` record type, and allocation/queries are performed in coordinates
rather than in byte addresses.

---

## 1. Lexical structure

```
program      := (spaceDecl | entityDecl | fnDecl)* EOI
whitespace   := ' ' | '\t' | '\r' | '\n'
lineComment  := '//' (~'\n')*
blockComment := '/*' (~'*/')* '*/'
identifier   := [A-Za-z_][A-Za-z0-9_]*
intLiteral   := [0-9]+
floatLiteral := [0-9]+ '.' [0-9]+ ([eE][+-]?[0-9]+)?
             |  [0-9]+ [eE][+-]?[0-9]+
stringLiteral:= '"' (escape | ~['"','\\'])* '"'
escape       := '\\' ('n' | 't' | 'r' | '0' | '\\' | '"')
```

Keywords: `fn entity space let var if else while for in break continue
return true false i64 f64 bool str void Coord Tensor Handle Space`.

`Iter` is a context-sensitive type constructor spelled with a plain
identifier, so `Iter` remains legal as an entity or variable name elsewhere.

Numeric literals are decimal. Integer literals are `i64`; floating literals
are `f64`. There are no hexadecimal, character, or raw-string literals.

---

## 2. Grammar

```
module        := (entityDecl | spaceDecl | fnDecl)*

entityDecl    := 'entity' IDENT '{' fieldDecl* '}'
fieldDecl     := IDENT ':' type ';'

spaceDecl     := 'space' IDENT ':' 'Space' '<' extent ',' IDENT '>'
                 '=' '[' extentList ']' ';'
extentList    := intLiteral (',' intLiteral)*
extent        := intLiteral

fnDecl        := 'fn' ['@'] IDENT '(' paramList? ')' '->' type block
paramList     := param (',' param)*
param         := IDENT ':' type

type          := scalarType | 'Coord' '<' extent '>'
              | 'Tensor' '<' ('f64' | 'i64') ',' extent '>'
              | 'Handle' '<' IDENT '>'
              | 'Space'  '<' extent ',' IDENT '>'
              | 'Iter'   '<' IDENT '>'
scalarType    := 'i64' | 'f64' | 'bool' | 'str' | 'void'

block         := '{' stmt* '}'

stmt          := letStmt | varStmt | ifStmt | whileStmt | forInStmt
              | 'break' ';' | 'continue' ';' | 'return' expr? ';'
              | assignStmt | exprStmt | block
letStmt       := 'let'  IDENT ':' type ('=' expr)? ';'
varStmt       := 'var'  IDENT ':' type ('=' expr)? ';'
ifStmt        := 'if' '(' expr ')' block ('else' (ifStmt | block))?
whileStmt     := 'while' '(' expr ')' block
forInStmt     := 'for' IDENT 'in' expr block
assignStmt    := lvalue '=' expr ';'
exprStmt      := expr ';'
lvalue        := IDENT | postfixExpr

expr          := binaryExpr
binaryExpr    := prefix (binop prefix)*           // Pratt, precedence below
prefix        := ('!' | '-' | '+') prefix | postfix
postfix       := primary ('[' expr ']' | '.' IDENT | '(' argList? ')')*
argList       := expr (',' expr)*
primary       := intLiteral | floatLiteral | stringLiteral
              | 'true' | 'false' | IDENT
              | '(' expr ')' | '[' (expr (',' expr)*)? ']'
binop         := '||' | '&&' | '==' | '!=' | '<' | '<=' | '>' | '>='
              | '+' | '-' | '*' | '/' | '%'
```

### Operator precedence (lowest to highest)

| Level | Operators | Associativity |
| --- | --- | --- |
| 1 | `||` | left |
| 2 | `&&` | left |
| 3 | `== !=` | left |
| 4 | `< <= > >=` | left |
| 5 | `+ -` | left |
| 6 | `* / %` | left |
| 7 | unary `! - +` | right |
| 8 | postfix `[] . ()` | left |

`&&` and `||` are short-circuiting; they are lowered to a conditional branch
plus a `phi` node, never to bitwise operations on evaluated operands.

---

## 3. Type system

| Type | Meaning | Representation |
| --- | --- | --- |
| `i64` | signed 64-bit integer | GPR / 8-byte stack slot |
| `f64` | IEEE-754 binary64 | SSE / 8-byte slot |
| `bool` | boolean, distinct from `i64` | 0/1 in a GPR |
| `str` | immutable, NUL-terminated string | address of `.rodata`/`.data` symbol |
| `void` | no value | statement/return only |
| `Coord<N>` | N × `i64` coordinate, `1 ≤ N ≤ 8` | N × 8 bytes in memory |
| `Tensor<T,N>` | N × `T` vector, `T ∈ {i64,f64}` | N × 8 bytes in memory |
| `Space<N,E>` | compile-time descriptor of an N-D lattice of `E` | global symbol handle |
| `Handle<E>` | opaque entity id, `0` means vacant | `i64` |
| `Iter<E>` | spatial query cursor | opaque `i64` |
| `E` | nominal entity record type | never a first-class value |

### Typing rules

- **Nominal types.** `Handle<E>`, `Iter<E>`, `Space<N,E>`, and entity records
  are identified by name. Two handles to different entities are incompatible.
- **Aggregate memory.** `Coord` and `Tensor` are never SSA registers. Their IR
  value is the address of a frame slot. Aggregate parameters are passed by
  pointer; aggregate returns use a hidden `sret` pointer.
- **Implicit promotion.** `i64 → f64` is inserted automatically for
  declarations, assignments, return values, call arguments, and aggregate
  elements. An all-integer aggregate literal is inferred as `Coord<N>` and may
  initialize `Tensor<f64,N>` (element-wise promotion). No narrowing conversion
  is implicit; use `f2i`.
  At every coercion site Sema records the *expected* type on an aggregate
  literal, and IR lowering respects that annotation, so promotion works in
  call arguments, assignments and returns — not only in `let`/`var`
  initializers. `tests/repro/agg_promote.sml` asserts all four contexts.
- **Numeric binary operators** require both operands numeric; if either is
  `f64`, both are promoted and the result is `f64`. Comparisons return `bool`.
  `&&`/`||` require `bool`.
- **Aggregate literals** must be non-empty, homogeneous up to `i64→f64`
  promotion, and their extent must match the declared type.
- **Indexing** `a[i]` requires an aggregate base and an `i64` index; the result
  is the element type (`i64` for `Coord`, `T` for `Tensor`).
- **Field access** `h.f` requires `Handle<E>` and a field declared in `E`.
- **`for ... in`** requires an `Iter<E>`; the loop variable is an immutable
  `Handle<E>` scoped to the loop body.
- **`break`/`continue`** are only legal inside loops.
- **Definite return.** Every non-`void` function must return on all paths. An
  `if` without `else` does not by itself establish a return; a trailing
  `return` does.
- **Mutability.** `let` bindings are immutable; `var` bindings are assignable.
  Assigning to a `let` binding is an error.

### Entity layout

An `entity` must begin with `at: Coord<N>` and `ext: Coord<N>` of equal `N`;
the remaining fields are the payload. Fields are laid out sequentially with
8-byte alignment. The runtime stores a byte-exact copy of this record. The
first `2N` words are the anchor and extent; the payload begins at
`payload_offset`. Entity `byteSize` is emitted into the space descriptor.

---

## 4. Declarations and scope

- `entity` and `space` declarations are module-level and may appear in any
  order (two-pass semantic analysis).
- `fn` declarations are module-level; a function may call a function declared
  later. `@` marks external linkage (required for `main`).
- Blocks introduce lexical scopes. Shadowing an outer binding is allowed;
  redeclaring a name in the same scope is an error.
- `space` names are bound in a global scope visible inside every function.

A `space` declaration emits a 12-word descriptor:

```
word 0        runtime pointer (lazily initialised, 0 until first use)
word 1        ndim
words 2..9    dims[8]
word 10       entity_bytes
word 11       payload_offset
```

---

## 5. Statements

| Statement | Semantics |
| --- | --- |
| `let x: T = e;` | Immutable binding; `e` is coerced to `T`. |
| `var x: T = e;` | Mutable binding. Without an initializer, zero. |
| `x = e;` | Assignment to a `var`, aggregate element, or entity field. |
| `if (c) B else C` | `c` must be `bool`. |
| `while (c) B` | Pre-test loop; `continue` targets the condition block. |
| `for x in it B` | Calls `sml_iter_next`/`sml_iter_handle` until exhausted, then `sml_iter_free`. |
| `break; continue;` | Edge to loop exit / loop header. |
| `return e;` | Coerces `e` to the return type; aggregate returns copy through `sret`. |
| `e;` | Expression statement; value discarded (calls retain side effects). |

Expressions are evaluated left to right except for short-circuit operators,
whose right operand is evaluated conditionally. Function argument evaluation
order is left to right and is staged into frame temporaries before ABI
registers are written.

---

## 6. Builtins

All builtins are resolved by name after user functions; there is no namespace
mechanism. Arity and types are checked statically.

### I/O

| Name | Signature | Effect |
| --- | --- | --- |
| `print` | `(i64 \| f64 \| bool \| str \| Handle<E>) -> void` | One line to stdout. |

### Numeric

| Name | Signature | Notes |
| --- | --- | --- |
| `sqrt exp fabs sin cos log floor` | `(numeric) -> f64` | libm; operand promoted to `f64`. |
| `min max pow` | `(numeric, numeric) -> f64` | `min/max` lower to `select`, `pow` to libm. |
| `i2f` | `(i64) -> f64` | `cvtsi2sd`. |
| `f2i` | `(f64) -> i64` | `cvttsd2si` (truncation). |
| `dist` | `(Coord<N>, Coord<N>) -> f64` | Euclidean distance; extents must match. |
| `dot` | `(Tensor<T,N>, Tensor<T,N>) -> f64` | Dot product; extents must match. |
| `sum` | `(Tensor<T,N>) -> f64` | Sum of elements. |

### Spatial

| Name | Signature | Notes |
| --- | --- | --- |
| `alloc` | `(Space<N,E>, Coord<N>, Coord<N>, payload...) -> Handle<E>` | Validates the whole footprint, rejects overlap, returns `0` on failure. |
| `at` | `(Space<N,E>, Coord<N>) -> Handle<E>` | O(1) coordinate lookup; `0` if vacant. |
| `range` | `(Space<N,E>, Coord<N>, Coord<N>) -> Iter<E>` | Entities whose footprint intersects the closed box. |
| `radius` | `(Space<N,E>, Coord<N>, numeric) -> Iter<E>` | Entities with any occupied cell inside the ball. |
| `knn` | `(Space<N,E>, Coord<N>, i64) -> Iter<E>` | k nearest entities by minimum cell distance. |

`alloc` expects exactly one argument per entity payload field, in declaration
order. All spatial builtins take the `space` handle as their first argument.

Queries capture a **snapshot at the call site** on the unspecialized path.
The specialized Morton path (`sml_query_codes`) resolves geometry at compile
time and reads the dense directory lazily during iteration; programs should
therefore issue queries after the allocations they intend to observe.

---

## 7. Memory and runtime model

```
generated code                     runtime
──────────────                     ───────
space descriptor  ───────────▶    dense directory : coordinate -> handle
frame slots (aggregates)           region allocator : byte-exact entity records
handles (i64)                     Morton-sorted entity order + MBR blocks
iterators (i64)                   kd-tree over entity MBRs for kNN
```

A coordinate `(c0..cN-1)` maps to a linear index by row-major strides:
`idx = Σ ci * stride_i`, with `stride_{N-1} = 1`. Point lookup is `O(1)`.
Range and radius queries prune whole MBR blocks before testing individual
entities. Constant queries are decomposed at compile time into a sorted array
of Morton (Z-order) keys.

### Dimension and cell limits

A declaration is accepted only when `1 ≤ ndim ≤ 8`, every `dims[d] ≤ 2^24`,
and `∏ dims[d] ≤ 2^24` cells (128 MiB of dense directory). This single product
limit is shared by Sema, IR descriptor emission, the specialisation pass and
`runtime/sml_space.c`; stride and product arithmetic is checked for overflow.
The Morton anchor used for entity ordering is a 64-bit interleaved key holding
`floor(64/ndim)` bits per dimension (21 bits at 3-D, 16 at 4-D, 8 at 8-D).
It is only an *ordering hint*: large coordinates are still legal and all
runtime queries remain correct. Compile-time specialisation, however, must
decline whenever a query coordinate exceeds that budget, otherwise the key
would decode to a different cell. `--force-spatial-specialize` bypasses the
profitability gate but never this soundness gate
(`tests/repro/ndim4.sml` covers the 4-D case).

Handles are opaque and never dereferenced by the program; `h.field` is compiled
to `sml_entity_field(h, byte_offset)`. There is no user-visible pointer type,
no pointer arithmetic, and no manual free. Entity records are reclaimed in bulk
with the runtime region at process exit.

---

## 8. Undefined / rejected behaviour

The following are compile-time errors, not runtime failures: out-of-range
coordinate extents (`N > 8`, `dims` outside `[1, 2^24]`, or a cell product
above `2^24`), dimension mismatch, unknown entity/space/function, duplicate
declarations, bad arity, type mismatch, assignment to an immutable binding,
`break`/`continue` outside a loop, missing return, indexing a scalar, and
field access on a non-handle.

The following are runtime-checked and return a neutral value rather than
trapping: `alloc` with an overlapping or out-of-bounds footprint (returns
handle `0`), `at` on a vacant cell (returns `0`), a negative radius
(empty iterator), `knn` with `k ≤ 0` (empty iterator), and `knn` with `k`
larger than the entity count (clamped to the count).

Integer division by zero is not guarded (x86 `idiv` behaviour applies).
Signed overflow wraps as two's complement. Floating-point behaviour follows
IEEE-754 binary64 with SSE2 and the host libm.
