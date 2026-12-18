#!/usr/bin/env python3
"""Generates the Insty test corpus (tests/corpus/generated/).

Every generated program checks itself: `main` returns 42 when every check
holds, otherwise 1 + (index of the first failing check % 40), which stays
inside WASI's exit-status range. Expected values come from small oracles in
this file that model the language's semantics (C-like integer promotion and
wrapping, IEEE-754 floats, ...), never from the compiler, so a check failing on
one target and passing on another is a real disagreement to look into.

The generator is deterministic: the same seed writes byte-identical files.

    python tests/corpus/gen.py            # regenerate everything
    python tests/corpus/gen.py --only ctrl --count 5 --out /tmp/x
"""

import argparse
import math
import os
import random
import struct
import sys
from decimal import Decimal

U64 = (1 << 64) - 1

INT_TYPES = {
    "i8": (8, True), "i16": (16, True), "i32": (32, True), "i64": (64, True),
    "u8": (8, False), "u16": (16, False), "u32": (32, False), "u64": (64, False),
}


def wrap(v, bits, signed):
    v &= (1 << bits) - 1
    if signed and v >> (bits - 1):
        v -= 1 << bits
    return v


def hexu(v):
    return "0x%016x" % (v & U64)


def lit(v, signed=True):
    """An integer literal that means `v` (negative ones via `0 - n`)."""
    if v >= 0:
        return str(v)
    if v == -(1 << 63):
        return "(0 - 9223372036854775807 - 1)"
    if v == -(1 << 31):
        return "(0 - 2147483647 - 1)"
    return "(0 - %d)" % (-v)


def tdiv(a, b):
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q


def tmod(a, b):
    return a - tdiv(a, b) * b


def edge_values(bits, signed):
    if signed:
        lo, hi = -(1 << (bits - 1)), (1 << (bits - 1)) - 1
    else:
        lo, hi = 0, (1 << bits) - 1
    return [lo, hi, 0, 1, wrap(-1, bits, signed), lo + 1, hi - 1, 2, 7, 100]


def rand_value(rng, bits, signed):
    r = rng.random()
    if r < 0.25:
        return rng.choice(edge_values(bits, signed))
    if r < 0.5:
        return wrap(rng.randint(-300, 300), bits, signed)
    return wrap(rng.getrandbits(bits), bits, signed)


class Checks:
    """Accumulates the body of `main`: one numbered check per comparison."""

    def __init__(self):
        self.lines = []
        self.n = 0

    def fail(self, cond):
        self.lines.append("    if %s { return %d }" % (cond, 1 + self.n % 40))
        self.n += 1

    def raw(self, line):
        self.lines.append(line)


def program(header, decls, checks, imports=()):
    out = ["module main", ""]
    if not any(line.startswith("flags:") for line in header):
        # The programs hash with wrapping arithmetic.
        header = list(header) + ["Hashes wrap, so overflow checks are off:",
                                 "flags: --no-overflow-check"]
    for line in header:
        out.append("// " + line)
    if header:
        out.append("")
    for imp in imports:
        out.append("import " + imp)
    if imports:
        out.append("")
    out.extend(decls)
    out.append("fun main() -> i32 {")
    out.extend(checks.lines)
    out.append("    return 42")
    out.append("}")
    out.append("")
    return "\n".join(out), checks.n


# ---------------------------------------------------------------------------
# intexpr: random expression trees over every integer type
# ---------------------------------------------------------------------------

