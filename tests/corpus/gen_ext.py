"""More corpus categories for gen.py: RAII/destructors, sum types, generic
containers, 128-bit integers, aggregates, and programs that must not compile.

Each generator takes a seeded random.Random and returns (source, checks), like
the ones in gen.py.
"""

from gen import CMP, Checks, hexu, lit, program, rand_value, tdiv, tmod, wrap


# ---------------------------------------------------------------------------
# raii: constructor/destructor order through scopes, loops, early returns
# ---------------------------------------------------------------------------

class Ret(Exception):
    pass


class LoopBreak(Exception):
    pass


class LoopSkip(Exception):
    pass


class Raii:
    """Statements over owning class values. The oracle tracks which objects are
    alive in which scope and logs each destruction as the program does:
    log = log * 131 + id (wrapping)."""

    def __init__(self, rng):
        self.rng = rng
        self.uid = 0
        self.ids = 0

    def fresh(self, p):
        self.uid += 1
        return "%s%d" % (p, self.uid)

    def nid(self):
        self.ids += 1
        return self.ids

    def cond(self, loopvars):
        rng = self.rng
        if loopvars and rng.random() < 0.6:
            c = rng.choice(loopvars)
            return ("cmp", c, rng.choice(["==", "<", ">", "!="]), rng.randint(0, 3))
        return ("cmp", "p", rng.choice(["==", "<", ">", "!=", ">=", "<="]), rng.randint(0, 5))

    def block(self, depth, visible, loopvars, inloop, budget):
        out = []
        vis = list(visible)
        for _ in range(self.rng.randint(1, 4)):
            if budget[0] <= 0:
                break
            budget[0] -= 1
            s = self.stmt(depth, vis, loopvars, inloop, budget)
            out.append(s)
            if s[0] in ("decl", "declh", "declmk"):
                vis.append((s[1], s[0]))
        return out

    def stmt(self, depth, visible, loopvars, inloop, budget):
        rng = self.rng
        r = rng.random()
        if r < 0.22:
            return ("decl", self.fresh("t"), self.nid())
        if r < 0.30:
            return ("declh", self.fresh("h"), self.nid())
        if r < 0.36:
            return ("declmk", self.fresh("m"), self.nid())
        if r < 0.42:
            return ("tmp", self.nid())
        if r < 0.50 and any(k in ("decl", "declmk") for _, k in visible):
            name = rng.choice([n for n, k in visible if k in ("decl", "declmk")])
            return ("assign", name, self.nid())
        if depth > 0 and r < 0.62:
            return ("if", self.cond(loopvars), self.block(depth - 1, visible, loopvars, inloop, budget),
                    self.block(depth - 1, visible, loopvars, inloop, budget) if rng.random() < 0.5 else [])
        if depth > 0 and r < 0.74:
            c = self.fresh("c")
            return ("while", c, rng.randint(0, 4),
                    self.block(depth - 1, visible, loopvars + [c], True, budget))
        if inloop and r < 0.80:
            return ("break", self.cond(loopvars))
        if inloop and r < 0.86:
            return ("skip", self.cond(loopvars))
        if r < 0.92:
            return ("ret", self.cond(loopvars))
        return ("decl", self.fresh("t"), self.nid())

    # rendering
    @staticmethod
    def rc(c):
        return "%s %s %d" % (c[1], c[2], c[3])

    def rs(self, s, ind, out):
        p = "    " * ind
        k = s[0]
        if k == "decl":
            out.append("%sT %s = T(%d)" % (p, s[1], s[2]))
        elif k == "declh":
            out.append("%sH %s = H(%d)" % (p, s[1], s[2]))
        elif k == "declmk":
            out.append("%sT %s = mk(%d)" % (p, s[1], s[2]))
        elif k == "tmp":
            out.append("%sacc = acc + use(T(%d))" % (p, s[1]))
        elif k == "assign":
            out.append("%s%s = T(%d)" % (p, s[1], s[2]))
        elif k == "if":
            out.append("%sif %s {" % (p, self.rc(s[1])))
            for t in s[2]:
                self.rs(t, ind + 1, out)
            if s[3]:
                out.append("%s} else {" % p)
                for t in s[3]:
                    self.rs(t, ind + 1, out)
            out.append("%s}" % p)
        elif k == "while":
            out.append("%si64 %s = 0" % (p, s[1]))
            out.append("%swhile %s < %d {" % (p, s[1], s[2]))
            out.append("%s    %s = %s + 1" % (p, s[1], s[1]))
            for t in s[3]:
                self.rs(t, ind + 1, out)
            out.append("%s}" % p)
        elif k == "break":
            out.append("%sif %s { break }" % (p, self.rc(s[1])))
        elif k == "skip":
            out.append("%sif %s { skip }" % (p, self.rc(s[1])))
        elif k == "ret":
            out.append("%sif %s { return acc }" % (p, self.rc(s[1])))

    # oracle
    def run(self, body, pval):
        st = {"log": 0, "live": 0, "acc": 0, "steps": 0}
        env = {"p": pval}

        def destroy_obj(kind, ident):
            # H destroys its fields last first: b (id+1000), then a (id).
            seq = [ident + 1000, ident] if kind == "declh" else [ident]
            for x in seq:
                st["log"] = wrap(st["log"] * 131 + x, 64, True)
                st["live"] -= 1

        def ev(c):
            return CMP[c[2]](env[c[1]], c[3])

        def run_block(stmts):
            scope = []  # (name, kind, current id)
            try:
                for s in stmts:
                    st["steps"] += 1
                    if st["steps"] > 50000:
                        raise OverflowError()
                    k = s[0]
                    if k in ("decl", "declmk"):
                        st["live"] += 1
                        scope.append([s[1], k, s[2]])
                        env[s[1]] = scope[-1]
                    elif k == "declh":
                        st["live"] += 2
                        scope.append([s[1], k, s[2]])
                        env[s[1]] = scope[-1]
                    elif k == "tmp":
                        st["live"] += 1
                        st["acc"] = wrap(st["acc"] + s[1], 64, True)
                        destroy_obj("decl", s[1])
                    elif k == "assign":
                        cell = env[s[1]]
                        st["live"] += 1          # the new value is built...
                        destroy_obj(cell[1], cell[2])  # ...and the old one destroyed
                        cell[2] = s[2]
                    elif k == "if":
                        run_block(s[2] if ev(s[1]) else s[3])
                    elif k == "while":
                        env[s[1]] = 0
                        while env[s[1]] < s[2]:
                            env[s[1]] += 1
                            try:
                                run_block(s[3])
                            except LoopSkip:
                                continue
                            except LoopBreak:
                                break
                    elif k == "break":
                        if ev(s[1]):
                            raise LoopBreak()
                    elif k == "skip":
                        if ev(s[1]):
                            raise LoopSkip()
                    elif k == "ret":
                        if ev(s[1]):
                            raise Ret()
            finally:
                for (name, kind, ident) in reversed(scope):
                    destroy_obj(kind, ident)

        try:
            run_block(body)
        except Ret:
            pass
        return st


