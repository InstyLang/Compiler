#!/usr/bin/env python3
"""Builds and runs the Insty test corpus on every available target.

Each program is compiled for each requested target and optimization level, run,
and its exit status compared with the expectation (42 unless the file says
otherwise). Directives, read from `//` comments in the first 30 lines:

    // expect: N             exit status (default 42)
    // expect-error: E2005   compilation must fail and mention this code
    // targets: windows wasm restrict to these targets
    // opts: O0              restrict to these optimization levels
    // flags: --bounds-check extra compiler flags
    // helper-module         not a program: imported by another case

Targets: windows (PE, run natively; Windows hosts only), linux (ELF, run
natively on Linux or through WSL on Windows), wasm (wasm32_wasi, through
wasmtime). Unavailable targets are skipped with a note.

    python tests/corpus/run.py --insty build/insty.exe
    python tests/corpus/run.py --insty build/insty.exe --targets wasm --filter ctrl_00
"""

import argparse
import concurrent.futures as cf
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

# Every process this script starts runs under resource limits (tools/sandbox.py),
# so a runaway compiler fails on its own instead of exhausting the machine.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))), "tools"))
import sandbox  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
TARGET_NAMES = {"windows": "x86_64_windows", "linux": "x86_64_linux", "wasm": "wasm32_wasi"}
EXT = {"windows": ".exe", "linux": ".elf", "wasm": ".wasm"}


def directives(path):
    d = {"expect": 42, "error": None, "targets": None, "opts": None, "flags": [], "helper": False}
    with open(path, encoding="utf-8", errors="replace") as f:
        for _, line in zip(range(30), f):
            if re.match(r"\s*//\s*helper-module", line):
                d["helper"] = True
            m = re.match(r"\s*//\s*(expect|expect-error|targets|opts|flags):\s*(.*)", line)
            if not m:
                continue
            key, val = m.group(1), m.group(2).strip()
            if key == "expect":
                d["expect"] = int(val)
            elif key == "expect-error":
                d["error"] = val
            elif key == "targets":
                d["targets"] = val.split()
            elif key == "opts":
                d["opts"] = val.split()
            elif key == "flags":
                d["flags"] = val.split()
    return d


def to_wsl_path(p):
    p = os.path.abspath(p).replace("\\", "/")
    if len(p) > 1 and p[1] == ":":
        return "/mnt/%s%s" % (p[0].lower(), p[2:])
    return p


def available_targets(requested):
    out, notes = [], []
    for t in requested:
        if t == "windows" and os.name != "nt":
            notes.append("windows: not a Windows host")
            continue
        if t == "wasm" and not shutil.which("wasmtime"):
            notes.append("wasm: wasmtime not on PATH")
            continue
        if t == "linux" and os.name == "nt":
            try:
                r = subprocess.run(["wsl", "-e", "true"], capture_output=True, timeout=60)
                if r.returncode != 0:
                    raise OSError()
            except (OSError, subprocess.TimeoutExpired):
                notes.append("linux: WSL unavailable")
                continue
        out.append(t)
    return out, notes


def compile_one(insty, src, target, opt, flags, out):
    cmd = [insty, "--target", TARGET_NAMES[target], "-" + opt] + flags + ["-o", out, src]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=120)
    except subprocess.TimeoutExpired:
        return None, "compiler timed out"
    return r.returncode, (r.stdout + r.stderr)


def run_native(cmd, timeout=60):
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None
    return r.returncode


def crashed(rc):
    # Windows NTSTATUS crash codes / POSIX signals from the compiler itself.
    return rc is not None and (rc < 0 or rc >= 0xC0000000 or rc in (134, 139))