class IntExpr:
    """Expressions in the promoted type P of a parameter type T."""

    def __init__(self, rng, tname):
        self.rng = rng
        self.t = tname
        bits, signed = INT_TYPES[tname]
        # Operands of one type compute in that type (wrapping); a literal that
        # fits takes the other operand's type. There is no C-style promotion.
        self.pbits, self.psigned, self.p = bits, signed, tname
        self.litmax = 127 if (bits == 8 and signed) else 200

    def w(self, v):
        return wrap(v, self.pbits, self.psigned)

    def gen(self, depth):
        rng = self.rng
        if depth == 0 or rng.random() < 0.2:
            if rng.random() < 0.75:
                return ("var", rng.choice("abcd"))
            return ("lit", rng.randint(0, self.litmax))
        op = rng.choice(["+", "-", "*", "&", "|", "^", "/", "%", "<<", ">>",
                         "neg", "not", "+", "-", "*"])
        if op in ("neg", "not"):
            return (op, self.gen(depth - 1))
        if op in ("/", "%") and self.psigned and rng.random() < 0.3:
            return (op + "n", self.gen(depth - 1), self.gen(depth - 1))
        return (op, self.gen(depth - 1), self.gen(depth - 1))

    @staticmethod
    def hasvar(e):
        if e[0] == "var":
            return True
        if e[0] == "lit":
            return False
        return any(IntExpr.hasvar(x) for x in e[1:])

    def render(self, e, c=False):
        """`c`: a variable-free subtree, whose literals would type as i32, so
        they are written as cast<T>(n)."""
        k = e[0]
        if not c and not self.hasvar(e):
            c = True
        if k == "var":
            return e[1]
        if k == "lit":
            return "cast<%s>(%d)" % (self.t, e[1]) if c else str(e[1])
        if k == "neg":
            return "(0 - %s)" % self.render(e[1], c)
        if k == "not":
            if self.psigned:
                return "(%s ^ (0 - 1))" % self.render(e[1], c)
            return "(%s ^ %d)" % (self.render(e[1], c), (1 << self.pbits) - 1)
        if k in ("<<", ">>"):
            # A shift has its left operand's type, so a literal base is cast.
            a = self.render(e[1], c or not self.hasvar(e[1]))
            return "(%s %s (%s & %d))" % (a, k, self.render(e[2], c), self.pbits - 1)
        a, b = self.render(e[1], c), self.render(e[2], c)
        if k in ("/", "%"):
            return "(%s %s ((%s & 15) + 1))" % (a, k, b)
        if k in ("/n", "%n"):
            return "(%s %s (0 - ((%s & 15) + 2)))" % (a, k[0], b)
        return "(%s %s %s)" % (a, k, b)

    def ev(self, e, env):
        k = e[0]
        w = self.w
        if k == "var":
            return env[e[1]]
        if k == "lit":
            return e[1]
        if k == "neg":
            return w(-self.ev(e[1], env))
        if k == "not":
            return w(~self.ev(e[1], env))
        a, b = self.ev(e[1], env), self.ev(e[2], env)
        if k == "+": return w(a + b)
        if k == "-": return w(a - b)
        if k == "*": return w(a * b)
        if k == "&": return w(a & b)
        if k == "|": return w(a | b)
        if k == "^": return w(a ^ b)
        if k in ("/", "%"):
            d = w(b & 15) + 1
            return w(tdiv(a, d)) if k == "/" else w(tmod(a, d))
        if k in ("/n", "%n"):
            d = -(w(b & 15) + 2)
            return w(tdiv(a, d)) if k == "/n" else w(tmod(a, d))
        if k == "<<":
            return w(a << (b & (self.pbits - 1)))
        if k == ">>":
            s = b & (self.pbits - 1)
            if self.psigned:
                return w(a >> s)
            return w((a & ((1 << self.pbits) - 1)) >> s)
        raise ValueError(k)


CMP = {"<": lambda a, b: a < b, "<=": lambda a, b: a <= b, ">": lambda a, b: a > b,
       ">=": lambda a, b: a >= b, "==": lambda a, b: a == b, "!=": lambda a, b: a != b}


def gen_intexpr(rng, idx):
    decls, checks = [], Checks()
    nfun = 24
    for i in range(nfun):
        t = rng.choice(list(INT_TYPES))
        bits, signed = INT_TYPES[t]
        g = IntExpr(rng, t)
        e1, e2, e3, e4 = (g.gen(rng.randint(1, 4)) for _ in range(4))
        cmp = rng.choice(list(CMP))
        body = [
            "    %s r = %s" % (g.p, g.render(e1)),
            "    if %s %s %s {" % (g.render(e2), cmp, g.render(e3)),
            "        r = r ^ %s" % g.render(e4),
            "    }",
            "    return cast<%s>(r)" % t,
        ]
        decls.append("fun e%d(%s a, %s b, %s c, %s d) -> %s {" % (i, t, t, t, t, t))
        decls.extend(body)
        decls.append("}")
        # The same body over constants: exercises constant folding/propagation.
        vals = {v: rand_value(rng, bits, signed) for v in "abcd"}
        decls.append("fun k%d() -> %s {" % (i, t))
        for v in "abcd":
            decls.append("    %s %s = %s" % (t, v, lit(vals[v])))
        decls.extend(body)
        decls.append("}")
        decls.append("")

        def expect(env):
            r = g.ev(e1, env)
            if CMP[cmp](g.ev(e2, env), g.ev(e3, env)):
                r = g.w(r ^ g.ev(e4, env))
            return wrap(r, bits, signed)

        for j in range(2):
            env = {v: rand_value(rng, bits, signed) for v in "abcd"}
            args = []
            for v in "abcd":
                h = "h%dN%d%s" % (i, j, v)
                checks.raw("    u64 %s = %s" % (h, hexu(env[v])))
                args.append("cast<%s>(%s)" % (t, h))
            checks.raw("    u64 x%dN%d = %s" % (i, j, hexu(expect(env))))
            checks.fail("e%d(%s) != cast<%s>(x%dN%d)" % (i, ", ".join(args), t, i, j))
        checks.raw("    u64 y%d = %s" % (i, hexu(expect(vals))))
        checks.fail("k%d() != cast<%s>(y%d)" % (i, t, i))
    return program(["Generated: integer expression trees over every width, at run",
                    "time (e*) and over constants (k*). They wrap, so overflow",
                    "checks are off:",
                    "flags: --no-overflow-check"], decls, checks)


# ---------------------------------------------------------------------------
# ctrl: random structured programs (loops, branches, calls, arrays)
# ---------------------------------------------------------------------------

class Break(Exception):
    pass


class Skip(Exception):
    pass


