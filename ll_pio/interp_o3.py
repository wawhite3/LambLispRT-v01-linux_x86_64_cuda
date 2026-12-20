# Copyright 2026 by Frobenius Norm LLC 2026-12-16
# [P335] Compile the interpreter's own files at -O3 in an env whose image only fits at -O2.  Named by
# the env's "extra_scripts" in boards.json; a package does not carry it, since these files ship
# compiled, in liblamblisp.a.
Import("env")

def o3(env, node):
    e = env.Clone()
    e.Replace(CCFLAGS=[f for f in e["CCFLAGS"] if f not in ("-O2", "-O3", "-Os")] + ["-O3"])
    return e.Object(node)

for f in ("lamb", "dict", "mem", "cell"):
    env.AddBuildMiddleware(o3, "*ll_vm_%s.cpp" % f)
