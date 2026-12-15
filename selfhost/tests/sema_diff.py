"""Differential test for sema: stage1 against stage0, via `--dump-sema`.

Both compilers check every .ins file under the given roots (default: as
lex_diff.py) for one target and print, for each module of the import closure,
its tree annotated with what sema recorded per node, then its declaration
tables, generic instances and diagnostics (format: src/compiler/ast_dump.cpp).

Sema is ported in stages, so the comparison can be narrowed:

    --sections tree,functions     compare only these sections (default: all)
    --plain                       drop the per-node annotations (type, call
                                  target, insize/inalign, comptime) from trees
    --prefix                      per module and section, stage1's lines must
                                  only be a prefix of stage0's: what a port of
                                  the declarations pre-pass can be held to
                                  while function bodies are not checked (body
                                  checking only appends records and
                                  diagnostics). Modules are compared pairwise;
                                  stage1 may print more (stage0 stops at the
                                  first module with errors). A module that
                                  imports records an earlier module made while
                                  checking bodies can still fail.

    python selfhost/tests/sema_diff.py --stage0 build-local/insty.exe \
        --stage1 build-local/insty1.exe [--target x86_64_windows] [roots...]
"""
import argparse
import os
import re
import subprocess
import sys
from multiprocessing.pool import ThreadPool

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
SECTIONS = ["tree", "functions", "structs", "classes", "enums", "sumtypes", "globals",
            "instantiations", "classinstantiations", "diagnostics"]

QUOTED = r'"(?:[^"\\]|\\.)*"'
# The annotations sit between a node's range and its own keys.
ANNOTATION = re.compile(r'(\d+:\d+\.\.\d+:\d+)((?: :%s| ->%s| insize=%s| inalign=%s| comptime)+)'
                        % (QUOTED, QUOTED, QUOTED, QUOTED))
SECTION_HEAD = re.compile(r'^### (\w+)')


def normalize(out, sections, plain):
    keep = []
    current = None
    for line in out.split("\n"):
        if line.startswith("# sema for "):
            # Paths are compared resolved and case-folded: the two compilers
            # canonicalize them through different APIs.
            path = os.path.normcase(os.path.abspath(line[len("# sema for "):]))
            keep.append("# sema for " + path)
            current = None
            continue
        m = SECTION_HEAD.match(line)
        if m:
            current = m.group(1)
        if current is not None and current not in sections:
            continue
        if plain:
            line = ANNOTATION.sub(r"\1", line)
        keep.append(line)
    return "\n".join(keep)


def split_modules(out, sections):
    """[(path, {section: [lines]})] for the sections asked for, blank lines dropped."""
    mods = []
    current = None
    for line in out.split("\n"):
        if line.startswith("# sema for "):
            mods.append((os.path.normcase(os.path.abspath(line[len("# sema for "):])), {}))
            current = None
            continue
        m = SECTION_HEAD.match(line)
        if m:
            current = m.group(1)
            if mods and current in sections:
                mods[-1][1][current] = []
            continue
        if mods and current in sections and line:
            mods[-1][1][current].append(line)
    return mods


def prefix_problem(out0, out1, sections):
    """None when every stage1 section is a prefix of stage0's, else a description."""
    m0, m1 = split_modules(out0, sections), split_modules(out1, sections)
    if len(m1) < len(m0):
        return "stage1 printed %d modules, stage0 %d" % (len(m1), len(m0))
    for (p0, s0), (p1, s1) in zip(m0, m1):
        if p0 != p1:
            return "module order: %s vs %s" % (p0, p1)
        for sec in sections:
            l0, l1 = s0.get(sec, []), s1.get(sec, [])
            if l1 != l0[:len(l1)]:
                j = next(i for i in range(len(l1)) if i >= len(l0) or l0[i] != l1[i])
                return "%s, %s record %d\n  stage0: %s\n  stage1: %s" % (
                    os.path.basename(p0), sec, j,
                    l0[j][:240] if j < len(l0) else "<end>", l1[j][:240])
    return None


def dump(exe, target, path):
    try:
        r = subprocess.run([exe, "--dump-sema", "--target", target, path],
                           capture_output=True, timeout=120)
    except subprocess.TimeoutExpired:
        return -1, "<timed out>"
    return r.returncode, r.stdout.replace(b"\r\n", b"\n").decode("utf-8", "replace")


def main():
    sandbox.limit_self()
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage0", required=True)
    ap.add_argument("--stage1", required=True)
    ap.add_argument("--target", default="x86_64_windows")
    ap.add_argument("--sections", default=",".join(SECTIONS))
    ap.add_argument("--plain", action="store_true")
    ap.add_argument("--prefix", action="store_true")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--max-report", type=int, default=10)
    ap.add_argument("roots", nargs="*")
    args = ap.parse_args()
    sections = [s for s in args.sections.split(",") if s]
    for s in sections:
        if s not in SECTIONS:
            ap.error("unknown section %r (known: %s)" % (s, ", ".join(SECTIONS)))
    s0, s1 = os.path.abspath(args.stage0), os.path.abspath(args.stage1)

    files = []
    for root in args.roots or DEFAULT_ROOTS:
        if os.path.isfile(root):
            files.append(root)
            continue
        for d, _, names in os.walk(root):
            files += [os.path.join(d, n) for n in names if n.endswith(".ins")]
    files.sort()

    def one(path):
        a = dump(s0, args.target, path)
        b = dump(s1, args.target, path)
        return path, a, b

    bad = 0
    with ThreadPool(max(1, args.jobs)) as pool:
        for path, (rc0, out0), (rc1, out1) in pool.imap(one, files):
            if args.prefix:
                if rc1 not in (0, 1):
                    problem = "stage1 crashed (rc %#x)" % (rc1 & 0xffffffff)
                else:
                    problem = prefix_problem(normalize(out0, sections, args.plain),
                                             normalize(out1, sections, args.plain), sections)
                if problem is None:
                    continue
                bad += 1
                if bad <= args.max_report:
                    print("NOT A PREFIX %s: %s" % (path, problem))
                continue
            n0 = normalize(out0, sections, args.plain)
            n1 = normalize(out1, sections, args.plain)
            # Exit status 0 or 1 (the program has errors) is a result; anything
            # else is a crash, which must not count as agreement.
            if n0 == n1 and rc0 == rc1 and rc0 in (0, 1):
                continue
            bad += 1
            if bad > args.max_report:
                continue
            la, lb = n0.split("\n"), n1.split("\n")
            j = next((i for i in range(max(len(la), len(lb)))
                      if i >= len(la) or i >= len(lb) or la[i] != lb[i]), 0)
            print("DIFF %s (rc %d vs %d) line %d" % (path, rc0, rc1, j + 1))
            print("  stage0: %s" % (la[j][:240] if j < len(la) else "<end>"))
            print("  stage1: %s" % (lb[j][:240] if j < len(lb) else "<end>"))
    print("%d files, %d differ" % (len(files), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
