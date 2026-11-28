# Code Generation and the System V AMD64 ABI

This document specifies exactly how an SSA `Module` becomes a GNU `as` source
file and a native executable. All details below are implemented in
`src/back.cpp` / `include/smlc/back.hpp` and are observable with
`--emit-asm --keep-asm`.

---

## 1. Output shape

`emitX86_64(Module&)` returns a `CodegenResult` holding the complete assembly
text and a `CodegenStats` record. The emitted translation unit has four parts:

```
.section .rodata                # FP constants, emitted as raw IEEE-754 bits
.L_fpc_0:  .quad 0x3ff0000000000000
...
.data                           # space descriptors, string literals, Morton tables
sml_space_grid: .quad 0, 3, 32, 32, 8, 0, 0, 0, 0, 0, 88, 48
sml_qcodes_0:   .quad <sorted Morton keys>
...
.text                           # one block of code per function
.globl main                     # only exported functions get .globl
main:  ...
.section .note.GNU-stack,"",@progbits
```

Floating constants are stored with `hexBits()` as `.quad 0x...` rather than
decimal text, so bit-exact NaN/infinity values round-trip without locale or
rounding issues. `%f64` operands are loaded with `movsd` from these labels; a
small in-emitter cache keeps one label per unique IEEE bit pattern.

Data symbols (space descriptors, string literals, specialised Morton tables)
are **translation-unit private**: the emitter does not emit `.globl` for them.
Only functions whose declaration is marked `@` (e.g. `fn @main`) receive
`.globl`. They are still reachable from generated code via RIP-relative `lea`.

Globals are emitted in module order. `Space<N,E>` descriptors are 12 words:

```
word 0        runtime pointer (lazily initialised, 0 until first use)
word 1        ndim
words 2..9    dims[8]
word 10       entity_bytes
word 11       payload_offset
```

---

## 2. Register files

| Class | Allocatable pool | Scratch |
| --- | --- | --- |
| GPR | `rdi rsi r8 r9 rbx r12 r13 r14 r15` (9) | `rax rdx rcx r10 r11` |
| SSE | `xmm0 .. xmm13` (14) | `xmm14 xmm15` |

`rbp` is the frame pointer and `rsp` the stack pointer; neither is allocatable.
Under System V AMD64 there are no callee-saved XMM registers, so every SSE
allocation is caller-saved. In the GPR pool, indices `0..3`
(`rdi rsi r8 r9`) are caller-saved; `rbx r12 r13 r14 r15` are callee-saved and
are pushed in the prologue.

`regClassOf(Type*)` maps `f64` to SSE and everything else to GPR. Constants,
arguments, and instruction results are all tagged this way.

---

## 3. Frame layout

`allocateRegisters()` assigns a stack frame as follows (offsets are negative
from `rbp`):

```
             +--------------------------+  higher addresses
  rbp+16 ->  | caller's stack arg #7... |  (incoming, supplied by our caller)
  rbp+8  ->  | return address           |
  rbp    ->  | saved rbp                |
  rbp-8  ->  | pushed rbx               |  40-byte callee-saved save area
  ...        | pushed r12..r15         |  (NO home slot may live here)
  rbp-48 ->  | home[arg0]              |  every argument and every non-void
             | home[inst]              |  instruction result gets a home slot
             | ...                     |
             | Op::Slot objects        |  aggregates, sized by the slot immediate
             | staged argument temps   |  maxCallArgs * 8 bytes, at argTempBase
             | (alignment padding)     |
  rsp    ->  | outgoing stack args     |  maxStackArgs * 8 bytes, [rsp+0..]
             +--------------------------+  lower addresses
```

Every SSA value has a **home slot**, even when it also holds a physical
register, but `writeResult()` writes that home **only when the value has no
physical register** (or when it is spilled around a call). Register-resident
homes are therefore *not* kept up to date; an earlier version of this document
called this "spill everywhere", which the emitter never implemented. Callers
must not read a home as a general-purpose copy of a register value.