def gen_raii(rng, idx):
    decls = [
        "i64 log = 0",
        "i64 live = 0",
        "",
        "class T {",
        "    i64 id",
        "    constructor(i64 i) {",
        "        this.id = i",
        "        live = live + 1",
        "    }",
        "    destructor() -> void {",
        "        log = log * 131 + this.id",
        "        live = live - 1",
        "    }",
        "}",
        "",
        "// Owns two T fields and has no destructor of its own: its fields are",
        "// destroyed last first.",
        "class H {",
        "    T a",
        "    T b",
        "    constructor(i64 i) {",
        "        this.a = T(i)",
        "        this.b = T(i + 1000)",
        "    }",
        "}",
        "",
        "fun mk(i64 i) -> T {",
        "    T t = T(i)",
        "    return t",
        "}",
        "",
        "fun use(T t) -> i64 {",
        "    return t.id",
        "}",
        "",
    ]
    checks = Checks()
    for f in range(6):
        for _attempt in range(30):
            g = Raii(rng)
            body = g.block(3, [], [], False, [16])
            try:
                results = [(pv, g.run(body, pv)) for pv in range(0, 6)]
            except OverflowError:
                continue
            break
        decls.append("fun f%d(i64 p) -> i64 {" % f)
        decls.append("    i64 acc = 0")
        out = []
        for s in body:
            g.rs(s, 1, out)
        decls.extend(out)
        decls.append("    return acc")
        decls.append("}")
        decls.append("")
        for pv, st in results[:3] + results[-2:]:
            checks.raw("    log = 0")
            checks.fail("f%d(%d) != %d" % (f, pv, st["acc"]))
            checks.raw("    u64 x%d_%d = %s" % (f, pv, hexu(st["log"])))
            checks.fail("cast<u64>(log) != x%d_%d" % (f, pv))
            checks.fail("live != 0")
    return program(["Generated: destructor order of owning class values through nested",
                    "scopes, loops with break/skip, early returns, temporaries,",
                    "reassignment and by-value returns (log = log * 131 + id)."],
                   decls, checks)


