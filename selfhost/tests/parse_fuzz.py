"""Fuzzes stage1's parser against stage0's (`--dump-ast` must match).

Programs come from a small Insty grammar (every declaration and statement
kind, generics closed by `>>`, lambdas, multi-pattern switch arms, string
interpolation with nested expressions, `#if`, struct literals in conditions,
compound assignment), and about half of them are then damaged by deleting,
duplicating or inserting tokens, so error recovery is compared too.

`--mode dump-sema` compares `--dump-sema` (for x86_64_windows) instead: the
same programs, through sema. Nearly all of them are wrong, which is the point:
sema's error paths are compared.

    python selfhost/tests/parse_fuzz.py --stage0 build-local/insty.exe \
        --stage1 build-local/insty1.exe [--count 500] [--seed 1] [--out DIR]
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile

# Every process this script starts runs under resource limits (tools/sandbox.py),
# so a runaway compiler fails on its own instead of exhausting the machine.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))), "tools"))
import sandbox  # noqa: E402

NAMES = ["a", "b", "x", "count", "this", "Vector", "io", "k", "asm", "in", "_"]
TYPES = ["i32", "i64", "u8", "text", "bool", "f64", "Point", "Vector<i64>",
         "Vector<Vector<i64>>", "StringMap<Vector<i64>>", "i64*", "u8[]", "i32[4]",
         "(i64, text)", "func<(i64) -> i64>", "closure<(i64, i64) -> bool>",
         "volatile u32*", "Pair<A, Vector<B>>", "std.Thing"]


class Gen:
    def __init__(self, rng):
        self.r = rng
        self.depth = 0

    def pick(self, xs):
        return self.r.choice(xs)

    def ty(self):
        return self.pick(TYPES)

    def name(self):
        return self.pick(NAMES)

    def expr(self):
        self.depth += 1
        try:
            if self.depth > 4:
                return self.atom()
            k = self.r.randrange(16)
            if k < 4:
                return self.atom()
            if k == 4:
                return "%s %s %s" % (self.expr(), self.pick(
                    ["+", "-", "*", "/", "%", "==", "!=", "<", ">", "<=", ">=", "&&",
                     "||", "&", "|", "^", "<<", ">>"]), self.expr())
            if k == 5:
                return "%s(%s)" % (self.name(), ", ".join(self.expr() for _ in range(self.r.randrange(3))))
            if k == 6:
                return "%s.%s" % (self.atom(), self.pick(["len", "x", "0", "get(1)", "ptr"]))
            if k == 7:
                return "%s[%s]" % (self.atom(), self.pick([self.expr(), "1..2", "..", "a..", "..b"]))
            if k == 8:
                return self.pick(["-", "!", "&", "~"]) + self.atom()
            if k == 9:
                return "cast<%s>(%s)" % (self.ty(), self.expr())
            if k == 10:
                return "%s<%s>(%s)" % (self.pick(["pick", "Vector", "id"]), self.ty(), self.expr())
            if k == 11:
                return "|%s %s| => %s" % (self.ty(), self.name(), self.expr())
            if k == 12:
                return "Point{ x: %s, y: %s }" % (self.expr(), self.expr())
            if k == 13:
                return "(%s, %s)" % (self.expr(), self.expr())
            if k == 14:
                return "[%s]" % ", ".join(self.expr() for _ in range(self.r.randrange(4)))
            return self.pick(["new Point", "new i32[8]", "new Vector<i64>()", "@clone(a)",
                              "@malloc<u8>(8)", "delete p", 'asm("nop")', "E.Lit(1)",
                              "std::io::x", "{ k: 1, j: 2 }"])
        finally:
            self.depth -= 1

    def atom(self):
        return self.pick(["1", "0xFF", "1_000", "2.5", "1e3", "'a'", "'\\n'", "true",
                          "false", '"plain"', '"x=$x y=${a + b}"', '"${f("q")} and $k.len"',
                          '"$a(1) ${[1,2]}"', "`raw`", 'b"bytes"', "this", "a", "b",
                          "count", "(a)", "()"])

    def stmt(self):
        self.depth += 1
        try:
            k = self.r.randrange(18) if self.depth < 4 else self.r.randrange(6)
            if k == 0:
                return "%s %s = %s" % (self.ty(), self.name(), self.expr())
            if k == 1:
                return "%s = %s" % (self.name(), self.expr())
            if k == 2:
                return "%s %s %s" % (self.pick(["a", "p.x", "arr[k]", "f(1)"]),
                                     self.pick(["+=", "-=", "<<=", "|=", "++", "--"]), self.expr())
            if k == 3:
                return "return %s" % self.pick(["", self.expr()])
            if k == 4:
                return self.pick(["break", "skip", "x++", "a--b", "f(a)"])
            if k == 5:
                return self.expr()
            if k == 6:
                return "if %s %s else %s" % (self.cond(), self.block(), self.pick([self.block(), "if a " + self.block()]))
            if k == 7:
                return "while %s %s" % (self.cond(), self.block())
            if k == 8:
                return "for %s in %s %s" % (self.name(), self.pick(["0..n", "xs", "a..b", "Point{x:1}"]), self.block())
            if k == 9:
                return "loop " + self.block()
            if k == 10:
                return "when %s %s" % (self.cond(), self.block())
            if k == 11:
                arms = []
                for _ in range(self.r.randrange(1, 4)):
                    pat = self.pick(["A", "B(x)", "C(x, y)", "A | B", "A\n        | B | C", "_", "A(x) | B"])
                    arms.append("        %s => %s" % (pat, self.pick([self.stmt(), self.block()])))
                return "switch %s {\n%s\n    }" % (self.atom(), "\n".join(arms))
            if k == 12:
                return "unsafe " + self.block()
            if k == 13:
                return "(%s, %s) = %s" % (self.pick(["i32 a", "b", "Vector<i64> v"]), self.name(), self.expr())
            if k == 14:
                return "#if @targetIs(\"windows\") %s #else %s" % (self.block(), self.block())
            if k == 15:
                return "const %s %s = %s" % (self.ty(), self.name(), self.expr())
            if k == 16:
                return "asm [keep(rax)](\n    mov rax, 1 ; it's a comment)\n)"
            return "%s\n        %s" % (self.expr(), self.pick(["&& b", "+ 1", ""]))
        finally:
            self.depth -= 1

    def cond(self):
        return self.pick([self.expr(), "f(Point{ x: 1 })", "a == b", "(Point{x: 1}).x"])

    def block(self):
        n = self.r.randrange(0, 4)
        if n == 0 and self.r.random() < 0.3:
            return "{}"
        return "{\n" + "\n".join("        " + self.stmt() for _ in range(n)) + "\n    }"

    def decl(self):
        k = self.r.randrange(12)
        attrs = self.pick(["", "[inline(on)] ", "[name(x), mangle(off)] ", "[comptime(on)] "])
        if k < 3:
            params = ", ".join("%s %s" % (self.ty(), self.name()) for _ in range(self.r.randrange(3)))
            ret = self.pick(["", " -> " + self.ty()])
            gen = self.pick(["", "<T>", "<A, B>"])
            return "%sfun %s%s(%s)%s %s" % (self.pick(["", "export "]) + attrs, self.name(), gen, params, ret, self.block())
        if k == 3:
            return "extern fun %s%s(%s) -> %s" % (attrs, self.name(), "i64 a", self.ty())
        if k == 4:
            return "struct %s%s {\n    %s\n}" % (attrs, self.name(), "\n    ".join(
                "%s %s%s" % (self.ty(), self.name(), self.pick(["", ","])) for _ in range(self.r.randrange(3))) +
                self.pick(["", "\n    fun bad() -> i32 { return 1 }"]))
        if k == 5:
            members = ["%s %s" % (self.ty(), self.name()), "constructor(i64 v) " + self.block(),
                       "destructor() -> void " + self.block(), "fun get() -> i64 " + self.block(),
                       "operator +(P o) -> i64 " + self.block(), "operator [](i64 i) -> i64 " + self.block(),
                       "[unsafe(on)] fun raw() -> void {}", "?? junk"]
            return "class %s%s {\n    %s\n}" % (self.name(), self.pick(["", "<T>"]), "\n    ".join(
                self.pick(members) for _ in range(self.r.randrange(4))))
        if k == 6:
            return "enum %s%s {\n    %s\n}" % (self.name(), self.pick(["", " : u8"]), ",\n    ".join(
                self.pick(["A", "B = 5", "C = -1", "D(i64, Vector<i64>)", "E(Expr*)", "F = x"])
                for _ in range(self.r.randrange(1, 4))))
        if k == 7:
            return "type %s = %s" % (self.name(), self.ty())
        if k == 8:
            return self.pick(["import std::io", "import std::str as s", "import std::io.{print, println}",
                              "import std::fmt*", "import a::b as c"])
        if k == 9:
            return "#if @targetIs(\"wasm\") {\n    import wasi::io\n} #else if a {\n    fun g() {}\n} #else {\n    %s\n}" % self.stmt()
        if k == 10:
            return 'section ".init" {\n    fun early() {}\n}'
        return "%s %s = %s" % (self.ty(), self.name(), self.expr())

    def program(self):
        head = self.pick(["module main\n\n", "module a.b\n", "", "module\n"])
        return head + "\n\n".join(self.decl() for _ in range(self.r.randrange(1, 6))) + "\n"


def damage(rng, src):
    # Token-ish units: split on spaces, then delete / duplicate / insert some.
    parts = src.split(" ")
    for _ in range(rng.randrange(1, 4)):
        if not parts:
            break
        i = rng.randrange(len(parts))
        op = rng.randrange(3)
        if op == 0:
            del parts[i]
        elif op == 1:
            parts.insert(i, parts[i])
        else:
            parts.insert(i, rng.choice(["{", "}", "(", ")", "<", ">>", ",", "=>", "|", "[", "]",
                                        "fun", "if", "=", "\n", "@", "#", ";", ".", "::"]))
    return " ".join(parts)


MODE = ["--dump-ast"]


def dump(exe, path):
    try:
        r = subprocess.run([exe] + MODE + [path], capture_output=True, timeout=60)
    except subprocess.TimeoutExpired:
        return -1, b"<timed out>"
    return r.returncode, r.stdout.replace(b"\r\n", b"\n")


def main():
    sandbox.limit_self()
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage0", required=True)
    ap.add_argument("--stage1", required=True)
    ap.add_argument("--count", type=int, default=500)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--out", default=None)
    ap.add_argument("--mode", default="dump-ast", choices=["dump-ast", "dump-sema"])
    args = ap.parse_args()
    global MODE
    MODE = ["--dump-sema", "--target", "x86_64_windows"] if args.mode == "dump-sema"         else ["--dump-ast"]
    s0, s1 = os.path.abspath(args.stage0), os.path.abspath(args.stage1)
    out_dir = args.out or tempfile.mkdtemp(prefix="parsefuzz-")
    os.makedirs(out_dir, exist_ok=True)
    rng = random.Random(args.seed)
    bad = 0
    for i in range(args.count):
        src = Gen(rng).program()
        if rng.random() < 0.5:
            src = damage(rng, src)
        path = os.path.join(out_dir, "fuzz_%04d.ins" % i)
        with open(path, "w", newline="\n") as f:
            f.write(src)
        a, b = dump(s0, path), dump(s1, path)
        # Both must succeed (sema may also report errors, exit 1): two crashes
        # would otherwise compare equal.
        ok_rc = (0, 1) if args.mode == "dump-sema" else (0,)
        if a == b and a[0] in ok_rc:
            os.remove(path)
            continue
        bad += 1
        la, lb = a[1].split(b"\n"), b[1].split(b"\n")
        line = next((j for j in range(max(len(la), len(lb)))
                     if j >= len(la) or j >= len(lb) or la[j] != lb[j]), 0)
        print("DIFF %s (rc %d vs %d) line %d" % (path, a[0], b[0], line + 1))
        print("  stage0: %r" % (la[line][:200] if line < len(la) else b"<end>"))
        print("  stage1: %r" % (lb[line][:200] if line < len(lb) else b"<end>"))
        if bad >= 10:
            break
    print("%d cases, %d differ (kept in %s)" % (args.count, bad, out_dir))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