class Ctrl:
    W = 64

    def __init__(self, rng):
        self.rng = rng
        self.funcs = []    # (name, params, body, retexpr)
        self.uid = 0

    def fresh(self, p):
        self.uid += 1
        return "%s%d" % (p, self.uid)

    @staticmethod
    def w(v):
        return wrap(v, 64, True)

    # expressions: ("var", n) ("lit", v) ("bin", op, a, b) ("arr", e) ("call", f, [args]) ("tick", e)
    def expr(self, scope, depth):
        rng = self.rng
        if depth == 0 or rng.random() < 0.25:
            r = rng.random()
            if r < 0.7 and scope["vars"]:
                return ("var", rng.choice(scope["vars"]))
            if r < 0.8:
                return ("arr", ("lit", rng.randint(0, 7)))
            return ("lit", rng.choice([0, 1, 2, 3, 7, 100, 12345, -1, -5, 1 << 40]))
        r = rng.random()
        if r < 0.08 and scope["callable"]:
            f = rng.choice(scope["callable"])
            return ("call", f[0], [self.expr(scope, depth - 1) for _ in f[1]])
        if r < 0.13:
            return ("arr", self.expr(scope, depth - 1))
        op = rng.choice(["+", "-", "*", "&", "|", "^", "/", "%", "<<", ">>", "+", "-"])
        return ("bin", op, self.expr(scope, depth - 1), self.expr(scope, depth - 1))

    def cond(self, scope, depth):
        rng = self.rng
        r = rng.random()
        if depth > 0 and r < 0.15:
            return ("and", self.cond(scope, depth - 1), self.cond(scope, depth - 1))
        if depth > 0 and r < 0.3:
            return ("or", self.cond(scope, depth - 1), self.cond(scope, depth - 1))
        if depth > 0 and r < 0.37:
            return ("not", self.cond(scope, depth - 1))
        a = self.expr(scope, 2)
        if rng.random() < 0.3:
            a = ("tick", a)
        return ("cmp", rng.choice(list(CMP)), a, self.expr(scope, 2))

    def block(self, scope, depth, inloop, budget):
        stmts = []
        for _ in range(self.rng.randint(1, 4)):
            if budget[0] <= 0:
                break
            budget[0] -= 1
            stmts.append(self.stmt(scope, depth, inloop, budget))
        return stmts

    def stmt(self, scope, depth, inloop, budget):
        rng = self.rng
        r = rng.random()
        mutable = scope["mutable"]
        if depth > 0 and r < 0.15:
            return ("if", self.cond(scope, 2), self.block(scope, depth - 1, inloop, budget),
                    self.block(scope, depth - 1, inloop, budget) if rng.random() < 0.6 else [])
        if depth > 0 and r < 0.23:
            c = self.fresh("c")
            return ("while", c, rng.randint(0, 5), self.block(scope, depth - 1, True, budget))
        if depth > 0 and r < 0.31:
            k = self.fresh("k")
            a = rng.randint(-2, 3)
            inner = dict(scope, vars=scope["vars"] + [k])
            return ("for", k, a, a + rng.randint(0, 5), self.block(inner, depth - 1, True, budget))
        if depth > 0 and r < 0.36:
            c = self.fresh("c")
            return ("loop", c, rng.randint(0, 4), self.block(scope, depth - 1, True, budget))
        if depth > 0 and r < 0.40:
            return ("when", self.cond(scope, 2), self.block(scope, depth - 1, inloop, budget))
        if inloop and r < 0.45:
            return ("break", self.cond(scope, 1))
        if inloop and r < 0.50:
            return ("skip", self.cond(scope, 1))
        if r < 0.60:
            return ("aset", self.expr(scope, 2), self.expr(scope, 3))
        return ("assign", rng.choice(mutable), self.expr(scope, 3))

    def make_function(self, name, nparams, callable_):
        params = ["p%d" % i for i in range(nparams)]
        locs = ["v%d" % i for i in range(4)]
        scope = {"vars": params + locs, "mutable": locs, "callable": callable_}
        inits = [self.expr(dict(scope, vars=params, callable=[]), 2) for _ in locs]
        body = self.block(scope, 3, False, [14])
        ret = self.expr(scope, 2)
        self.funcs.append((name, params, locs, inits, body, ret))
        return (name, params)

    # --- rendering --------------------------------------------------------
    @staticmethod
    def dynamic(e):
        """Whether the expression involves anything but literals."""
        if e[0] == "lit":
            return False
        if e[0] == "bin":
            return Ctrl.dynamic(e[2]) or Ctrl.dynamic(e[3])
        return True

    def rx(self, e, constant=False):
        """`constant`: inside a variable-free subtree, whose literals would
        compute in i32; written as cast<i64>(n) so they compute in i64."""
        k = e[0]
        if k == "var":
            return "cast<i64>(%s)" % e[1] if e[1].startswith("k") else e[1]
        if k == "lit":
            if constant and -(1 << 31) <= e[1] < (1 << 31):
                return "cast<i64>(%s)" % lit(e[1])
            return lit(e[1])
        if k == "arr":
            return "arr[(%s & 7)]" % self.rx(e[1])
        if k == "call":
            return "%s(%s)" % (e[1], ", ".join(self.rx(a) for a in e[2]))
        if k == "tick":
            return "tick(%s)" % self.rx(e[1])
        c = constant or not self.dynamic(e)
        op, a, b = e[1], self.rx(e[2], c), self.rx(e[3], c)
        if op in ("/", "%"):
            return "(%s %s ((%s & 15) + 1))" % (a, op, b)
        if op in ("<<", ">>"):
            # A shift has its left operand's type: a literal base computes in i64.
            if e[2][0] == "lit":
                a = self.rx(e[2], True)
            return "(%s %s (%s & 63))" % (a, op, b)
        return "(%s %s %s)" % (a, op, b)

    def rc(self, c):
        k = c[0]
        if k == "and":
            return "(%s && %s)" % (self.rc(c[1]), self.rc(c[2]))
        if k == "or":
            return "(%s || %s)" % (self.rc(c[1]), self.rc(c[2]))
        if k == "not":
            return "!(%s)" % self.rc(c[1])
        return "(%s %s %s)" % (self.rx(c[2]), c[1], self.rx(c[3]))

    def rs(self, s, ind, out):
        p = "    " * ind
        k = s[0]
        if k == "assign":
            out.append("%s%s = %s" % (p, s[1], self.rx(s[2])))
        elif k == "aset":
            out.append("%sarr[(%s & 7)] = %s" % (p, self.rx(s[1]), self.rx(s[2])))
        elif k == "if":
            out.append("%sif %s {" % (p, self.rc(s[1])))
            for t in s[2]:
                self.rs(t, ind + 1, out)
            if s[3]:
                out.append("%s} else {" % p)
                for t in s[3]:
                    self.rs(t, ind + 1, out)
            out.append("%s}" % p)
        elif k == "when":
            out.append("%swhen %s {" % (p, self.rc(s[1])))
            for t in s[2]:
                self.rs(t, ind + 1, out)
            out.append("%s}" % p)
        elif k == "while":
            out.append("%si64 %s = 0" % (p, s[1]))
            out.append("%swhile %s < %d {" % (p, s[1], s[2]))
            out.append("%s    %s = %s + 1" % (p, s[1], s[1]))
            for t in s[3]:
                self.rs(t, ind + 1, out)
            out.append("%s}" % p)
        elif k == "loop":
            out.append("%si64 %s = 0" % (p, s[1]))
            out.append("%sloop {" % p)
            out.append("%s    %s = %s + 1" % (p, s[1], s[1]))
            out.append("%s    if %s > %d { break }" % (p, s[1], s[2]))
            for t in s[3]:
                self.rs(t, ind + 1, out)
            out.append("%s}" % p)
        elif k == "for":
            out.append("%sfor %s in %s..%s {" % (p, s[1], lit(s[2]), lit(s[3])))
            for t in s[4]:
                self.rs(t, ind + 1, out)
            out.append("%s}" % p)
        elif k == "break":
            out.append("%sif %s { break }" % (p, self.rc(s[1])))
        elif k == "skip":
            out.append("%sif %s { skip }" % (p, self.rc(s[1])))

    def render(self):
        out = ["i64 ticks = 0", "",
               "fun tick(i64 x) -> i64 {", "    ticks = ticks + 1", "    return x", "}", ""]
        for (name, params, locs, inits, body, ret) in self.funcs:
            out.append("fun %s(%s) -> i64 {" % (name, ", ".join("i64 " + q for q in params)))
            out.append("    i64[8] arr")
            for i in range(8):
                out.append("    arr[%d] = %d" % (i, (i * 37) % 11))
            for v, e in zip(locs, inits):
                out.append("    i64 %s = %s" % (v, self.rx(e)))
            for s in body:
                self.rs(s, 1, out)
            out.append("    return %s" % self.rx(ret))
            out.append("}")
            out.append("")
        return out

    # --- oracle -----------------------------------------------------------
    def call(self, name, args, st):
        f = next(f for f in self.funcs if f[0] == name)
        _, params, locs, inits, body, ret = f
        env = dict(zip(params, args))
        env["#arr"] = [(i * 37) % 11 for i in range(8)]
        for v, e in zip(locs, inits):
            env[v] = self.ex(e, env, st)
        for s in body:
            self.es(s, env, st)
        return self.ex(ret, env, st)

    def ex(self, e, env, st):
        k = e[0]
        w = self.w
        st["steps"] += 1
        if st["steps"] > 200000:
            raise OverflowError("too slow")
        if k == "var":
            return env[e[1]]
        if k == "lit":
            return e[1]
        if k == "arr":
            return env["#arr"][self.ex(e[1], env, st) & 7]
        if k == "call":
            return self.call(e[1], [self.ex(a, env, st) for a in e[2]], st)
        if k == "tick":
            v = self.ex(e[1], env, st)
            st["ticks"] += 1
            return v
        op = e[1]
        a = self.ex(e[2], env, st)
        b = self.ex(e[3], env, st)
        if op == "+": return w(a + b)
        if op == "-": return w(a - b)
        if op == "*": return w(a * b)
        if op == "&": return w(a & b)
        if op == "|": return w(a | b)
        if op == "^": return w(a ^ b)
        if op == "/": return w(tdiv(a, (b & 15) + 1))
        if op == "%": return w(tmod(a, (b & 15) + 1))
        if op == "<<": return w(a << (b & 63))
        if op == ">>": return w(a >> (b & 63))
        raise ValueError(op)

    def ec(self, c, env, st):
        k = c[0]
        if k == "and":
            return self.ec(c[1], env, st) and self.ec(c[2], env, st)
        if k == "or":
            return self.ec(c[1], env, st) or self.ec(c[2], env, st)
        if k == "not":
            return not self.ec(c[1], env, st)
        return CMP[c[1]](self.ex(c[2], env, st), self.ex(c[3], env, st))

    def es(self, s, env, st):
        k = s[0]
        if k == "assign":
            env[s[1]] = self.ex(s[2], env, st)
        elif k == "aset":
            i = self.ex(s[1], env, st) & 7
            env["#arr"][i] = self.ex(s[2], env, st)
        elif k == "if":
            for t in (s[2] if self.ec(s[1], env, st) else s[3]):
                self.es(t, env, st)
        elif k == "when":
            if self.ec(s[1], env, st):
                for t in s[2]:
                    self.es(t, env, st)
        elif k in ("while", "loop"):
            body = s[3]
            n = 0
            while True:
                if k == "while" and not n < s[2]:
                    break
                n += 1
                if k == "loop" and n > s[2]:
                    break
                try:
                    for t in body:
                        self.es(t, env, st)
                except Skip:
                    continue
                except Break:
                    break
        elif k == "for":
            for kv in range(s[2], s[3]):
                env[s[1]] = kv
                try:
                    for t in s[4]:
                        self.es(t, env, st)
                except Skip:
                    continue
                except Break:
                    break
        elif k == "break":
            if self.ec(s[1], env, st):
                raise Break()
        elif k == "skip":
            if self.ec(s[1], env, st):
                raise Skip()


