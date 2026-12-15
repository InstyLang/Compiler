"""Differential test for the backend: stage1 against stage0, via `--dump-mir`.

Both compilers build each program for x86_64_windows with `--dump-mir`, which
prints every function the backend lowers at each pass: `## isel <fn>` (as
instruction selection made it), `## opt <fn>` (after mir_opt), `## ra <fn>`
(the register allocation) and `## post-ra <fn>` (format:
src/backend/mir_dump.cpp). Functions are compared by stage and name, so the
order they are emitted in does not matter; a function stage1 does not print
yet counts as missing, not as a difference. A program using `comptime(on)` is
skipped (and counted) unless `--with-comptime`: stage0 folds those calls
before the backend runs, and stage1 does not fold yet.

    python selfhost/tests/mir_diff.py --stage0 build-local/insty.exe \
        --stage1 build-local/insty1.exe [--stages isel] [--show N] files...
"""
import argparse
import os
import subprocess
import sys
import tempfile
from multiprocessing.pool import ThreadPool

# Every process this script starts runs under resource limits (tools/sandbox.py).
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))), "tools"))
import sandbox  # noqa: E402

STAGES = ["isel", "opt", "ra", "post-ra"]


def sections(text):
    """{(stage, function): body} from a --dump-mir output (trailing blank
    lines dropped: the last section ends with the output's final newline)."""
    out = {}
    key, lines = None, []
    for line in text.split("\n"):
        if line.startswith("## "):
            if key:
                out.setdefault(key, "\n".join(lines).rstrip("\n"))
            stage, _, name = line[3:].partition(" ")
            key, lines = (stage, name), []
            continue
        if key:
            lines.append(line)
    if key:
        out.setdefault(key, "\n".join(lines).rstrip("\n"))
    return out


def dump(exe, path, workdir):
    out_exe = os.path.join(workdir, os.path.basename(exe) + ".out.exe")
    try:
        r = subprocess.run([exe, "--dump-mir", "--target", "x86_64_windows", path,
                            "-o", out_exe], capture_output=True, timeout=300)
    except subprocess.TimeoutExpired:
        return -1, ""
    return r.returncode, r.stdout.replace(b"\r\n", b"\n").decode("utf-8", "replace")


def main():
    sandbox.limit_self()
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage0", required=True)
    ap.add_argument("--stage1", required=True)
    ap.add_argument("--stages", default="isel")
    ap.add_argument("--show", type=int, default=5, help="differences to print")
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--with-comptime", action="store_true")
    ap.add_argument("files", nargs="+")
    args = ap.parse_args()
    stages = [s for s in args.stages.split(",") if s]
    s0, s1 = os.path.abspath(args.stage0), os.path.abspath(args.stage1)
    work = tempfile.mkdtemp(prefix="mirdiff-")
    files, skipped = [], 0
    for f in args.files:
        with open(f, encoding="utf-8", errors="replace") as fh:
            if not args.with_comptime and "comptime(on)" in fh.read():
                skipped += 1
                continue
        files.append(f)

    def one(path):
        d = tempfile.mkdtemp(dir=work)
        return path, dump(s0, path, d), dump(s1, path, d)

    totals = {s: [0, 0, 0] for s in stages}   # same, differ, missing
    shown = 0
    with ThreadPool(max(1, args.jobs)) as pool:
        for path, (rc0, o0), (rc1, o1) in pool.imap(one, files):
            a, b = sections(o0), sections(o1)
            for (stage, name), body in sorted(a.items()):
                if stage not in stages:
                    continue
                other = b.get((stage, name))
                if other is None:
                    totals[stage][2] += 1
                elif other == body:
                    totals[stage][0] += 1
                else:
                    totals[stage][1] += 1
                    if shown < args.show:
                        shown += 1
                        la, lb = body.split("\n"), other.split("\n")
                        j = next((i for i in range(max(len(la), len(lb)))
                                  if i >= len(la) or i >= len(lb) or la[i] != lb[i]), 0)
                        print("DIFF %s: %s %s, line %d" % (os.path.basename(path), stage, name, j + 1))
                        print("  stage0: %s" % (la[j][:200] if j < len(la) else "<end>"))
                        print("  stage1: %s" % (lb[j][:200] if j < len(lb) else "<end>"))
    if skipped:
        print("(%d programs using comptime(on) skipped)" % skipped)
    bad = 0
    for s in stages:
        same, differ, missing = totals[s]
        bad += differ
        print("%-8s %6d same  %6d differ  %6d missing" % (s, same, differ, missing))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
