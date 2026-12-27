#!/usr/bin/env python3
"""Build in the VM from this PC: hands a job to vmbuild.bat running there.

Usage: python vmbuild.py full raspi1 Release [--clean]   like Build Solution
       python vmbuild.py bsp raspi1 Release              like Build Current BSP
       python vmbuild.py dir raspi1 Release src/oal [--clean] [--image]
       python vmbuild.py makeimg raspi1 Release
       python vmbuild.py env raspi1 Release              only the environment
       python vmbuild.py status

--design NAME builds another OS design than RaspiCE (utils/designs.conf).

Job and answer are files in temp/build of the shared working tree, one folder
per job: build.log, result.txt, job.bat, env.txt. Exit code 0 = built, 1 =
failed, 2 = no answer from the VM. Standard library only. See
docs/automation.md.
"""

import argparse
import os
import re
import sys
import time

sys.dont_write_bytecode = True      # no __pycache__ in the repo
import designs

JOBROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                        os.pardir, "temp", "build"))
# What is worth showing while the build runs, and what explains a failure
PROGRESS = re.compile(r"^(BLDDEMO: BUILDMSG: (BldDemo|Calling|Sysgen|Clean)|"
                      r"CEBUILD: BUILDMSG: (Running|Building)|VMBUILD:)")
ERROR = re.compile(r"ERRORE\]|\berror [A-Z]+\d+\b|\bERROR:|: error\b|"
                   r"BLDDEMO_NO_AUTOCLEAN set", re.I)


class VmError(Exception):
    """No worker, or it stopped answering."""


def read_values(path):
    """The name=value lines of a file, {} if it cannot be read (yet)."""
    try:
        with open(path, encoding="cp1252", errors="replace") as f:
            return dict(line.rstrip("\n").split("=", 1) for line in f if "=" in line)
    except OSError:
        return {}


def worker_state(wait=15):
    """State of the worker, once its beat has moved on; None if it does not."""
    path = os.path.join(JOBROOT, "worker.txt")
    first = None
    end = time.monotonic() + wait
    while time.monotonic() < end:
        now = read_values(path)
        if "beat" in now and "state" in now:
            if first is None:
                first = now["beat"]
            elif now["beat"] != first:
                return now["state"]
        time.sleep(0.5)
    return None


def run(action, bsp, config, folder="", clean=False, show=print, design=designs.DEFAULT):
    """Runs one job in the VM. Returns (passed, message, job folder)."""
    state = worker_state()
    if state is None:
        raise VmError("no build worker: start utils\\vmbuild.bat in the VM")
    if state != "idle":
        raise VmError("the worker is busy with job %s" % state)

    job = "%s-%s" % (time.strftime("%Y%m%d-%H%M%S"), action)
    jobdir = os.path.join(JOBROOT, job)
    tmp = os.path.join(JOBROOT, "job.tmp")
    with open(tmp, "w", encoding="ascii", newline="\r\n") as f:
        f.write("id=%s\naction=%s\ndesign=%s\nbsp=%s\nconfig=%s\ndir=%s\nclean=%d\n" % (
            job, action, design, bsp, config, folder, clean))
    os.rename(tmp, os.path.join(JOBROOT, "job.txt"))    # fails if one is waiting
    show("job %s" % job)

    log = os.path.join(jobdir, "build.log")
    pos, rest = 0, b""
    beat, beat_time = None, time.monotonic()
    idle_time = time.monotonic()        # when the worker was last seen at work
    while True:
        result = read_values(os.path.join(jobdir, "result.txt"))
        try:
            with open(log, "rb") as f:
                f.seek(pos)
                data = f.read()
        except OSError:
            data = b""
        pos += len(data)
        lines = (rest + data).split(b"\n")
        rest = lines.pop()
        for raw in lines:
            line = raw.decode("cp1252", errors="replace").strip()
            if PROGRESS.search(line) or ERROR.search(line):
                show("  " + line[:200])
        if "passed" in result:
            return result["passed"] == "1", result.get("message", ""), jobdir
        now = read_values(os.path.join(JOBROOT, "worker.txt"))
        if now.get("state") != "idle":
            idle_time = time.monotonic()
        elif time.monotonic() - idle_time > 30:
            raise VmError("the worker is idle but gave no result for job %s" % job)
        now = now.get("beat")
        if now is not None and now != beat:
            beat, beat_time = now, time.monotonic()
        elif time.monotonic() - beat_time > 60:
            raise VmError("the worker stopped during job %s" % job)
        time.sleep(1)


def error_lines(jobdir, limit=30):
    out = []
    try:
        with open(os.path.join(jobdir, "build.log"), encoding="cp1252",
                  errors="replace") as f:
            for line in f:
                line = line.strip()
                if ERROR.search(line) and line not in out:
                    out.append(line)
    except OSError:
        pass
    return out[:limit]


def subproject_failed(jobdir):
    """blddemo goes on, and ends with 0, when a subproject of the OS design has errors."""
    inside = False
    try:
        with open(os.path.join(jobdir, "build.log"), encoding="cp1252",
                  errors="replace") as f:
            for line in f:
                if "BUILDMSG: Building P" in line and "User Projects" in line:
                    inside = True
                elif "BUILDMSG: Done Building P" in line and "User Projects" in line:
                    inside = False
                elif inside and "ERRORE]" in line:
                    return True
    except OSError:
        pass
    return False


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="action", required=True)
    sub.add_parser("status")
    for name in ("full", "bsp", "makeimg", "dir", "env"):
        p = sub.add_parser(name)
        p.add_argument("bsp", choices=("raspi1", "raspi2"))
        p.add_argument("config", choices=designs.CONFIGS)
        p.add_argument("--design", default=designs.DEFAULT, help="OS design (default %(default)s)")
        if name == "dir":
            p.add_argument("dir", help="folder in the BSP, e.g. src/drivers/vchiq")
            p.add_argument("--image", action="store_true", help="makeimg afterwards")
        if name in ("full", "dir"):
            p.add_argument("--clean", action="store_true", help="rebuild everything")
    args = ap.parse_args()

    try:
        if args.action == "status":
            state = worker_state()
            print("not running" if state is None else state)
            return 2 if state is None else 0
        designs.load(args.design)
        jobs = [(args.action, getattr(args, "dir", "").replace("/", "\\").strip("\\"),
                 getattr(args, "clean", False))]
        if getattr(args, "image", False):
            jobs.append(("makeimg", "", False))
        for action, folder, clean in jobs:
            t = time.monotonic()
            passed, message, jobdir = run(action, args.bsp, args.config, folder, clean,
                                          design=args.design)
            if passed and action in ("full", "bsp") and subproject_failed(jobdir):
                passed, message = False, "a subproject of the OS design failed"
            print("%s: %s, %d s%s" % (action, "PASSED" if passed else "FAILED",
                                      time.monotonic() - t,
                                      "" if passed else " (%s)" % message))
            if not passed:
                for line in error_lines(jobdir):
                    print("  " + line[:300])
                print("log: %s" % os.path.join(jobdir, "build.log"))
                return 1
        return 0
    except (VmError, designs.DesignError, OSError) as e:
        print("vmbuild: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
