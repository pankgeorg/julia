# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# generate.py LARGE CONTROL [KIND]: two methods of LARGE and CONTROL blocks,
# and a caller of the large one.
# KIND try (default): each block a guarded try/catch around dynamic calls.
# Compiled without inference, such a method's body grows with the square of its
# try blocks: every call in it stores the values that live across any of its
# handlers.
# KIND nested: each block a guarded pair of nested handlers; a local assigned
# before the inner call, which may throw, is read in the inner catch, which
# may rethrow, and the outer catch reads the local again.
# KIND straight: each block one dynamic call that does not throw, so the
# method is a single long basic block.

import sys

KINDS = {"try": 0, "nested": 1, "straight": 2}


def block(k, kind):
    if kind == "straight":
        if k % 5 != 0:
            print(f"    r = f(r, ({k}, x, a, b, \"block\"))")
        return
    print(f"    if f(x, {k})")
    if kind == "try":
        print("        try")
        print(f"            r = f(r, ({k}, x, a, b, \"block\"))")
        print("        catch err")
        print(f"            r = f(err, {k})")
        print("        end")
    else:
        print("        v = 0")
        print("        try")
        print(f"            v = {k}")
        print("            try")
        print(f"                v = f(v, ({k}, x, a, b, \"block\"))")
        print("            catch err")
        print(f"                v = f(err, {k}) + v")
        if k % 3 == 0:
            print("                rethrow()")
        print("            end")
        print("        catch")
        print("            v = v + 7")
        print("        end")
        print("        r = r + v")
    print("    end")


def method(name, blocks, kind):
    print(f"function {name}(f, x, a, b)")
    print("    r = 0")
    for k in range(1, blocks + 1):
        block(k, kind)
    print("    return r")
    print("end")
    print(f"const {name}_blocks = {blocks}")
    print(f"const {name}_kind = {KINDS[kind]}")


kind = sys.argv[3] if len(sys.argv) > 3 else "try"
assert kind in KINDS
method("body_limit_large", int(sys.argv[1]), kind)
method("body_limit_control", int(sys.argv[2]), kind)
print("body_limit_caller(f, x, a, b) = body_limit_large(f, x, a, b) + 1")