def gen_ctrl(rng, idx):
    for _attempt in range(50):
        c = Ctrl(rng)
        callable_ = []
        for i in range(rng.randint(2, 5)):
            callable_.append(c.make_function("f%d" % i, rng.randint(1, 4), list(callable_)))
        top = callable_[-1]
        checks = Checks()
        ok = True
        for j in range(4):
            args = [rng.choice([0, 1, -1, 5, 1000, -77777, rng.getrandbits(40), -(1 << 63)])
                    for _ in top[1]]
            st = {"ticks": 0, "steps": 0}
            try:
                res = c.call(top[0], args, st)
            except OverflowError:
                ok = False
                break
            checks.raw("    ticks = 0")
            checks.raw("    i64 r%d = %s(%s)" % (j, top[0], ", ".join(lit(a) for a in args)))
            checks.raw("    u64 x%d = %s" % (j, hexu(res)))
            checks.fail("cast<u64>(r%d) != x%d" % (j, j))
            checks.fail("ticks != %d" % st["ticks"])
        if ok:
            return program(["Generated: random structured control flow (if/else, while,",
                            "for, loop, when, break, skip), calls, a local array and",
                            "short-circuit side effects (ticks)."], c.render(), checks)
    raise RuntimeError("could not generate a terminating ctrl program")