def main():
    sandbox.limit_self()
    ap = argparse.ArgumentParser()
    ap.add_argument("--insty", required=True)
    ap.add_argument("--targets", default="windows,linux,wasm")
    ap.add_argument("--opts", default="O0,O2")
    # Two at a time by default: each build and run also counts against the
    # sandbox's job-wide memory cap.
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--filter", default="")
    ap.add_argument("--work", default=None, help="directory for build products")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--max-report", type=int, default=60)
    ap.add_argument("--extra-flags", default="",
                    help="compiler flags added to every build, e.g. --bounds-check")
    ap.add_argument("paths", nargs="*")
    args = ap.parse_args()

    insty = os.path.abspath(args.insty)
    roots = args.paths or [os.path.join(HERE, "generated"), os.path.join(HERE, "cases")]
    files = []
    for r in roots:
        if os.path.isfile(r):
            files.append(r)
            continue
        for dp, _, fns in os.walk(r):
            for fn in fns:
                if fn.endswith(".ins") and args.filter in os.path.join(dp, fn):
                    files.append(os.path.join(dp, fn))
    files.sort()
    targets, notes = available_targets(args.targets.split(","))
    for n in notes:
        print("note: skipping " + n)
    opts = args.opts.split(",")
    work = args.work or tempfile.mkdtemp(prefix="insty-corpus-")
    os.makedirs(work, exist_ok=True)

    jobs = []
    for f in files:
        d = directives(f)
        if d["helper"]:
            continue  # imported by another case, not a program of its own
        for t in targets:
            if d["targets"] and t not in d["targets"]:
                continue
            for o in opts:
                if d["opts"] and o not in d["opts"]:
                    continue
                # A compile error does not depend on the optimization level.
                if d["error"] and o != opts[0]:
                    continue
                jobs.append((f, t, o, d))

    failures = []
    linux_runs = []
    passed = 0
    t0 = time.time()

    def job(item):
        f, t, o, d = item
        try:
            rel = os.path.relpath(f, HERE)
        except ValueError:  # another drive
            rel = f
        stem = re.sub(r"[^A-Za-z0-9_]", "_", rel[:-4])
        out = os.path.join(work, "%s.%s.%s%s" % (stem, t, o, EXT[t]))
        rc, log = compile_one(insty, f, t, o, d["flags"] + args.extra_flags.split(), out)
        if d["error"]:
            if rc is None or crashed(rc):
                return ("fail", rel, t, o, "compiler crashed/timed out (rc=%s)\n%s" % (rc, log[-1500:]))
            if rc == 0:
                return ("fail", rel, t, o, "expected error %s, but it compiled" % d["error"])
            if d["error"] not in log:
                return ("fail", rel, t, o, "expected error %s, got:\n%s" % (d["error"], log[-1500:]))
            return ("pass",)
        if rc is None or crashed(rc):
            return ("fail", rel, t, o, "COMPILER CRASH (rc=%s)\n%s" % (rc, log[-1500:]))
        if rc != 0:
            return ("fail", rel, t, o, "compile failed (rc=%d)\n%s" % (rc, log[-1500:]))
        if t == "linux" and os.name == "nt":
            return ("linux", rel, t, o, out, d["expect"])
        if t == "windows" or t == "linux":
            st = run_native([out])
        else:
            st = run_native(["wasmtime", "run", "--dir", os.path.dirname(out), out])
        if not args.keep:
            try:
                os.remove(out)
            except OSError:
                pass
        if st is None:
            return ("fail", rel, t, o, "timed out")
        if st != d["expect"]:
            return ("fail", rel, t, o, "exit status %d (0x%x), expected %d" % (st, st & 0xFFFFFFFF, d["expect"]))
        return ("pass",)

    with cf.ThreadPoolExecutor(args.jobs) as ex:
        for res in ex.map(job, jobs):
            if res[0] == "pass":
                passed += 1
            elif res[0] == "linux":
                linux_runs.append(res[1:])
            else:
                failures.append(res[1:])

    # Linux binaries on a Windows host: one WSL session runs them all.
    if linux_runs:
        script = os.path.join(work, "run_linux.sh")
        with open(script, "w", newline="\n") as s:
            s.write("#!/bin/sh\n")
            for (rel, t, o, out, exp) in linux_runs:
                s.write("chmod +x '%s'; timeout 60 '%s' >/dev/null 2>&1; echo \"$? %s\"\n"
                        % (to_wsl_path(out), to_wsl_path(out), to_wsl_path(out)))
        r = subprocess.run(["wsl", "-e", "sh", to_wsl_path(script)], capture_output=True,
                           text=True, errors="replace")
        status = {}
        for line in r.stdout.splitlines():
            parts = line.split(" ", 1)
            if len(parts) == 2 and parts[0].lstrip("-").isdigit():
                status[parts[1]] = int(parts[0])
        for (rel, t, o, out, exp) in linux_runs:
            st = status.get(to_wsl_path(out))
            if st is None:
                failures.append((rel, t, o, "no result from WSL"))
            elif st == 124:
                failures.append((rel, t, o, "timed out"))
            elif st != exp:
                failures.append((rel, t, o, "exit status %d, expected %d" % (st, exp)))
            else:
                passed += 1
            if not args.keep:
                try:
                    os.remove(out)
                except OSError:
                    pass

    failures.sort()
    for (rel, t, o, why) in failures[:args.max_report]:
        print("FAIL %s [%s -%s]: %s" % (rel, t, o, why.strip()))
    if len(failures) > args.max_report:
        print("... and %d more failures" % (len(failures) - args.max_report))
    print("%d files, %d runs: %d passed, %d failed (%s; %.0fs)" % (
        len(files), len(jobs), passed, len(failures), ",".join(targets), time.time() - t0))
    if not args.keep and not args.work:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
