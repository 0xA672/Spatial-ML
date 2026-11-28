#!/usr/bin/env python3
"""A clang-compatible drop-in for machines that have LLVM but no clang CLI.

`smlc --llvm-cc "python3 tools/llvm_cc.py"` lowers the compiler-emitted .ll
file with LLVM in-process (via llvmlite), emits a native object, then links it
with the C runtime using gcc. On a normal machine simply omit --llvm-cc and
the driver calls clang directly.

Usage (same shape as the driver's link command):
  python3 tools/llvm_cc.py -O2 -no-pie -Wno-override-module \
      -o out.elf input.ll runtime1.c runtime2.c -I<dir> -lm

Requires: llvmlite (which bundles LLVM), gcc.
"""

import os
import subprocess
import sys
import tempfile

OPT_MAP = {"0": 0, "1": 1, "2": 2, "3": 3, "s": 2, "z": 2}


def main(argv):
    output = None
    ll_files = []
    cc_args = []
    opt = 2
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "-o" and i + 1 < len(argv):
            output = argv[i + 1]
            i += 2
            continue
        if a.startswith("-O"):
            opt = OPT_MAP.get(a[2:], 2)
            i += 1
            continue
        # Flags meaningful only to clang; gcc either rejects or ignores them.
        if a.startswith("-W") or a.startswith("-std=") or a == "-no-pie":
            i += 1
            continue
        if a.endswith(".ll"):
            ll_files.append(a)
            i += 1
            continue
        cc_args.append(a)
        i += 1

    if output is None or not ll_files:
        sys.stderr.write(
            "llvm_cc.py: expected -o <output> and at least one .ll input\n")
        return 2

    try:
        import llvmlite.binding as llvm
    except ImportError:
        sys.stderr.write(
            "llvm_cc.py: llvmlite is not installed; install clang instead and "
            "use `--llvm` without --llvm-cc\n")
        return 3

    # LLVM >= 20 (llvmlite 0.50) auto-initialises parsing, but native target
    # registration is still explicit and varies across versions.
    for name in ("initialize_native_target", "initialize_all_targets",
                 "initialize_all_asmprinters", "initialize_native_asmprinter"):
        fn = getattr(llvm, name, None)
        if fn is not None:
            try:
                fn()
            except Exception:
                pass

    try:
        target = llvm.Target.from_default_triple()
        tm = target.create_target_machine(opt=opt)
    except Exception as exc:
        sys.stderr.write("llvm_cc.py: cannot create target machine: %s\n" % exc)
        return 4

    with tempfile.TemporaryDirectory(prefix="smlc_llvm_") as tmp:
        objects = []
        for idx, path in enumerate(ll_files):
            with open(path, "r", encoding="utf-8") as f:
                text = f.read()
            try:
                module = llvm.parse_assembly(text)
                module.verify()
            except Exception as exc:
                sys.stderr.write("%s: invalid LLVM IR: %s\n" % (path, exc))
                return 5
            obj = os.path.join(tmp, "ll_%d.o" % idx)
            with open(obj, "wb") as f:
                f.write(tm.emit_object(module))
            objects.append(obj)

        link = ["gcc", "-no-pie", "-o", output] + cc_args + objects
        if "-lm" not in cc_args:
            link.append("-lm")
        sys.stderr.write("llvm_cc.py: " + " ".join(link) + "\n")
        return subprocess.call(link)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