# ---------------------------------------------------------------------------
# sumtypes: tagged unions, construction and switch
# ---------------------------------------------------------------------------

PAYLOAD = ["i64", "i32", "u8", "bool", "u64", "i16"]


def payload_value(rng, t):
    if t == "bool":
        return rng.random() < 0.5
    from gen import INT_TYPES
    bits, signed = INT_TYPES[t]
    return rand_value(rng, bits, signed)


def payload_lit(t, v):
    if t == "bool":
        return "true" if v else "false"
    if t == "u64":
        return "cast<u64>(%s)" % hexu(v)
    return lit(v)


def payload_i64(t, name):
    if t == "bool":
        return "b2i(%s)" % name
    return "cast<i64>(%s)" % name


def gen_sumtypes(rng, idx):
    decls = ["fun b2i(bool b) -> i64 {", "    if b { return 1 }", "    return 0", "}", ""]
    checks = Checks()
    for e in range(4):
        nvar = rng.randint(2, 6)
        variants = []
        for v in range(nvar):
            n = rng.choice([0, 0, 1, 1, 2, 3])
            variants.append(("V%d_%d" % (e, v), [rng.choice(PAYLOAD) for _ in range(n)]))
        if all(not p for _, p in variants):
            variants[0] = (variants[0][0], ["i64"])
        name = "E%d" % e
        decls.append("enum %s {" % name)
        decls.append(",\n".join("    %s%s" % (vn, "(%s)" % ", ".join(p) if p else "")
                                for vn, p in variants))
        decls.append("}")
        decls.append("")
        # An evaluator: each arm mixes its payload with a per-arm constant; some
        # variants fall to a default arm.
        use_default = rng.random() < 0.4
        defaulted = set()
        if use_default:
            defaulted = set(rng.sample(range(nvar), rng.randint(1, nvar - 1)))
        coef = {vn: rng.randint(1, 1000) for vn, _ in variants}
        blockarm = {}
        decls.append("fun eval%d(%s x, i64 k) -> i64 {" % (e, name))
        decls.append("    switch x {")
        for vi, (vn, p) in enumerate(variants):
            if vi in defaulted:
                continue
            binds = ["a%d" % j for j in range(len(p))]
            expr = "%d * k" % coef[vn]
            for j, t in enumerate(p):
                expr = "(%s) * 7 + %s" % (expr, payload_i64(t, binds[j]))
            pat = "%s(%s)" % (vn, ", ".join(binds)) if p else vn
            blockarm[vn] = rng.random() >= 0.5
            if not blockarm[vn]:
                decls.append("        %s => return %s" % (pat, expr))
            else:
                decls.append("        %s => {" % pat)
                decls.append("            i64 r = %s" % expr)
                decls.append("            return r + 1")
                decls.append("        }")
        if use_default:
            decls.append("        _ => return 0 - k")
        decls.append("    }")
        decls.append("    return 12345")
        decls.append("}")
        decls.append("")

        def oracle(vi, vals, k):
            vn, p = variants[vi]
            if vi in defaulted:
                return -k
            r = coef[vn] * k
            for t, v in zip(p, vals):
                r = r * 7 + (1 if v is True else 0 if v is False else v)
            r = wrap(r, 64, True)
            return r

        for c in range(6):
            vi = rng.randrange(nvar)
            vn, p = variants[vi]
            vals = [payload_value(rng, t) for t in p]
            k = rng.randint(-50, 50)
            ctor = "%s.%s(%s)" % (name, vn, ", ".join(payload_lit(t, v) for t, v in zip(p, vals))) \
                if p else "%s.%s" % (name, vn)
            exp = oracle(vi, vals, k)
            # Block arms add 1.
            if vi not in defaulted and blockarm.get(vn):
                exp = wrap(exp + 1, 64, True)
            checks.raw("    %s s%d_%d = %s" % (name, e, c, ctor))
            checks.raw("    u64 x%d_%d = %s" % (e, c, hexu(exp)))
            checks.fail("cast<u64>(eval%d(s%d_%d, %s)) != x%d_%d" % (e, e, c, lit(k), e, c))
    return program(["Generated: tagged unions with 0-3 payload fields of mixed widths,",
                    "constructed and dispatched through switch (block and expression",
                    "arms, default arms)."], decls, checks)