# ---------------------------------------------------------------------------
# calls: argument passing of every scalar kind and of structs, any count
# ---------------------------------------------------------------------------

SCALARS = ["i64", "i32", "i16", "i8", "u64", "u32", "u16", "u8", "bool", "f64", "f32"]

STRUCTS = {
    "S1": [("i32", "a")],
    "S2": [("i32", "a"), ("i32", "b")],
    "S3": [("u8", "a"), ("u8", "b"), ("u8", "c")],
    "S4": [("i64", "a"), ("i64", "b")],
    "S5": [("i64", "a"), ("i64", "b"), ("i64", "c")],
    "S6": [("f64", "a"), ("f64", "b")],
    "S7": [("i32", "a"), ("f32", "b")],
    "S8": [("u8", "a"), ("i64", "b"), ("u16", "c")],
    "S9": [("f32", "a"), ("f32", "b"), ("f32", "c"), ("f32", "d")],
}


def scalar_value(rng, t):
    if t == "bool":
        return rng.random() < 0.5
    if t in ("f64", "f32"):
        return rng.randint(-4000, 4000) / 4.0
    bits, signed = INT_TYPES[t]
    return rand_value(rng, bits, signed)


def scalar_lit(t, v):
    if t == "bool":
        return "true" if v else "false"
    if t in ("f64", "f32"):
        s = repr(float(v))
        return s
    return lit(v)


def scalar_contrib(t, v):
    """What `mix` adds for a value: cast<i64>(x) for ints, x*4 for floats, 0/1 for bools."""
    if t == "bool":
        return 1 if v else 0
    if t in ("f64", "f32"):
        return int(v * 4)
    return v


def scalar_expr(t, name):
    if t == "bool":
        return "b2i(%s)" % name
    if t == "f64":
        return "cast<i64>(%s * 4.0)" % name
    if t == "f32":
        return "f2i(%s)" % name
    return "cast<i64>(%s)" % name


