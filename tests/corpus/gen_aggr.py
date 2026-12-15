"""Corpus category `aggr`: value semantics of structs and arrays (copies,
by-value calls), pointers and slices that alias, nested and array fields.

The oracle models values as Python dicts/lists: a copy is a deep copy, while a
pointer or slice holds the very same object, so writes through it show up in
the original exactly as they must in the compiled program."""

import copy

from gen import Checks, hexu, lit, program, wrap

DECLS = [
    "struct P {", "    i64 x,", "    i64 y", "}", "",
    "struct Q {", "    P a", "    i32 n", "    P b", "}", "",
    "struct R {", "    i64[4] v", "    u8 tag", "}", "",
    "// By value: the callee changes its own copy.",
    "fun shift(P p, i64 k) -> P {", "    p.x = p.x + k", "    p.y = p.y * 2", "    return p", "}", "",
    "// Through a pointer: the caller's value changes.",
    "fun scale(P* p, i64 k) -> void {", "    p.x = p.x * k", "    p.y = p.y - k", "}", "",
    "fun total(i64[] s) -> i64 {", "    i64 t = 0", "    for v in s {", "        t = t * 3 + v", "    }",
    "    return t", "}", "",
    "fun qsum(Q q) -> i64 {",
    "    return q.a.x + q.a.y * 3 + cast<i64>(q.n) * 5 + q.b.x * 7 + q.b.y * 11",
    "}", "",
]


def W(v):
    return wrap(v, 64, True)