# ---------------------------------------------------------------------------
# generics: Vector<T> and StringMap<V> against Python lists/dicts
# ---------------------------------------------------------------------------

def gen_generics(rng, idx):
    decls = []
    checks = Checks()
    lines = checks.lines
    # Vector<i64>
    lines.append("    Vector<i64> v = Vector<i64>()")
    model = []
    for _ in range(rng.randint(20, 120)):
        r = rng.random()
        if r < 0.45 or not model:
            x = rng.randint(-10 ** 12, 10 ** 12)
            model.append(x)
            lines.append("    v.push(%s)" % lit(x))
        elif r < 0.6:
            x = model.pop()
            checks.fail("v.pop() != %s" % lit(x))
        elif r < 0.75:
            i = rng.randrange(len(model))
            x = rng.randint(-1000, 1000)
            model[i] = x
            lines.append("    v.set(%d, %s)" % (i, lit(x)))
        elif r < 0.9:
            i = rng.randrange(len(model))
            checks.fail("v.get(%d) != %s" % (i, lit(model[i])))
        elif r < 0.95:
            checks.fail("v.len() != %d" % len(model))
        else:
            model = []
            lines.append("    v.clear()")
    checks.fail("v.len() != %d" % len(model))
    lines.append("    i64 vs = 0")
    lines.append("    for x in v.as_slice() { vs = vs + x }")
    checks.fail("vs != %s" % lit(wrap(sum(model), 64, True)))
    # A clone is independent.
    lines.append("    Vector<i64> w = v.clone()")
    lines.append("    w.push(7)")
    checks.fail("w.len() != %d" % (len(model) + 1))
    checks.fail("v.len() != %d" % len(model))
    # Vector<String>: owning elements.
    lines.append("    Vector<String> names = Vector<String>()")
    smodel = []
    for _ in range(rng.randint(5, 30)):
        r = rng.random()
        if r < 0.6 or not smodel:
            word = "".join(rng.choice("abcdef") for _ in range(rng.randint(0, 9)))
            smodel.append(word)
            lines.append("    if true {")
            lines.append("        String s = String()")
            lines.append('        s.append("%s")' % word)
            lines.append("        names.push(s)")
            lines.append("    }")
        elif r < 0.8:
            i = rng.randrange(len(smodel))
            checks.fail('!names.get_ptr(%d).equals("%s")' % (i, smodel[i]))
        else:
            word = smodel.pop()
            lines.append("    if true {")
            lines.append("        String back = names.pop()")
            checks.raw("        if back.len() != %d { return %d }" % (len(word), 1 + checks.n % 40))
            checks.n += 1
            lines.append("    }")
    checks.fail("names.len() != %d" % len(smodel))
    # StringMap<i64>
    lines.append("    StringMap<i64> m = StringMap<i64>()")
    keys = ["k%d" % i for i in range(rng.randint(3, 40))]
    mm = {}
    for _ in range(rng.randint(20, 100)):
        key = rng.choice(keys)
        r = rng.random()
        if r < 0.5:
            x = rng.randint(-10 ** 9, 10 ** 9)
            mm[key] = x
            lines.append('    m.put("%s", %s)' % (key, lit(x)))
        elif r < 0.8:
            checks.fail('m.get_or("%s", 0 - 1) != %s' % (key, lit(mm.get(key, -1))))
        else:
            checks.fail('m.has("%s") != %s' % (key, "true" if key in mm else "false"))
    checks.fail("m.len() != %d" % len(mm))
    return program(["Generated: Vector<i64>, Vector<String> and StringMap<i64> driven by",
                    "random operation sequences, checked against Python's list/dict."],
                   decls, checks, imports=["std::vec", "std::map", "std::string"])