def gen_calls(rng, idx):
    decls = [
        "fun b2i(bool b) -> i64 {", "    if b { return 1 }", "    return 0", "}", "",
        "fun f2i(f32 x) -> i64 {", "    f32 four = 4.0", "    return cast<i64>(x * four)", "}", "",
    ]
    used_structs = set()
    checks = Checks()
    for i in range(12):
        n = rng.randint(1, 14)
        kinds = []
        for _ in range(n):
            if rng.random() < 0.25:
                s = rng.choice(list(STRUCTS))
                used_structs.add(s)
                kinds.append(s)
            else:
                kinds.append(rng.choice(SCALARS))
        params = ["%s q%d" % (k, j) for j, k in enumerate(kinds)]
        body = ["    i64 acc = 17"]
        for j, k in enumerate(kinds):
            if k in STRUCTS:
                for (ft, fn) in STRUCTS[k]:
                    body.append("    acc = acc * 31 + %s" % scalar_expr(ft, "q%d.%s" % (j, fn)))
            else:
                body.append("    acc = acc * 31 + %s" % scalar_expr(k, "q%d" % j))
        ret_struct = rng.random() < 0.3
        if ret_struct:
            body.append("    S5 r = S5{ a: acc, b: acc ^ 1234, c: 0 - acc }")
            body.append("    return r")
            decls.append("fun g%d(%s) -> S5 {" % (i, ", ".join(params)))
            used_structs.add("S5")
        else:
            body.append("    return acc")
            decls.append("fun g%d(%s) -> i64 {" % (i, ", ".join(params)))
        decls.extend(body)
        decls.append("}")
        # A caller in between, so the call is made with a non-trivial frame and
        # some arguments come from locals rather than constants.
        decls.append("fun call%d(i64 seed) -> i64 {" % i)
        vals = []
        argtexts = []
        for j, k in enumerate(kinds):
            if k in STRUCTS:
                fv = [(ft, fn, scalar_value(rng, ft)) for (ft, fn) in STRUCTS[k]]
                vals.append((k, fv))
                decls.append("    %s s%d = %s{ %s }" % (
                    k, j, k, ", ".join("%s: %s" % (fn, scalar_lit(ft, v)) for ft, fn, v in fv)))
                argtexts.append("s%d" % j)
            else:
                v = scalar_value(rng, k)
                vals.append((k, v))
                if rng.random() < 0.5:
                    decls.append("    %s l%d = %s" % (k, j, scalar_lit(k, v)))
                    argtexts.append("l%d" % j)
                else:
                    argtexts.append(scalar_lit(k, v))
        if ret_struct:
            decls.append("    S5 r = g%d(%s)" % (i, ", ".join(argtexts)))
            decls.append("    return r.a + r.b + r.c + seed")
        else:
            decls.append("    return g%d(%s) + seed" % (i, ", ".join(argtexts)))
        decls.append("}")
        decls.append("")
        acc = 17
        for (k, v) in vals:
            if k in STRUCTS:
                for (ft, fn, fvv) in v:
                    acc = wrap(acc * 31 + scalar_contrib(ft, fvv), 64, True)
            else:
                acc = wrap(acc * 31 + scalar_contrib(k, v), 64, True)
        if ret_struct:
            exp = wrap(acc + (acc ^ 1234) + wrap(-acc, 64, True) + 5, 64, True)
        else:
            exp = wrap(acc + 5, 64, True)
        checks.raw("    u64 x%d = %s" % (i, hexu(exp)))
        checks.fail("cast<u64>(call%d(5)) != x%d" % (i, i))
    sdecls = []
    for s in sorted(used_structs):
        sdecls.append("struct %s {" % s)
        sdecls.append(",\n".join("    %s %s" % (ft, fn) for ft, fn in STRUCTS[s]))
        sdecls.append("}")
        sdecls.append("")
    return program(["Generated: calls with 1-14 arguments of every scalar kind and of",
                    "small structs (register/stack/by-reference passing), struct returns."],
                   sdecls + decls, checks)


# ---------------------------------------------------------------------------
# floats: f64/f32 arithmetic, comparisons and conversions (bit-exact)
# ---------------------------------------------------------------------------

