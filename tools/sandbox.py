"""Resource limits for anything the test tools run, so a runaway compiler or
test program (an infinite loop, unbounded allocation) fails on its own
instead of taking the machine down.

As a library: call `limit_self()` first thing in a test script. The script and
every process it starts afterwards share the limits:

  Windows  the process joins a Job Object: a memory cap per process and for
           the whole job, a CPU-time cap per process, below-normal priority,
           and every member is killed when the script exits.
  POSIX    rlimits (address space, CPU time) inherited by children, and nice.

From the command line it runs one command under the limits:

    python tools/sandbox.py [--mem MB] [--total MB] [--cpu SECONDS] \
        [--timeout SECONDS] -- <command> [args...]

Linux programs run through WSL are outside the Windows job (they live in the
WSL VM, which .wslconfig caps); `ulimit_prefix()` gives the shell prefix that
applies the same caps inside WSL.
"""
import os
import subprocess
import sys

# Defaults sized for a 7.4 GB, 4-core machine with ~2-3 GB usually free: one
# compile stays well under the per-process cap, and the whole job (the script
# and everything it runs at once) stays under what is free.
DEFAULT_MEM_MB = 768         # per process
DEFAULT_TOTAL_MB = 1536      # the whole job (the script and all its children)
DEFAULT_CPU_S = 120          # CPU time per process
DEFAULT_TIMEOUT_S = 300      # wall clock, command-line mode

_job = None                  # keep the job handle alive for the process lifetime


def _limit_windows(mem_mb, total_mb, cpu_s):
    import ctypes
    from ctypes import wintypes as wt

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)

    class IO_COUNTERS(ctypes.Structure):
        _fields_ = [(n, ctypes.c_ulonglong) for n in (
            "ReadOperationCount", "WriteOperationCount", "OtherOperationCount",
            "ReadTransferCount", "WriteTransferCount", "OtherTransferCount")]

    class BASIC(ctypes.Structure):
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64),
                    ("PerJobUserTimeLimit", ctypes.c_int64),
                    ("LimitFlags", wt.DWORD),
                    ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t),
                    ("ActiveProcessLimit", wt.DWORD),
                    ("Affinity", ctypes.c_size_t),
                    ("PriorityClass", wt.DWORD),
                    ("SchedulingClass", wt.DWORD)]

    class EXTENDED(ctypes.Structure):
        _fields_ = [("BasicLimitInformation", BASIC),
                    ("IoInfo", IO_COUNTERS),
                    ("ProcessMemoryLimit", ctypes.c_size_t),
                    ("JobMemoryLimit", ctypes.c_size_t),
                    ("PeakProcessMemoryUsed", ctypes.c_size_t),
                    ("PeakJobMemoryUsed", ctypes.c_size_t)]

    JOB_OBJECT_LIMIT_PROCESS_TIME = 0x2
    JOB_OBJECT_LIMIT_PRIORITY_CLASS = 0x20
    JOB_OBJECT_LIMIT_PROCESS_MEMORY = 0x100
    JOB_OBJECT_LIMIT_JOB_MEMORY = 0x200
    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x2000
    BELOW_NORMAL_PRIORITY_CLASS = 0x4000
    JobObjectExtendedLimitInformation = 9

    k32.CreateJobObjectW.restype = wt.HANDLE
    k32.GetCurrentProcess.restype = wt.HANDLE
    job = k32.CreateJobObjectW(None, None)
    if not job:
        raise OSError(ctypes.get_last_error(), "CreateJobObjectW failed")
    info = EXTENDED()
    info.BasicLimitInformation.LimitFlags = (
        JOB_OBJECT_LIMIT_PROCESS_TIME | JOB_OBJECT_LIMIT_PRIORITY_CLASS |
        JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY |
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE)
    info.BasicLimitInformation.PerProcessUserTimeLimit = int(cpu_s * 10_000_000)  # 100 ns units
    info.BasicLimitInformation.PriorityClass = BELOW_NORMAL_PRIORITY_CLASS
    info.ProcessMemoryLimit = mem_mb * 1024 * 1024
    info.JobMemoryLimit = total_mb * 1024 * 1024
    if not k32.SetInformationJobObject(wt.HANDLE(job), JobObjectExtendedLimitInformation,
                                       ctypes.byref(info), ctypes.sizeof(info)):
        raise OSError(ctypes.get_last_error(), "SetInformationJobObject failed")
    if not k32.AssignProcessToJobObject(wt.HANDLE(job), wt.HANDLE(k32.GetCurrentProcess())):
        raise OSError(ctypes.get_last_error(), "AssignProcessToJobObject failed")
    return job


def _limit_posix(mem_mb, cpu_s):
    import resource
    resource.setrlimit(resource.RLIMIT_AS, (mem_mb * 1024 * 1024,) * 2)
    resource.setrlimit(resource.RLIMIT_CPU, (cpu_s, cpu_s))
    try:
        os.nice(10)
    except OSError:
        pass


def limit_self(mem_mb=DEFAULT_MEM_MB, total_mb=DEFAULT_TOTAL_MB, cpu_s=DEFAULT_CPU_S):
    """Puts this process, and everything it starts from now on, under limits.
    Calling it again is a no-op."""
    global _job
    if _job is not None:
        return
    if os.name == "nt":
        _job = _limit_windows(mem_mb, total_mb, cpu_s)
    else:
        _limit_posix(mem_mb, cpu_s)
        _job = True


def ulimit_prefix(mem_mb=DEFAULT_MEM_MB, cpu_s=DEFAULT_CPU_S):
    """A POSIX shell prefix applying the same per-process caps (for WSL)."""
    return "ulimit -v %d; ulimit -t %d; " % (mem_mb * 1024, cpu_s)


def main(argv):
    import argparse
    ap = argparse.ArgumentParser(description="Run a command under resource limits.")
    ap.add_argument("--mem", type=int, default=DEFAULT_MEM_MB, help="MB per process")
    ap.add_argument("--total", type=int, default=DEFAULT_TOTAL_MB, help="MB for all processes")
    ap.add_argument("--cpu", type=int, default=DEFAULT_CPU_S, help="CPU seconds per process")
    ap.add_argument("--timeout", type=int, default=DEFAULT_TIMEOUT_S, help="wall-clock seconds")
    ap.add_argument("command", nargs=argparse.REMAINDER)
    args = ap.parse_args(argv)
    cmd = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not cmd:
        ap.error("no command given")
    # CreateProcess does not search the current directory for a relative path
    # with a directory part ("build/insty.exe"); resolve it here.
    import shutil
    exe = cmd[0]
    if os.path.dirname(exe) and os.path.exists(exe):
        cmd[0] = os.path.abspath(exe)
    elif shutil.which(exe):
        cmd[0] = shutil.which(exe)
    limit_self(args.mem, args.total, args.cpu)
    try:
        rc = subprocess.run(cmd, timeout=args.timeout).returncode
    except subprocess.TimeoutExpired:
        sys.stderr.write("sandbox: killed after %d s wall clock: %s\n" % (args.timeout, " ".join(cmd)))
        return 124
    if os.name == "nt" and (rc & 0xFFFFFFFF) == 0xC0000044:   # STATUS_QUOTA_EXCEEDED: the CPU limit
        sys.stderr.write("sandbox: killed at the %d s CPU limit: %s\n" % (args.cpu, " ".join(cmd)))
        return 125
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