# ---------------------------------------------------------------------------
# wide: i128/u128 expression trees
# ---------------------------------------------------------------------------

def gen_wide(rng, idx):
    decls, checks = [], Checks()
    decls += [
        "fun mk128(u64 hi, u64 lo) -> i128 {",
        "    i128 h = cast<i128>(hi)",
        "    i128 l = cast<i128>(lo)",
        "    return (h << 64) | l",
        "}",
        "",
        "fun mku128(u64 hi, u64 lo) -> u128 {",
        "    u128 h = cast<u128>(hi)",
        "    u128 l = cast<u128>(lo)",
        "    return (h << 64) | l",
        "}",
        "",
    ]
    for i in range(20):
        signed = rng.random() < 0.6
        t = "i128" if signed else "u128"
        mk = "mk128" if signed else "mku128"

        def w(v):
            return wrap(v, 128, signed)

        def gen(d):
            if d == 0 or rng.random() < 0.25:
                return ("var", rng.choice("abc"))
            op = rng.choice(["+", "-", "*", "&", "|", "^", "/", "%", "<<", ">>", "+", "*"])
            return (op, gen(d - 1), gen(d - 1))

        def ren(e):
            if e[0] == "var":
                return e[1]
            a, b = ren(e[1]), ren(e[2])
            if e[0] in ("/", "%"):
                return "(%s %s ((%s & cast<%s>(255)) + cast<%s>(1)))" % (a, e[0], b, t, t)
            if e[0] in ("<<", ">>"):
                return "(%s %s cast<i64>(%s & cast<%s>(127)))" % (a, e[0], b, t)
            return "(%s %s %s)" % (a, e[0], b)

        def ev(e, env):
            if e[0] == "var":
                return env[e[1]]
            a, b = ev(e[1], env), ev(e[2], env)
            k = e[0]
            if k == "+": return w(a + b)
            if k == "-": return w(a - b)
            if k == "*": return w(a * b)
            if k == "&": return w(a & b)
            if k == "|": return w(a | b)
            if k == "^": return w(a ^ b)
            if k in ("/", "%"):
                d = w(b & 255) + 1
                return w(tdiv(a, d)) if k == "/" else w(tmod(a, d))
            s = b & 127
            if k == "<<":
                return w(a << s)
            return w(a >> s) if signed else w((a & ((1 << 128) - 1)) >> s)

        e = gen(rng.randint(1, 4))
        cmpop = rng.choice(list(CMP))
        e2, e3 = gen(1), gen(1)
        decls.append("fun w%d(%s a, %s b, %s c) -> %s {" % (i, t, t, t, t))
        decls.append("    %s r = %s" % (t, ren(e)))
        decls.append("    if %s %s %s { r = r + cast<%s>(1) }" % (ren(e2), cmpop, ren(e3), t))
        decls.append("    return r")
        decls.append("}")
        for j in range(2):
            env = {}
            args = []
            for v in "abc":
                if rng.random() < 0.3:
                    x = w(rng.choice([0, 1, -1, 1 << 64, (1 << 127) - 1, -(1 << 127), 12345]))
                else:
                    x = w(rng.getrandbits(rng.choice([8, 64, 100, 128])))
                env[v] = x
                u = x & ((1 << 128) - 1)
                args.append("%s(%s, %s)" % (mk, hexu(u >> 64), hexu(u)))
            r = ev(e, env)
            if CMP[cmpop](ev(e2, env), ev(e3, env)):
                r = w(r + 1)
            u = r & ((1 << 128) - 1)
            checks.raw("    %s x%d_%d = %s(%s, %s)" % (t, i, j, mk, hexu(u >> 64), hexu(u)))
            checks.fail("w%d(%s) != x%d_%d" % (i, ", ".join(args), i, j))
            if j == 0:
                # The decimal form, through interpolation.
                checks.fail('"$x%d_%d" != "%d"' % (i, j, r))
    return program(["Generated: i128/u128 arithmetic, bitwise, shift, division and",
                    "comparison trees, plus their decimal interpolation."], decls, checks)


