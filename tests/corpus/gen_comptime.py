"""Corpus category `comptime`: random structured functions marked
[comptime(on)], each called once with constant arguments (evaluated by the
compiler's compile-time VM) and once with run-time values (compiled code).
Both must equal the oracle, which makes this a differential test of the VM
against the backends."""

import gen
from gen import Checks, hexu, lit, program


class PureCtrl(gen.Ctrl):
    """The ctrl generator without the global side-effect counter, which a
    compile-time function cannot touch."""

    def cond(self, scope, depth):
        rng = self.rng
        r = rng.random()
        if depth > 0 and r < 0.15:
            return ("and", self.cond(scope, depth - 1), self.cond(scope, depth - 1))
        if depth > 0 and r < 0.3:
            return ("or", self.cond(scope, depth - 1), self.cond(scope, depth - 1))
        if depth > 0 and r < 0.37:
            return ("not", self.cond(scope, depth - 1))
        return ("cmp", rng.choice(list(gen.CMP)), self.expr(scope, 2), self.expr(scope, 2))


def gen_comptime(rng, idx):
    for _attempt in range(50):
        c = PureCtrl(rng)
        callable_ = []
        for i in range(rng.randint(1, 4)):
            callable_.append(c.make_function("f%d" % i, rng.randint(1, 4), list(callable_)))
        top = callable_[-1]
        checks = Checks()
        ok = True
        for j in range(4):
            args = [rng.choice([0, 1, -1, 5, 1000, -77777, rng.getrandbits(40)]) for _ in top[1]]
            st = {"ticks": 0, "steps": 0}
            try:
                res = c.call(top[0], args, st)
            except OverflowError:
                ok = False
                break
            checks.raw("    u64 x%d = %s" % (j, hexu(res)))
            # Constant arguments: folded by the compile-time VM.
            checks.fail("cast<u64>(%s(%s)) != x%d" % (top[0], ", ".join(lit(a) for a in args), j))
            # The same call with run-time values.
            names = []
            for k, a in enumerate(args):
                checks.raw("    i64 a%d_%d = %s" % (j, k, lit(a)))
                names.append("a%d_%d" % (j, k))
            checks.raw("    i64 r%d = %s(%s)" % (j, top[0], ", ".join(names)))
            checks.fail("cast<u64>(r%d) != x%d" % (j, j))
        if not ok:
            continue
        decls = [line.replace("fun f", "fun [comptime(on)] f", 1) if line.startswith("fun f") else line
                 for line in c.render()]
        return program(["Generated: [comptime(on)] functions, each called with constants",
                        "(compile-time VM) and with run-time values (compiled code)."],
                       decls, checks)
    raise RuntimeError("could not generate a terminating comptime program")