def f32r(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def flit(x):
    s = repr(float(x))
    if "e" in s and "." not in s.split("e")[0]:
        m, e = s.split("e")
        s = m + ".0e" + e
    elif "." not in s and "e" not in s:
        s += ".0"
    return s


def rand_float(rng):
    r = rng.random()
    if r < 0.3:
        return rng.choice([0.0, 1.0, -1.0, 0.5, 2.0, 0.1, 3.0, 1e10, -1e-5, 1234.5678])
    if r < 0.6:
        return rng.randint(-100000, 100000) / rng.choice([1, 2, 8, 10, 1000, 3])
    return rng.uniform(-1, 1) * 10 ** rng.randint(-20, 20)


class FExpr:
    def __init__(self, rng, single):
        self.rng = rng
        self.single = single
        self.r = f32r if single else (lambda x: x)

    def gen(self, depth):
        if depth == 0 or self.rng.random() < 0.25:
            return ("var", self.rng.choice("abcd"))
        return (self.rng.choice("+-*/"), self.gen(depth - 1), self.gen(depth - 1))

    def render(self, e):
        if e[0] == "var":
            return e[1]
        return "(%s %s %s)" % (self.render(e[1]), e[0], self.render(e[2]))

    def ev(self, e, env):
        if e[0] == "var":
            return env[e[1]]
        a, b = self.ev(e[1], env), self.ev(e[2], env)
        if e[0] == "+": v = a + b
        elif e[0] == "-": v = a - b
        elif e[0] == "*": v = a * b
        else:
            if b == 0 or abs(b) < 1e-30:
                raise ArithmeticError()
            v = a / b
        v = self.r(v)
        if not math.isfinite(v) or (v != 0 and abs(v) < 1e-300) or abs(v) > 1e300:
            raise ArithmeticError()
        if self.single and (abs(v) > 1e37 or (v != 0 and abs(v) < 1e-37)):
            raise ArithmeticError()
        return v


def gen_floats(rng, idx):
    decls, checks = [], Checks()
    n = 0
    while n < 24:
        single = rng.random() < 0.35
        t = "f32" if single else "f64"
        g = FExpr(rng, single)
        e1, e2, e3 = g.gen(rng.randint(1, 4)), g.gen(2), g.gen(2)
        env = {v: (f32r(rand_float(rng)) if single else rand_float(rng)) for v in "abcd"}
        cmp = rng.choice(list(CMP))
        try:
            r = g.ev(e1, env)
            if CMP[cmp](g.ev(e2, env), g.ev(e3, env)):
                r = g.r(r + 1.0)
        except ArithmeticError:
            continue
        i = n
        n += 1
        decls.append("fun e%d(%s a, %s b, %s c, %s d) -> %s {" % (i, t, t, t, t, t))
        decls.append("    %s r = %s" % (t, g.render(e1)))
        decls.append("    %s one = 1.0" % t)
        decls.append("    if %s %s %s { r = r + one }" % (g.render(e2), cmp, g.render(e3)))
        decls.append("    return r")
        decls.append("}")
        args = []
        for v in "abcd":
            checks.raw("    %s a%d%s = %s" % (t, i, v, flit(env[v])))
            args.append("a%d%s" % (i, v))
        checks.raw("    %s x%d = %s" % (t, i, flit(r)))
        checks.fail("e%d(%s) != x%d" % (i, ", ".join(args), i))
    # Conversions.
    conv = []
    for _ in range(30):
        kind = rng.choice(["f2i", "i2f", "f2u", "u2f", "d2s", "s2d", "f2i32", "i2s"])
        if kind == "f2i":
            x = rand_float(rng)
            if abs(x) >= 9.2e18:
                continue
            conv.append(("f64", flit(x), "i64", "cast<i64>(v)", int(x)))
        elif kind == "f2i32":
            x = rng.uniform(-2.1e9, 2.1e9)
            conv.append(("f64", flit(x), "i32", "cast<i32>(v)", int(x)))
        elif kind == "i2f":
            x = rand_value(rng, 64, True)
            conv.append(("i64", lit(x), "f64", "cast<f64>(v)", float(x)))
        elif kind == "u2f":
            x = rand_value(rng, 64, False)
            if rng.random() < 0.5:
                x |= 1 << 63
            conv.append(("u64", hexu(x), "f64", "cast<f64>(v)", float(x)))
        elif kind == "f2u":
            x = float(rng.randint(0, (1 << 64) - 4096))
            if x >= 2 ** 64:
                continue
            conv.append(("f64", flit(x), "u64", "cast<u64>(v)", int(x)))
        elif kind == "d2s":
            x = rand_float(rng)
            if abs(x) > 1e37 or (x != 0 and abs(x) < 1e-37):
                continue
            conv.append(("f64", flit(x), "f32", "cast<f32>(v)", f32r(x)))
        elif kind == "s2d":
            x = f32r(rand_float(rng))
            if abs(x) > 1e37:
                continue
            conv.append(("f32", flit(x), "f64", "cast<f64>(v)", x))
        elif kind == "i2s":
            x = rng.randint(-(1 << 40), 1 << 40)
            conv.append(("i64", lit(x), "f32", "cast<f32>(v)", f32r(float(x))))
    for j, (st, src, dt, expr, res) in enumerate(conv):
        decls.append("fun c%d(%s v) -> %s {" % (j, st, dt))
        decls.append("    return %s" % expr)
        decls.append("}")
        if dt in ("f64", "f32"):
            checks.raw("    %s y%d = %s" % (dt, j, flit(res)))
            ex = "y%d" % j
        elif dt == "u64":
            checks.raw("    u64 y%d = %s" % (j, hexu(res)))
            ex = "y%d" % j
        else:
            checks.raw("    u64 y%d = %s" % (j, hexu(res)))
            ex = "cast<%s>(y%d)" % (dt, j)
        checks.raw("    %s s%d = %s" % (st, j, src))
        checks.fail("c%d(s%d) != %s" % (j, j, ex))
    return program(["Generated: f64/f32 arithmetic and comparisons (bit-exact against",
                    "IEEE-754) and float<->integer conversions."], decls, checks)


# ---------------------------------------------------------------------------
# fmt: string interpolation of every scalar kind
# ---------------------------------------------------------------------------

def fmt6(x):
    """C's %.6f, exactly."""
    return "%.6f" % x


def safe_float_for_fmt(x):
    # The runtime rounds with f64 arithmetic; keep clear of decimal ties.
    d = Decimal(x) * 1000000
    frac = d - int(d)
    return abs(abs(frac) - Decimal("0.5")) > Decimal("0.001")


def gen_fmt(rng, idx):
    decls, checks = [], Checks()
    for i in range(40):
        kind = rng.choice(["int", "int", "bool", "f64", "f64", "char", "text", "expr", "multi"])
        if kind == "int":
            t = rng.choice(list(INT_TYPES))
            if t == "u8":
                t = "u16"
            bits, signed = INT_TYPES[t]
            v = rand_value(rng, bits, signed)
            checks.raw("    u64 h%d = %s" % (i, hexu(v)))
            checks.raw("    %s v%d = cast<%s>(h%d)" % (t, i, t, i))
            want = "<%d>" % v
            checks.fail('"<$v%d>" != "%s"' % (i, want))
        elif kind == "bool":
            v = rng.random() < 0.5
            checks.raw("    bool v%d = %s" % (i, "true" if v else "false"))
            checks.fail('"[$v%d]" != "[%s]"' % (i, "true" if v else "false"))
        elif kind == "f64":
            for _ in range(100):
                r = rng.random()
                if r < 0.2:
                    x = float(rng.randint(-(1 << 62), 1 << 62))
                elif r < 0.3:
                    x = rng.uniform(1, 9) * 10.0 ** rng.randint(19, 300)
                else:
                    x = rng.uniform(-1, 1) * 10 ** rng.randint(-7, 15)
                if safe_float_for_fmt(x):
                    break
            checks.raw("    f64 v%d = %s" % (i, flit(x)))
            checks.fail('"$v%d" != "%s"' % (i, fmt6(x)))
        elif kind == "char":
            c = rng.choice([ch for ch in range(33, 127) if chr(ch) not in '"\\$'])
            checks.raw("    u8 v%d = %d" % (i, c))
            checks.fail('"($v%d)" != "(%s)"' % (i, chr(c)))
        elif kind == "text":
            word = "".join(rng.choice("abcxyz019 _-") for _ in range(rng.randint(0, 12)))
            checks.raw('    text v%d = "%s"' % (i, word))
            checks.fail('"{$v%d}" != "{%s}"' % (i, word))
        elif kind == "expr":
            a, b = rng.randint(-1000, 1000), rng.randint(-1000, 1000)
            checks.raw("    i64 a%d = %s" % (i, lit(a)))
            checks.raw("    i64 b%d = %s" % (i, lit(b)))
            checks.fail('"s=${a%d + b%d} p=${a%d * b%d}" != "s=%d p=%d"' % (i, i, i, i, a + b, a * b))
        else:
            a = rand_value(rng, 32, True)
            b = rng.random() < 0.5
            c = rand_value(rng, 64, False)
            checks.raw("    i32 a%d = %s" % (i, lit(a)))
            checks.raw("    bool b%d = %s" % (i, "true" if b else "false"))
            checks.raw("    u64 c%d = %s" % (i, hexu(c)))
            checks.fail('"$a%d,$b%d,$c%d" != "%d,%s,%d"' % (i, i, i, a, "true" if b else "false", c))
    return program(["Generated: string interpolation of every integer width, bool,",
                    "f64 (%.6f), u8 bytes, text and expressions."], decls, checks)


CATEGORIES = {
    "intexpr": (gen_intexpr, 60),
    "ctrl": (gen_ctrl, 200),
    "calls": (gen_calls, 60),
    "floats": (gen_floats, 50),
    "fmt": (gen_fmt, 25),
}


def categories():
    import gen_ext
    cats = dict(CATEGORIES)
    cats.update(gen_ext.CATEGORIES_EXT)
    return cats


def write_errors(out):
    import gen_ext
    d = os.path.join(out, "errors")
    os.makedirs(d, exist_ok=True)
    for old in os.listdir(d):
        if old.endswith(".ins"):
            os.remove(os.path.join(d, old))
    cases = gen_ext.gen_errors_all()
    for i, (text, _) in enumerate(cases):
        with open(os.path.join(d, "errors_%04d.ins" % i), "w", newline="\n") as f:
            f.write(text)
    return len(cases)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "generated"))
    ap.add_argument("--only", action="append")
    ap.add_argument("--count", type=int)
    ap.add_argument("--seed", type=int, default=20261118)
    args = ap.parse_args()
    total_checks = 0
    total_files = 0
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    for name, (fn, count) in categories().items():
        if args.only and name not in args.only:
            continue
        d = os.path.join(args.out, name)
        os.makedirs(d, exist_ok=True)
        for old in os.listdir(d):
            if old.endswith(".ins"):
                os.remove(os.path.join(d, old))
        n = args.count or count
        cat_checks = 0
        for i in range(n):
            rng = random.Random("%d/%s/%d" % (args.seed, name, i))
            text, nchecks = fn(rng, i)
            with open(os.path.join(d, "%s_%04d.ins" % (name, i)), "w", newline="\n") as f:
                f.write(text)
            cat_checks += nchecks
        print("%-10s %4d files %6d checks" % (name, n, cat_checks))
        total_checks += cat_checks
        total_files += n
    if not args.only or "errors" in args.only:
        n = write_errors(args.out)
        print("%-10s %4d files %6d checks" % ("errors", n, n))
        total_files += n
        total_checks += n
    print("%-10s %4d files %6d checks" % ("total", total_files, total_checks))


if __name__ == "__main__":
    sys.exit(main())