# ---------------------------------------------------------------------------
# errors: programs the compiler must reject, with the expected code
# ---------------------------------------------------------------------------

ERROR_CASES = [
    ("E2002", "fun main() -> i32 {\n    return nosuch(1)\n}"),
    ("E2005", "fun main() -> i32 {\n    i32 x = \"text\"\n    return 0\n}"),
    ("E2005", "fun main() -> i32 {\n    i64 a = 5\n    i8 b = a\n    return 0\n}"),
    ("E2008", "fun f(i64 a, i64 b) -> i64 { return a + b }\nfun main() -> i32 {\n    i64 r = f(1)\n    return 0\n}"),
    ("E2009", "fun f(text t) -> i64 { return 0 }\nfun main() -> i32 {\n    i64 r = f(1.5)\n    return 0\n}"),
    ("E2013", "fun [unsafe(on)] danger() -> i64 { return 1 }\nfun main() -> i32 {\n    i64 r = danger()\n    return 0\n}"),
    ("E2006", "fun main() -> i32 {\n    bool b = true\n    i64 r = b * 2\n    return 0\n}"),
    ("E2006", "fun main() -> i32 {\n    u32 a = 1\n    i32 b = 2\n    u32 c = a + b\n    return 0\n}"),
    ("E2024", "class Buf {\n    i64 n\n    destructor() -> void { }\n}\nfun main() -> i32 {\n    Buf a = Buf()\n    Buf b = a\n    return 0\n}"),
    ("E2023", "class Buf {\n    i64 n\n    destructor() -> void { }\n}\nfun poke(Buf b) -> void {\n    b.n = 3\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E1434", "struct S {\n    i64 a\n    fun get() -> i64 { return 1 }\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2014", "fun f() -> void { }\nfun main() -> i32 {\n    i64[3] a\n    text t = \"$a\"\n    return 0\n}"),
    ("E2001", "fun main() -> i32 {\n    Nope x\n    return 0\n}"),
    ("E2002", "fun main() -> i32 {\n    return undefined_name\n}"),
    ("E2002", "fun main() -> i32 {\n    i64 h = @nosuchbuiltin(1)\n    return 0\n}"),
    ("E2003", "fun f() -> i64 { return 1 }\nfun f() -> i64 { return 2 }\nfun main() -> i32 {\n    return 0\n}"),
    ("E2004", "fun main() -> i32 {\n    i64 a = 1\n    a = \"x\"\n    return 0\n}"),
    ("E2005", "struct S { i64 a }\nfun main() -> i32 {\n    S s = S{ a: true }\n    return 0\n}"),
    ("E2006", "auto g = 5\nfun main() -> i32 {\n    return 0\n}"),
    ("E2006", "fun main() -> i32 {\n    text a = \"x\"\n    if a < 3 { return 1 }\n    return 0\n}"),
    ("E2006", "fun main() -> i32 {\n    f64 x = 1.5\n    i64 r = cast<i64>(x << 2)\n    return 0\n}"),
    ("E2007", "struct S { i64 a }\nfun main() -> i32 {\n    S s = S{ a: 1 }\n    return cast<i32>(s.b)\n}"),
    ("E2007", "fun main() -> i32 {\n    i64 a = 1\n    i64 b = a[0]\n    return 0\n}"),
    ("E2008", "class C {\n    i64 v\n    constructor(i64 x) { this.v = x }\n}\nfun main() -> i32 {\n    C c = C(1, 2)\n    return 0\n}"),
    ("E2008", "enum E { A(i64), B }\nfun main() -> i32 {\n    E e = E.A(1, 2)\n    return 0\n}"),
    ("E2010", "fun f() -> i64 {\n    return\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2010", "fun f() -> void {\n    return 5\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2010", "fun f() -> i64 {\n    return \"no\"\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2011", "fun f(i64 a) -> i64 {\n    if a > 0 { return 1 }\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2012", "fun main() -> i32 {\n    text t = \"x\"\n    if t { return 1 }\n    return 0\n}"),
    ("E2013", "fun main() -> i32 {\n    i64 a = 1\n    i64* p = &a\n    i64 b = ~p\n    return 0\n}"),
    ("E2013", "fun main() -> i32 {\n    i64 a = 1\n    u8* p = cast<u8*>(&a)\n    return 0\n}"),
    ("E2014", "enum E { A(i64), B, C }\nfun f(E e) -> i64 {\n    switch e {\n        A(x) => return x\n        B => return 1\n    }\n    return 0\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2015", "fun main() -> i32 {\n    i64 a = 5\n    i64[] s = a[0..1]\n    return 0\n}"),
    ("E2016", "fun main() -> i32 {\n    i64 a = 5\n    for x in a { }\n    return 0\n}"),
    ("E2016", "fun main() -> i32 {\n    for i in 0..1.5 { }\n    return 0\n}"),
    ("E2018", "fun main() -> i32 {\n    i64 a = 5\n    switch a {\n        _ => return 1\n    }\n    return 0\n}"),
    ("E2023", "class Buf {\n    i64 n\n    destructor() -> void { }\n}\nfun pass(Buf b) -> Buf {\n    return b\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2024", "class Buf {\n    i64 n\n    destructor() -> void { }\n}\nfun main() -> i32 {\n    Buf a = Buf()\n    auto f = |i64 y| => y + a.n\n    return 0\n}"),
    ("E2024", "class Buf {\n    i64 n\n    destructor() -> void { }\n}\nfun main() -> i32 {\n    Buf[2] bufs\n    for b in bufs { }\n    return 0\n}"),
    ("E1501", "class C {\n    i64 v\n    fun clone() -> i64 { return 1 }\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2007", "fun main() -> i32 {\n    text t = \"hi\"\n    i64 n = t.len\n    return 0\n}"),
    ("E2007", "fun main() -> i32 {\n    i64 a = 1\n    i64 b = a.x\n    return 0\n}"),
    ("E2007", "class C {\n    i64 v\n}\nfun main() -> i32 {\n    C c = C()\n    c.w = 3\n    return 0\n}"),
    ("E2003", "fun g(i64 a) -> i64 { return a }\nfun g(text t) -> i64 { return 7 }\nfun main() -> i32 {\n    return 0\n}"),
    # Found by fuzz_crash.py: these used to hang or overflow the compiler's stack.
    ("E2019", "struct P {\n    P a\n    P b\n}\nfun shift(P p) -> P {\n    return p\n}\nfun main() -> i32 {\n    return 0\n}"),
    ("E2019", "struct A { B b }\nstruct B { A a }\nfun main() -> i32 {\n    return 0\n}"),
    ("E2019", "type A = B\ntype B = A\nfun f(A x) -> i64 { return 0 }\nfun main() -> i32 {\n    return 0\n}"),
    ("E2019", "type Op = func<(Op) -> i64>\nfun f(Op x) -> i64 { return 0 }\nfun main() -> i32 {\n    return 0\n}"),
    ("E1105", "func<i64> x\nfun main() -> i32 {\n    return 0\n}"),
]


def gen_errors_all():
    out = []
    for i, (code, body) in enumerate(ERROR_CASES):
        src = "module main\n\n// expect-error: %s\n\n%s\n" % (code, body)
        out.append((src, 1))
    return out


CATEGORIES_EXT = {
    "raii": (gen_raii, 60),
    "sumtypes": (gen_sumtypes, 60),
    "generics": (gen_generics, 40),
    "wide": (gen_wide, 40),
}


from gen_aggr import gen_aggr  # noqa: E402

CATEGORIES_EXT["aggr"] = (gen_aggr, 80)

from gen_comptime import gen_comptime  # noqa: E402

CATEGORIES_EXT["comptime"] = (gen_comptime, 120)

from gen_strings import gen_strings  # noqa: E402

CATEGORIES_EXT["strings"] = (gen_strings, 60)

from gen_closures import gen_closures, gen_operators  # noqa: E402

CATEGORIES_EXT["closures"] = (gen_closures, 60)
CATEGORIES_EXT["operators"] = (gen_operators, 60)