The prologue pushes `rbp` plus five callee-saved GPRs (40 bytes). The offset
counter therefore starts at **40**, so the first home is at `[rbp-48]`. With
the old `off = 0` layout the first five homes aliased the saved registers and
every function returned with a corrupted `rbx`; `tests/abi/callee_saved.S` now
guards this.

Stack-passed arguments are written at `[rsp+0]`, `[rsp+8]`, … at the call
site. That region is reserved **below all staged temps**: if the two areas
overlap, writing stack argument #7 can clobber the temp for argument #12 before
it is read. `maxStackArgs` is the maximum number of stack-passed arguments over
all `Op::Call` instructions in the function.

`rbp` is 16-byte aligned on entry, and the pushes consume 40 bytes
(40 % 16 = 8), so

```
aligned = ceil((off + 8 * maxStackArgs) / 16) * 16
frameSize = aligned - 40
```

keeps `rsp` 16-byte aligned at every `call` site.

---

## 4. Linear-scan allocation (Poletto & Sarkar, 1999)

1. **Linearize** the function and derive each instruction's `order`.
2. **Pin** every value participating in a `phi` (the phi result and all its
   operands) to its home slot; these values are excluded from register
   allocation. This is what makes out-of-SSA translation provably safe: there
   can be no register-location cycles across a CFG edge.
3. **Build one conservative interval** `[order, max(lastUse, order+1)]` per
   non-void, non-pinned result. Because all pinned values are excluded, loops
   with live holes never occur in the allocatable set.
4. **Scan** the GPR and SSE pools independently, sorted by interval start.
   Expired intervals release their registers; when the pool is empty, spill the
   active interval with the furthest end (or spill the new one if it does not
   outlive the victim).

`RegAllocResult` exposes `phys`, `home`, `slotOffset`, `frameSize`, `spills`,
`argTempBase`, `maxCallArgs`, and `maxStackArgs`. Both call-arity figures are
**recomputed by scanning every `Op::Call` in the function**, not read from
`Function::maxCallArgs`: the inliner clones call instructions through
`Region::make` and does not update that bookkeeping field, so trusting it
could under-size the frame after inlining. `--stats` reports `spilled values` and
`max frame bytes`; note that pinned phis and arguments are counted as spills
for reporting purposes even though they are deterministic, not cache misses.

---

## 5. Out-of-SSA: parallel copies on edges

Phi nodes have no machine equivalent. `emitPhiCopies(bb)` runs at the end of
each predecessor block and emits the copies for the successor's phis. Because
phi values and their operands are pinned to distinct home slots, the copy set
is trivially parallel: every source is a memory location or a constant, never
another destination register. No cycle-breaking temporary is required.

```
# predecessor end
  mov -24(%rbp), %rax        # incoming value
  mov %rax, -40(%rbp)        # successor phi home
  jmp .L_for_cond
```

The number of emitted copies is reported as `phi copies` in `--stats`.

---

## 6. Calling convention

The compiler follows **System V AMD64** for all calls, both to the C runtime and
between Spatial-ML functions.

- **Integer / pointer / handle / bool / str** arguments: `rdi rsi rdx rcx r8
  r9` (6 registers). Further arguments go on the stack.
- **f64** arguments: `xmm0 .. xmm7`, counted independently of GPR arguments.
  f64 arguments beyond `xmm7` also go on the stack (they used to be dropped
  entirely).
- **Stack slots are numbered by a single counter over arguments in original
  order**, shared by both register classes: slot 0 at `[rsp+0]`, slot 1 at
  `[rsp+8]`, etc. The callee reads them from `[rbp+16 + 8*slot]`. Register
  exhaustion in GPR and SSE is tracked by separate `gi`/`si` counters, but
  stack-slot assignment must not be.
- **Aggregates** (`Coord`, `Tensor`, entity records) are always passed **by
  pointer** — the address of the frame slot is the argument.
