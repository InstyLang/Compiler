"""Corpus categories `closures` and `operators`.

closures: lambdas capturing locals (copies taken when the lambda is created),
          expression and block bodies, non-capturing lambdas as func<> values.
operators: a value class with overloaded + - * ^ == < and [] used in random
          expression trees, including operators that return the class.
"""

from gen import Checks, hexu, lit, program, wrap


def W(v):
    return wrap(v, 64, True)


def gen_closures(rng, idx):
    checks = Checks()
    L = checks.lines
    decls = [
        "type Op = func<(i64, i64) -> i64>",
        "",
        "fun apply(Op f, i64 a, i64 b) -> i64 {",
        "    return f(a, b)",
        "}",
        "",
    ]
    env = {}
    names = []
    for i in range(rng.randint(3, 6)):
        v = rng.randint(-10 ** 6, 10 ** 6)
        n = "x%d" % i
        env[n] = v
        names.append(n)
        L.append("    i64 %s = %s" % (n, lit(v)))
    for c in range(rng.randint(6, 14)):
        kind = rng.choice(["expr", "block", "fn", "mutate"])
        if kind == "mutate":
            n = rng.choice(names)
            v = rng.randint(-1000, 1000)
            env[n] = v
            L.append("    %s = %s" % (n, lit(v)))
            continue
        if kind == "fn":
            k = rng.randint(1, 50)
            op = rng.choice(["+", "-", "*", "^"])
            a, b = rng.randint(-100, 100), rng.randint(-100, 100)
            res = {"+": a + b, "-": a - b, "*": a * b, "^": a ^ b}[op] * k
            L.append("    Op f%d = |i64 a, i64 b| => (a %s b) * %d" % (c, op, k))
            checks.fail("apply(f%d, %s, %s) != %s" % (c, lit(a), lit(b), lit(W(res))))
            continue
        caps = rng.sample(names, rng.randint(1, min(3, len(names))))
        coefs = [rng.randint(1, 9) for _ in caps]
        arg = rng.randint(-100, 100)
        body = " + ".join("%s * %d" % (n, k) for n, k in zip(caps, coefs))
        snapshot = {n: env[n] for n in caps}
        if kind == "expr":
            L.append("    auto c%d = |i64 y| => y * 3 + %s" % (c, body))
        else:
            L.append("    auto c%d = |i64 y| => {" % c)
            L.append("        i64 t = y * 3")
            L.append("        if t > 0 {")
            L.append("            t = t + 1")
            L.append("        }")
            L.append("        return t + %s" % body)
            L.append("    }")
        # Change the captured locals: the closure keeps the values it copied.
        for n in caps:
            if rng.random() < 0.5:
                v = rng.randint(-1000, 1000)
                env[n] = v
                L.append("    %s = %s" % (n, lit(v)))
        t = arg * 3
        if kind == "block" and t > 0:
            t += 1
        exp = W(t + sum(snapshot[n] * k for n, k in zip(caps, coefs)))
        L.append("    u64 r%d = %s" % (c, hexu(exp)))
        checks.fail("cast<u64>(c%d(%s)) != r%d" % (c, lit(arg), c))
    return program(["Generated: closures capturing copies of locals (expression and block",
                    "bodies), and non-capturing lambdas passed as func<> values."], decls, checks)


def gen_operators(rng, idx):
    m = rng.choice([7, 1000003, 2 ** 31 - 1, 97])
    decls = [
        "// Integers modulo %d with overloaded operators." % m,
        "class Mod {",
        "    i64 v",
        "    constructor(i64 x) {",
        "        i64 r = x %% %d" % m,
        "        if r < 0 {",
        "            r = r + %d" % m,
        "        }",
        "        this.v = r",
        "    }",
        "    operator +(Mod o) -> Mod {",
        "        return Mod(this.v + o.v)",
        "    }",
        "    operator -(Mod o) -> Mod {",
        "        return Mod(this.v - o.v)",
        "    }",
        "    operator *(Mod o) -> Mod {",
        "        return Mod(this.v * o.v)",
        "    }",
        "    operator ^(Mod o) -> Mod {",
        "        return Mod(this.v * 2 + o.v * 3)",
        "    }",
        "    operator ==(Mod o) -> bool {",
        "        return this.v == o.v",
        "    }",
        "    operator <(Mod o) -> bool {",
        "        return this.v < o.v",
        "    }",
        "    operator [](i64 i) -> i64 {",
        "        return this.v * 10 + i",
        "    }",
        "}",
        "",
    ]

    def norm(x):
        return x % m

    def gen(d):
        if d == 0 or rng.random() < 0.3:
            return ("var", rng.choice("abcd"))
        return (rng.choice("+-*^"), gen(d - 1), gen(d - 1))

    def ren(e):
        if e[0] == "var":
            return e[1]
        return "(%s %s %s)" % (ren(e[1]), e[0], ren(e[2]))

    def ev(e, env):
        if e[0] == "var":
            return env[e[1]]
        a, b = ev(e[1], env), ev(e[2], env)
        if e[0] == "+":
            return norm(a + b)
        if e[0] == "-":
            return norm(a - b)
        if e[0] == "*":
            return norm(a * b)
        return norm(a * 2 + b * 3)

    checks = Checks()
    L = checks.lines
    env = {}
    for v in "abcd":
        x = rng.randint(-10 ** 9, 10 ** 9)
        env[v] = norm(x)
        L.append("    Mod %s = Mod(%s)" % (v, lit(x)))
    for i in range(rng.randint(8, 20)):
        e = gen(rng.randint(1, 4))
        r = ev(e, env)
        L.append("    Mod r%d = %s" % (i, ren(e)))
        checks.fail("r%d.v != %d" % (i, r))
        other = rng.choice("abcd")
        checks.fail("(r%d == %s) != %s" % (i, other, "true" if r == env[other] else "false"))
        checks.fail("(r%d < %s) != %s" % (i, other, "true" if r < env[other] else "false"))
        k = rng.randint(0, 9)
        checks.fail("r%d[%d] != %d" % (i, k, r * 10 + k))
        if rng.random() < 0.3:
            # Reassigning a variable from an operator result.
            v = rng.choice("abcd")
            e2 = gen(2)
            env_new = ev(e2, env)
            L.append("    %s = %s" % (v, ren(e2)))
            env[v] = env_new
    return program(["Generated: a value class with overloaded arithmetic, comparison and",
                    "index operators in random expression trees."], decls, checks)
