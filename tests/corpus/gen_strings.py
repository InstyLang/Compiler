"""Corpus category `strings`: std::string's String and std::str's text helpers
driven by random edits and queries, checked against Python's str. Hashes are
checked against @hash of the same literal, which the compiler folds at compile
time: the run-time and compile-time hash must agree on every target."""

from gen import Checks, lit, program

ALPHABET = "abcab xyz-019"


def word(rng, lo=0, hi=8):
    return "".join(rng.choice(ALPHABET) for _ in range(rng.randint(lo, hi)))


def gen_strings(rng, idx):
    checks = Checks()
    L = checks.lines
    model = ""
    L.append("    String s = String()")
    for _ in range(rng.randint(25, 70)):
        r = rng.random()
        if r < 0.25:
            w = word(rng)
            model += w
            L.append('    s.append("%s")' % w)
        elif r < 0.35:
            n = rng.choice([0, 7, -1, -45, 123456789, -(1 << 63), (1 << 63) - 1, rng.randint(-10 ** 6, 10 ** 6)])
            model += str(n)
            L.append("    s.append_int(%s)" % lit(n))
        elif r < 0.42:
            c = rng.choice(ALPHABET)
            model += c
            L.append("    s.push(%d)" % ord(c))
        elif r < 0.45:
            model = ""
            L.append("    s.clear()")
        elif r < 0.52:
            checks.fail("s.len() != %d" % len(model))
        elif r < 0.58:
            checks.fail('!s.equals("%s")' % model)
        elif r < 0.66:
            needle = word(rng, 0, 3) if rng.random() < 0.5 else model[rng.randint(0, len(model)):][:rng.randint(0, 3)]
            checks.fail('s.find("%s") != %s' % (needle, lit(model.find(needle))))
            checks.fail('s.contains("%s") != %s' % (needle, "true" if needle in model else "false"))
        elif r < 0.72:
            p = model[:rng.randint(0, len(model))] if rng.random() < 0.6 else word(rng, 0, 3)
            checks.fail('s.starts_with("%s") != %s' % (p, "true" if model.startswith(p) else "false"))
            q = model[rng.randint(0, len(model)):] if rng.random() < 0.6 else word(rng, 0, 3)
            checks.fail('s.ends_with("%s") != %s' % (q, "true" if model.endswith(q) else "false"))
        elif r < 0.80:
            a = rng.randint(-3, len(model) + 3)
            b = rng.randint(-3, len(model) + 3)
            lo, hi = max(a, 0), min(b, len(model))
            sub = model[lo:hi] if hi > lo else ""
            L.append("    if true {")
            L.append("        String t = s.substring(%s, %s)" % (lit(a), lit(b)))
            checks.raw('        if !t.equals("%s") { return %d }' % (sub, 1 + checks.n % 40))
            checks.n += 1
            checks.raw("        if t.len() != %d { return %d }" % (len(sub), 1 + checks.n % 40))
            checks.n += 1
            L.append("    }")
        elif r < 0.85 and model:
            i = rng.randrange(len(model))
            checks.fail("s.byte_at(%d) != %d" % (i, ord(model[i])))
        elif r < 0.90:
            # A clone is independent of the original.
            extra = word(rng, 1, 4)
            L.append("    if true {")
            L.append("        String c = s.clone()")
            L.append('        c.append("%s")' % extra)
            checks.raw('        if !c.equals("%s") { return %d }' % (model + extra, 1 + checks.n % 40))
            checks.n += 1
            L.append("    }")
            checks.fail('!s.equals("%s")' % model)
        else:
            # Run-time hash vs the compile-time fold of the same literal.
            checks.fail('s.hash() != @hash("%s")' % model)
    # text helpers of std::str on the final contents
    L.append("    text t = s.cstr()")
    checks.fail("str.len(t) != %d" % len(model))
    other = word(rng)
    cmpv = (model > other) - (model < other)
    checks.fail('str.cmp(t, "%s") != %s' % (other, lit(cmpv)))
    checks.fail('str.eq(t, "%s") != %s' % (other, "true" if model == other else "false"))
    for c in "ab z-":
        checks.fail("str.index_of(t, %d) != %s" % (ord(c), lit(model.find(c))))
        checks.fail("str.last_index_of(t, %d) != %s" % (ord(c), lit(model.rfind(c))))
        checks.fail("str.count_byte(t, %d) != %d" % (ord(c), model.count(c)))
    checks.fail('"<${t}>" != "<%s>"' % model)
    # to_i64 round trip
    for _ in range(4):
        n = rng.choice([0, 1, -1, 42, -999999, (1 << 63) - 1, -(1 << 63) + 1, rng.randint(-10 ** 12, 10 ** 12)])
        checks.fail('str.to_i64("%d") != %s' % (n, lit(n)))
    return program(["Generated: std::string String edits and queries and std::str helpers,",
                    "checked against Python's str; run-time vs compile-time @hash."],
                   [], checks, imports=["std::string", "std::str"])