- **Aggregate returns** use a hidden `sret` pointer prepended as argument 0 in
  `rdi`; all user-declared parameters shift by one. `IRGenerator` marks such
  functions with `hasSret` and creates the extra `Argument`. At `Ret` the
  emitter moves that pointer into `rax`, as SysV requires for C/foreign
  callers (generated callers themselves ignore `rax`).
- **Scalar returns**: `i64`/`bool`/`str`/`Handle` in `rax`, `f64` in `xmm0`.
- The stack is 16-byte aligned before every `call`.
- `tests/repro/call12.sml` (12 integer parameters) and `fargs9.sml` (9 f64
  parameters) exercise both overflow paths at all five optimisation levels.

### Caller-saved save/restore

`emitCall()` saves all live caller-saved physical registers to their home
slots, then **stages every argument** into the frame's argument temp area
**before** writing any ABI register. It materialises GPR/SSE registers and
stack slots from those temps, executes `call`, restores the live caller-saved
registers, and finally writes the return value to the result's home. Staging
first is essential: a later argument's `prep()` can clobber a scratch register
that an earlier argument's value already occupies. The staged temps live
strictly above the reserved outgoing-argument area, so stack-slot stores can
never overwrite a temp that has not yet been read.

The callee-saved registers pushed in the prologue survive the call unchanged.

### External runtime symbols

Generated code calls these symbols from `runtime/sml_runtime.h`:

```
sml_print_i64 / sml_print_f64 / sml_print_str / sml_print_nl
sml_dist / sml_dot / sml_sum
sml_entity_alloc / sml_space_at / sml_entity_field
sml_query_radius / sml_query_range / sml_query_knn / sml_query_codes
sml_iter_next / sml_iter_handle / sml_iter_free
sml_space_stats / sml_runtime_report / sml_cycle_count
```

libm functions (`sqrt exp sin cos log pow floor fabs`) are linked from the host
`libm`; `min`/`max` do not call out — they lower to `select`.

---

## 7. Instruction selection summary

| IR | x86-64 |
| --- | --- |
| `Add Sub Mul` (i64) | `addq subq imulq` |
| `Div Rem` | `cqo` + `idivq`, quotient in `rax`, remainder in `rdx` |
| `Shl Shr` | `shlq sarq` with `cl` |
| `And Or Xor Not Neg` | `andq orq xorq notq negq` |
| `FAdd FSub FMul FDiv` | `addsd subsd mulsd divsd` |
| `I2F F2I` | `cvtsi2sd` / `cvttsd2si` |
| `ICmp*` | `cmpq` + `setcc` + `movzbq` |
| `FCmp*` | `ucomisd` + `setcc` (with operand order normalized for NaN-safe `<`/`>`) |
| `Select` | `cmp` + `cmov` (GPR) or branchless blend (SSE) |
| `Load Store` | `movq` / `movsd` from `-off(%rbp)` or a computed address |
| `GEP` | `lea` with scaled index (or folded into the addressing mode) |
| `Copy` | word-wise `mov` loop using a scratch register |
| `Br CondBr Ret` | `jmp` / `test` + `jne` / `jmp .L_epilogue` |
| `Phi` | home-slot copies on predecessor edges |

`prep(v, cls, scratch)` returns a register or memory operand containing `v`,
spilling/reloading via the home slot when necessary. `writeResult()` writes the
result back to the home slot when the value has no physical register.

---

## 8. Linking

`src/driver.cpp` writes the assembly, then invokes the host toolchain:

```
gcc -no-pie -O2 -std=c11 -o <exe> <asm>.s <runtime inputs> \
    -I<runtime dir> -lm
```

`<runtime inputs>` defaults to the two C sources
`runtime/sml_region.c runtime/sml_space.c`, compiled from source on each
invocation. If the environment variable `SML_RUNTIME_OBJS` is set to a
whitespace-separated list of existing `.o` files, the driver links those
objects instead. `tests/run_tests.sh` precompiles the runtime once into its
temp directory and exports this variable, which keeps the 95-case suite fast;
the driver falls back to the `.c` sources whenever the variable is unset,
malformed, or points at missing files, so normal CLI use is unchanged. Callers
who set it are responsible for rebuilding the objects after any runtime source
change.

