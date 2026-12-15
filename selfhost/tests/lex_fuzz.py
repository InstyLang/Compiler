"""Fuzzes stage1's lexer against stage0's with random, mostly malformed input.

Each file is a random sequence of fragments chosen to hit the lexer's edges
(unterminated literals, `${...}` with nested quotes and missing braces, bad
escapes, asm blocks with and without `[keep(...)]`, raw and byte strings, NUL
and non-ASCII bytes, CRLF, every operator pairing). Both compilers must print
identical `--emit-tokens` output.

    python selfhost/tests/lex_fuzz.py --stage0 build-local/insty.exe \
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

OPS = ["(", ")", "{", "}", "[", "]", ",", ".", "..", ":", "::", ";", "->", "=>",
       "=", "==", "!=", "<", ">", "<=", ">=", "<<", ">>", "<<=", ">>=", "+", "-",
       "*", "/", "%", "&", "|", "^", "~", "!", "&&", "||", "@", "#", "$", "+=",
       "-=", "*=", "/=", "%=", "&=", "|=", "^=", "++", "--", "|=>", "?", "\\"]
WORDS = ["module", "fun", "asm", "if", "else", "return", "x", "_y1", "asmx",
         "b", "for", "in", "true", "this", "constructor", "Vector", "i64"]


def fragment(rng):
    k = rng.randrange(22)
    if k == 0:
        return rng.choice(WORDS)
    if k == 1:
        return rng.choice(["0", "42", "1_000", "0x", "0xFF_ff", "0X1g", "1.5", "1.",
                           "1.5e3", "1e", "1e+", "2E-7", "3e+x", ".5", "1..4", "9_._1"])
    if k == 2:
        body = "".join(rng.choice(["a", "\\n", "\\t", "\\x41", "\\x4", "\\q", "\\\\",
                                   "\\\"", "\\'", "\\0", "$x", "${", "}", "{", "'",
                                   "\\"]) for _ in range(rng.randrange(6)))
        return '"' + body + rng.choice(['"', '"', '"', "", "\n"])
    if k == 3:
        inner = rng.choice(['f("x")', '"}"', "'}'", '"a\\"b"', "a{b}c", '"', "'",
                            "{{", "n + 1", '"\\', "x\n"])
        return '"pre ${' + inner + rng.choice(["}", "", "}}"]) + ' post' + rng.choice(['"', ""])
    if k == 4:
        return "'" + rng.choice(["a", "\\n", "\\'", "\\x41", "\\x", "\\q", "", "ab", "\\"]) + \
            rng.choice(["'", "", "\n"])
    if k == 5:
        return "`" + rng.choice(["raw", "multi\nline", "back\\slash", ""]) + rng.choice(["`", ""])
    if k == 6:
        return 'b"' + rng.choice(["PNG", "\\r\\n", "x"]) + rng.choice(['"', ""])
    if k == 7:
        body = rng.choice(["\n mov rax, 1\n", "; it's ) a comment\n nop\n", "\"str)\" nop",
                           " (nested) ", "", "x\n(y\n"])
        head = rng.choice(["asm(", "asm [keep(rax)](", "asm [keep(rax)]\n(", "asm (",
                           'asm("nop")', "asm()", "asm<i64>(", "asm [keep(rcx)", "asm\n("])
        return head + body + rng.choice([")", "", "))"])
    if k == 8:
        return "// comment " + rng.choice(["", "with \"quote", "and ${"]) + "\n"
    if k == 9:
        return rng.choice([" ", "  ", "\t", "\r\n", "\n", "\n\n", "\r"])
    if k == 10:
        return rng.choice(["\x00", "\xc3\xa9", "\xe6\x97\xa5", "\x7f", "\x01"])
    return rng.choice(OPS)


def make_case(rng):
    parts = [fragment(rng) for _ in range(rng.randrange(1, 40))]
    sep = ["", " ", "\n"]
    out = parts[0]
    for p in parts[1:]:
        out += rng.choice(sep) + p
    return out.encode("latin-1")


def tokens(exe, path):
    try:
        r = subprocess.run([exe, "--emit-tokens", path], capture_output=True, timeout=60)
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
    args = ap.parse_args()
    s0, s1 = os.path.abspath(args.stage0), os.path.abspath(args.stage1)
    out_dir = args.out or tempfile.mkdtemp(prefix="lexfuzz-")
    os.makedirs(out_dir, exist_ok=True)
    rng = random.Random(args.seed)
    bad = 0
    for i in range(args.count):
        path = os.path.join(out_dir, "fuzz_%04d.ins" % i)
        with open(path, "wb") as f:
            f.write(make_case(rng))
        a, b = tokens(s0, path), tokens(s1, path)
        # Both must succeed: two crashes would otherwise compare equal.
        if a == b and a[0] == 0:
            os.remove(path)
            continue
        bad += 1
        la, lb = a[1].split(b"\n"), b[1].split(b"\n")
        line = next((j for j in range(max(len(la), len(lb)))
                     if j >= len(la) or j >= len(lb) or la[j] != lb[j]), 0)
        print("DIFF %s (rc %d vs %d) line %d" % (path, a[0], b[0], line + 1))
        print("  stage0: %r" % (la[line] if line < len(la) else b"<end>"))
        print("  stage1: %r" % (lb[line] if line < len(lb) else b"<end>"))
        if bad >= 10:
            break
    print("%d cases, %d differ (kept in %s)" % (args.count, bad, out_dir))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