def gen_aggr(rng, idx):
    lines = []
    env = {}     # name -> (kind, value)
    order = []
    pending = []
    nchecks = [0]

    def P(x, y):
        return {"x": x, "y": y}

    def small():
        return rng.randint(-1000, 1000)

    def read_expr():
        """An i64 expression reading some existing value, and its value."""
        cands = []
        for n in order:
            k, v = env[n]
            if k == "P":
                cands += [("%s.x" % n, v["x"]), ("%s.y" % n, v["y"])]
            elif k == "Q":
                cands += [("%s.a.y" % n, v["a"]["y"]), ("%s.b.x" % n, v["b"]["x"]),
                          ("cast<i64>(%s.n)" % n, v["n"])]
            elif k == "R":
                i = rng.randrange(4)
                cands.append(("%s.v[%d]" % (n, i), v["v"][i]))
            elif k == "A":
                i = rng.randrange(6)
                cands.append(("%s[%d]" % (n, i), v[i]))
            elif k == "S":
                arr, a, b = v
                if b > a:
                    i = rng.randrange(b - a)
                    cands.append(("%s[%d]" % (n, i), env[arr][1][a + i]))
            elif k == "PA":
                i = rng.randrange(3)
                cands.append(("%s[%d].y" % (n, i), v[i]["y"]))
        if not cands or rng.random() < 0.3:
            c = small()
            return lit(c), c
        return rng.choice(cands)

    def fresh(kind):
        return "%s%d" % (kind.lower(), len(order))

    def emit_check(ex, v):
        lines.append("    u64 c%d = %s" % (len(lines), hexu(v)))
        lines.append("    if cast<u64>(%s) != c%d { return %d }" % (ex, len(lines) - 1, 1 + nchecks[0] % 40))
        nchecks[0] += 1

    def names(kind):
        return [n for n in order if env[n][0] == kind]

    for _ in range(rng.randint(15, 40)):
        r = rng.random()
        if r < 0.12 or not order:
            n = fresh("P")
            (ex, x), (ey, y) = read_expr(), read_expr()
            lines.append("    P %s = P{ x: %s, y: %s }" % (n, ex, ey))
            env[n] = ("P", P(x, y))
            order.append(n)
        elif r < 0.18:
            n = fresh("Q")
            (e1, a), (e2, b) = read_expr(), read_expr()
            nn = rng.randint(-100, 100)
            lines.append("    Q %s = Q{ a: P{ x: %s, y: 1 }, n: %s, b: P{ x: 2, y: %s } }"
                         % (n, e1, lit(nn), e2))
            env[n] = ("Q", {"a": P(a, 1), "n": nn, "b": P(2, b)})
            order.append(n)
        elif r < 0.22:
            n = fresh("R")
            vals = [small() for _ in range(4)]
            lines.append("    R %s = R{ v: [%s], tag: 7 }" % (n, ", ".join(lit(v) for v in vals)))
            env[n] = ("R", {"v": vals, "tag": 7})
            order.append(n)
        elif r < 0.27:
            n = fresh("A")
            vals = [small() for _ in range(6)]
            lines.append("    i64[6] %s = [%s]" % (n, ", ".join(lit(v) for v in vals)))
            env[n] = ("A", vals)
            order.append(n)
        elif r < 0.31:
            n = fresh("PA")
            vals = [P(small(), small()) for _ in range(3)]
            lines.append("    P[3] %s = [%s]" % (n, ", ".join(
                "P{ x: %s, y: %s }" % (lit(p["x"]), lit(p["y"])) for p in vals)))
            env[n] = ("PA", vals)
            order.append(n)
        else:
            choice = rng.choice(["copy", "set", "ptr", "byval", "byptr", "aset", "slice",
                                 "sset", "qcopy", "rset", "paset", "check"])
            ps, arrs, sls = names("P"), names("A"), names("S")
            qs, rs_, pas = names("Q"), names("R"), names("PA")
            if choice == "copy" and ps:
                src = rng.choice(ps)
                n = fresh("P")
                lines.append("    P %s = %s" % (n, src))
                env[n] = ("P", copy.deepcopy(env[src][1]))
                order.append(n)
            elif choice == "set" and ps:
                dst = rng.choice(ps)
                f = rng.choice("xy")
                ex, v = read_expr()
                lines.append("    %s.%s = %s" % (dst, f, ex))
                env[dst][1][f] = v
            elif choice == "ptr" and ps:
                dst = rng.choice(ps)
                ex, v = read_expr()
                lines.append("    if true {")
                lines.append("        P* ptr = &%s" % dst)
                lines.append("        ptr.y = %s" % ex)
                lines.append("    }")
                env[dst][1]["y"] = v
            elif choice == "byval" and ps:
                src = rng.choice(ps)
                k = rng.randint(-50, 50)
                n = fresh("P")
                lines.append("    P %s = shift(%s, %s)" % (n, src, lit(k)))
                s = env[src][1]
                env[n] = ("P", P(W(s["x"] + k), W(s["y"] * 2)))
                order.append(n)
            elif choice == "byptr" and ps:
                dst = rng.choice(ps)
                k = rng.randint(-9, 9)
                lines.append("    scale(&%s, %s)" % (dst, lit(k)))
                d = env[dst][1]
                d["x"] = W(d["x"] * k)
                d["y"] = W(d["y"] - k)
            elif choice == "aset" and arrs:
                a = rng.choice(arrs)
                i = rng.randrange(6)
                ex, v = read_expr()
                lines.append("    %s[%d] = %s" % (a, i, ex))
                env[a][1][i] = v
            elif choice == "slice" and arrs:
                a = rng.choice(arrs)
                lo = rng.randint(0, 5)
                hi = rng.randint(lo, 6)
                n = fresh("S")
                lines.append("    i64[] %s = %s[%d..%d]" % (n, a, lo, hi))
                env[n] = ("S", (a, lo, hi))
                order.append(n)
                exp = 0
                for v in env[a][1][lo:hi]:
                    exp = W(exp * 3 + v)
                pending.append(("total(%s)" % n, exp))
            elif choice == "sset" and sls:
                s = rng.choice(sls)
                arr, lo, hi = env[s][1]
                if hi > lo:
                    i = rng.randrange(hi - lo)
                    ex, v = read_expr()
                    lines.append("    %s[%d] = %s" % (s, i, ex))
                    env[arr][1][lo + i] = v
            elif choice == "qcopy" and qs:
                src = rng.choice(qs)
                n = fresh("Q")
                lines.append("    Q %s = %s" % (n, src))
                env[n] = ("Q", copy.deepcopy(env[src][1]))
                order.append(n)
                ex, v = read_expr()
                lines.append("    %s.b.y = %s" % (n, ex))
                env[n][1]["b"]["y"] = v
                q = env[src][1]
                pending.append(("qsum(%s)" % src, W(q["a"]["x"] + q["a"]["y"] * 3 + q["n"] * 5
                                                  + q["b"]["x"] * 7 + q["b"]["y"] * 11)))
            elif choice == "rset" and rs_:
                rr = rng.choice(rs_)
                i = rng.randrange(4)
                ex, v = read_expr()
                lines.append("    %s.v[%d] = %s" % (rr, i, ex))
                env[rr][1]["v"][i] = v
            elif choice == "paset" and pas:
                pa = rng.choice(pas)
                i = rng.randrange(3)
                ex, v = read_expr()
                lines.append("    %s[%d].x = %s" % (pa, i, ex))
                env[pa][1][i]["x"] = v
            elif choice == "check":
                pending.append(read_expr())
        # Check right away: later statements may change what a check reads.
        for (ex, v) in pending:
            emit_check(ex, v)
        pending.clear()

    # The final state of everything.
    for n in order:
        k, v = env[n]
        if k == "P":
            pairs = [("%s.x" % n, v["x"]), ("%s.y" % n, v["y"])]
        elif k == "Q":
            pairs = [("%s.a.x" % n, v["a"]["x"]), ("%s.a.y" % n, v["a"]["y"]),
                     ("cast<i64>(%s.n)" % n, v["n"]), ("%s.b.x" % n, v["b"]["x"]),
                     ("%s.b.y" % n, v["b"]["y"])]
        elif k == "R":
            pairs = [("%s.v[%d]" % (n, i), v["v"][i]) for i in range(4)]
        elif k == "A":
            pairs = [("%s[%d]" % (n, i), v[i]) for i in range(6)]
        elif k == "PA":
            pairs = [("%s[%d].%s" % (n, i, f), v[i][f]) for i in range(3) for f in "xy"]
        else:
            continue
        for ex, val in pairs:
            emit_check(ex, val)
    checks = Checks()
    checks.lines = lines
    checks.n = nchecks[0]
    return program(["Generated: struct/array value semantics (copies, by-value calls),",
                    "pointers and slices that alias, nested and array fields."],
                   list(DECLS), checks)