`-no-pie` keeps global symbol references (`sml_space_grid`, Morton tables,
string literals) as simple RIP-relative or absolute relocations, avoiding GOT
indirection for compiler-emitted data. The Makefile builds standalone objects
with `-std=c11 -O2 -Wall -Wextra -Wpedantic` for embedding into hand-written
harnesses. `runProgram()` optionally executes the result and captures stdout
for `--run`. Under `--run`, `smlc` returns the **program's** exit status,
separately from the compilation status.

### 8.1 Optional LLVM backend

`src/llvmir.cpp` emits a complete textual LLVM IR translation unit from the
same optimised SSA `Module`. It has **zero link-time dependency on the LLVM
SDK**: the compiler only produces text.

```bash
smlc --emit-llvm -O2 -o program.ll program.sml   # no LLVM needed here
smlc --llvm -O2 -o program program.sml           # needs clang on PATH
smlc --llvm --llvm-cc "python3 tools/llvm_cc.py" -o program program.sml
```

| Flag | Meaning |
| --- | --- |
| `--emit-llvm` | emit `<input>.ll` (or `-o <path>.ll`) and stop; no toolchain invoked |
| `--llvm` | compile the `.ll` through `clang` plus the C runtime |
| `--llvm-opt <flag>` | optimisation flag for clang, default `-O2` |
| `--llvm-cc <path>` | compiler used to lower `.ll`, default `clang` |
| `--llvm-typed-pointers` | emit `i8*` instead of opaque `ptr` (LLVM ≤ 14) |

`tools/llvm_cc.py` is a clang-compatible shim for machines that ship LLVM
bindings (llvmlite) but no `clang` CLI: it parses/verifies the `.ll` in-process,
emits a native object with LLVM's target machine, and links with gcc.
`tests/llvm_ir_check.sh` validates the IR of every example with `llvm-as` or
llvmlite when either is available.

Emission details:

- All pointers are opaque `ptr` by default. Every `Op::Slot` is hoisted into
  the entry block as `alloca i8, i64 <size>` (an alloca left in a loop body
  would allocate on every iteration).
- `Copy` expands to word-sized `load`/`store` pairs, avoiding a dependency on
  the differently-mangled `llvm.memcpy` intrinsic across LLVM versions.
- External callees are declared once from their first typed call site.
- Aggregate `sret` returns copy through argument 0 and `ret void`.
- `tests/run_tests.sh` round-trips `examples/hello.sml` through LLVM's own
  code generator and compares stdout against the native golden file.

**Known semantic difference.** LLVM `fptosi` is poison for NaN /
out-of-range values, while the native backend's `cvttsd2si` yields
`INT64_MIN`. The optimiser now refuses to constant-fold such `F2I` values,
but programs that deliberately execute a non-finite `f2i` may differ between
the two backends.

---

## 9. Worked example

For `examples/hello.sml` at `-O0`, `--stats` reports:

```
codegen: 45 machine ops, 6 calls, 0 phi copies, 408 max frame bytes,
         0 spilled values, 3 FP constants, 1 globals
```

One global (`sml_space_grid`), three `.rodata` FP constants, six calls
(three `alloc`/`at`-family operations, one `dot`, three `print`), and no phi
copies because the function is straight-line. `408` bytes covers the home
slots for all SSA values, the aggregate `Slot` objects for the two `Coord<3>`
and one `Tensor<f64,4>`, and the argument staging area, rounded to 16-byte
alignment.

At `-O3` on `examples/attention.sml`, the same report shows `12 phi copies`
and `17 spilled values`, reflecting the three loops (`for`, `while`, `for`)
with pinned induction variables and the loop-carried `f64` accumulator. The
counts are intentionally visible so the cost of the conservative allocator can
be evaluated rather than hidden.
