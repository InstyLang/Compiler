#!/usr/bin/env python3
"""Mutation fuzzer for compiler robustness.

Takes corpus programs, applies random edits (delete/duplicate/swap lines,
drop/duplicate/replace tokens, truncate) and compiles each mutant. A mutant does
not have to be a valid program: the compiler may reject it, but it must not
crash, hang, or report an AddressSanitizer error (use an ASan build of insty
for the last). Crashing mutants are saved for reduction.

    python tests/corpus/fuzz_crash.py --insty build-asan/insty.exe --count 2000 --out crashes/
"""

import argparse
import concurrent.futures as cf
import os
import random
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOKEN = re.compile(r"[A-Za-z_][A-Za-z0-9_]*|\d+(?:\.\d+)?|::|->|=>|\.\.|[{}()\[\]<>,.;:=+\-*/%&|^!~@$\"]")
SNIPPETS = ["{", "}", "(", ")", "[", "]", "<", ">", ",", "=", "+", "*", "::", "->", "=>", ".", "..",
            "fun", "return", "if", "else", "while", "for", "in", "loop", "break", "skip", "switch",
            "struct", "class", "enum", "type", "unsafe", "cast<i64>", "new", "delete", "@hash(",
            "\"", "$", "0", "1", "-1", "i64", "u8", "i128", "f32", "text", "T", "auto", "this",
            "constructor", "operator", "[comptime(on)]", "#if", "@targetIs(\"wasm\")"]


def mutate(rng, src):
    lines = src.split("\n")
    for _ in range(rng.randint(1, 4)):
        r = rng.random()
        if not lines:
            break
        i = rng.randrange(len(lines))
        if r < 0.2:
            del lines[i]
        elif r < 0.3:
            lines.insert(i, lines[rng.randrange(len(lines))])
        elif r < 0.4:
            j = rng.randrange(len(lines))
            lines[i], lines[j] = lines[j], lines[i]
        elif r < 0.45:
            lines = lines[:i]
        else:
            toks = [(m.start(), m.end()) for m in TOKEN.finditer(lines[i])]
            if not toks:
                continue
            a, b = rng.choice(toks)
            line = lines[i]
            rr = rng.random()
            if rr < 0.35:
                lines[i] = line[:a] + line[b:]
            elif rr < 0.6:
                lines[i] = line[:b] + " " + line[a:b] + line[b:]
            else:
                lines[i] = line[:a] + rng.choice(SNIPPETS) + line[b:]
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--insty", required=True)
    ap.add_argument("--count", type=int, default=1000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--out", default=os.path.join(tempfile.gettempdir(), "insty-fuzz-crashes"))
    ap.add_argument("--target", default="x86_64_windows")
    ap.add_argument("--full", action="store_true", help="run the backend too, not just --check")
    args = ap.parse_args()

    seeds = []
    for dp, _, fns in os.walk(os.path.join(HERE, "generated")):
        for fn in fns:
            if fn.endswith(".ins"):
                seeds.append(os.path.join(dp, fn))
    seeds.sort()
    os.makedirs(args.out, exist_ok=True)
    work = tempfile.mkdtemp(prefix="insty-fuzz-")
    env = dict(os.environ)
    env.setdefault("ASAN_OPTIONS", "detect_odr_violation=0")

    def one(i):
        rng = random.Random("%d/%d" % (args.seed, i))
        seed = rng.choice(seeds)
        src = mutate(rng, open(seed, encoding="utf-8").read())
        path = os.path.join(work, "m%06d.ins" % i)
        with open(path, "w", newline="\n", encoding="utf-8") as f:
            f.write(src)
        cmd = [os.path.abspath(args.insty), "--target", args.target]
        cmd += ["-o", path + ".out"] if args.full else ["--check"]
        cmd.append(path)
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, errors="replace",
                               timeout=60, env=env)
            rc, log = r.returncode, r.stdout + r.stderr
        except subprocess.TimeoutExpired:
            rc, log = None, "TIMEOUT"
        bad = None
        if rc is None:
            bad = "timeout"
        elif "AddressSanitizer" in log:
            bad = "asan"
        elif rc < 0 or rc >= 0xC0000000 or rc in (134, 139):
            bad = "crash rc=%d" % rc
        for ext in ("", ".out"):
            try:
                if not bad or ext:
                    os.remove(path + ext)
            except OSError:
                pass
        if bad:
            keep = os.path.join(args.out, "%s_%06d.ins" % (bad.split()[0], i))
            with open(keep, "w", newline="\n", encoding="utf-8") as f:
                f.write(src)
            first = next((l for l in log.splitlines() if "ERROR" in l or "SUMMARY" in l), log[-200:])
            return (i, bad, os.path.relpath(seed, HERE), keep, first.strip())
        return None

    found = []
    with cf.ThreadPoolExecutor(args.jobs) as ex:
        for res in ex.map(one, range(args.count)):
            if res:
                found.append(res)
                print("%s: %s (from %s) -> %s\n    %s" % (res[1], res[0], res[2], res[3], res[4][:200]))
    print("%d mutants, %d problems (saved in %s)" % (args.count, len(found), args.out))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
