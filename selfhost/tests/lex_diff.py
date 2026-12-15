"""Differential test: stage1 against stage0 (the C++ compiler).

Runs `--emit-tokens` (or `--mode dump-ast`: `--dump-ast`, the parse tree) with
both compilers on every .ins file found under the
given roots (default: the compiler's libs/, tests/ and selfhost/, plus the
Cloud packages) and requires identical output. Line endings are normalized
(stage0 prints through text-mode std::cout).

    python selfhost/tests/lex_diff.py --stage0 build-local/insty.exe \
        --stage1 build-local/insty1.exe [roots...]
"""
import argparse
import os
import subprocess
import sys

# Every process this script starts runs under resource limits (tools/sandbox.py),
# so a runaway compiler fails on its own instead of exhausting the machine.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))), "tools"))
import sandbox  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
COMPILER = os.path.dirname(os.path.dirname(HERE))
DEFAULT_ROOTS = [
    os.path.join(COMPILER, "libs"),
    os.path.join(COMPILER, "tests"),
    os.path.join(COMPILER, "selfhost"),
    os.path.join(os.path.dirname(COMPILER), "Cloud", "libs"),
]


MODE = "--emit-tokens"


def tokens(exe, path):
    try:
        r = subprocess.run([exe, MODE, path], capture_output=True, timeout=60)
    except subprocess.TimeoutExpired:
        return -1, b"<timed out>"
    return r.returncode, r.stdout.replace(b"\r\n", b"\n")


def main():
    sandbox.limit_self()
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage0", required=True)
    ap.add_argument("--stage1", required=True)
    ap.add_argument("--mode", default="emit-tokens", choices=["emit-tokens", "dump-ast"])
    ap.add_argument("roots", nargs="*")
    args = ap.parse_args()
    global MODE
    MODE = "--" + args.mode
    args.stage0 = os.path.abspath(args.stage0)
    args.stage1 = os.path.abspath(args.stage1)

    files = []
    for root in args.roots or DEFAULT_ROOTS:
        if os.path.isfile(root):
            files.append(root)
            continue
        for dp, _, fns in os.walk(root):
            files += [os.path.join(dp, f) for f in fns if f.endswith(".ins")]
    files.sort()

    failures = 0
    for f in files:
        rc0, out0 = tokens(args.stage0, f)
        rc1, out1 = tokens(args.stage1, f)
        # Both must succeed: two crashes (or two kills at a resource limit)
        # would otherwise compare equal.
        if out0 == out1 and rc0 == rc1 == 0:
            continue
        failures += 1
        a, b = out0.split(b"\n"), out1.split(b"\n")
        line = next((i for i in range(max(len(a), len(b)))
                     if i >= len(a) or i >= len(b) or a[i] != b[i]), None)
        print("DIFF %s (rc %d vs %d)" % (f, rc0, rc1))
        if line is not None:
            print("  line %d" % (line + 1))
            print("  stage0: %r" % (a[line] if line < len(a) else b"<end>"))
            print("  stage1: %r" % (b[line] if line < len(b) else b"<end>"))
    print("%d files, %d differ" % (len(files), failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
