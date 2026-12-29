#!/usr/bin/env python3
"""Sample two Linux endurance services from outside their cgroups."""
import errno
import json
from pathlib import Path
import subprocess
import sys
import time


def cgroup_error(error):
    # Only the independent service exit timestamp can confirm teardown.
    if error.errno in (errno.ENOENT, errno.ENODEV):
        return {"cgroup_errno": error.errno}
    return {"error": str(error)}


def read_events(fd):
    try:
        fd.seek(0)
        events = dict(line.split() for line in fd.read().splitlines())
    except OSError as error:
        return cgroup_error(error)
    except ValueError as error:
        return {"error": str(error)}
    if any(events.get(k) not in ("0", "1") for k in ("populated", "frozen")):
        return {"error": "incomplete cgroup.events"}
    return {"cgroup": events}


def work_directory(path):
    with path.open() as log:
        line = log.readline()
    if not line.startswith("work=") or not line.endswith("\n") or not line[5:].strip():
        raise ValueError("waiting for work directory")
    return Path(line[5:-1])


def progress(path):
    r"""Count only complete records across successive samples.

    >>> from tempfile import TemporaryDirectory
    >>> with TemporaryDirectory() as work:
    ...     path = Path(work) / "viewer"
    ...     _ = path.write_bytes(b"first\nsec")
    ...     assert progress(path) == (1, "first")
    ...     with path.open("ab") as log:
    ...         _ = log.write(b"ond\n")
    ...     assert progress(path) == (2, "second")
    ...     _ = path.write_bytes(b"a\nb\n")
    ...     assert progress(path) == (2, "b")
    ...     _ = path.rename(path.with_suffix(".old"))
    ...     _ = path.write_bytes(b"replacement\n")
    ...     assert progress(path) == (1, "replacement")
    """
    with path.open("rb") as log:
        # A writer may truncate and refill the same inode between samples.
        count = 0
        last = None
        for line in log:
            if not line.endswith(b"\n"):
                break
            last = line
            count += 1
        if last is None:
            raise ValueError("empty progress log")
        return count, last.decode().rstrip("\r\n")


def sample(group, work, name, service_log=None):
    result = {"mono": time.monotonic(), "boot": time.clock_gettime(time.CLOCK_BOOTTIME),
              "job": name, "processes": {}}
    try:
        with (group / "cgroup.events").open() as fd:
            events = read_events(fd)
        if "cgroup" not in events:
            return result | events
        result["frozen"] = events["cgroup"]["frozen"] == "1"
        pids = (group / "cgroup.procs").read_text().split()
    except OSError as error:
        return result | cgroup_error(error)
    try:
        for pid in pids:
            proc = Path("/proc") / pid
            try:
                status = dict(line.split(":", 1) for line in
                              (proc / "status").read_text().splitlines())
                result["processes"][pid] = [
                    status["Name"].strip(), status["State"].split()[0],
                    int(status.get("VmRSS", "0").split()[0]), len(list((proc / "fd").iterdir()))]
            except (ProcessLookupError, FileNotFoundError):
                continue
        if service_log is not None:
            work = work_directory(service_log)
        path = work / ("app.log" if name == "terminal" else "viewer")
        count, last = progress(path)
        if name == "terminal":
            result.update(edit=last, entries=count)
        else:
            result.update(frames=count, last=last, hold=(work / "hold").exists(),
                          captures=(work / "captured").stat().st_size)
    except (OSError, IndexError, ValueError) as error:
        result["error"] = str(error)
    return result


if __name__ == "__main__":
    directory = Path(sys.argv[2]) if len(sys.argv) > 2 else Path("build/endurance")
    jobs = {}
    for name in ("terminal", "gpu"):
        unit = sys.argv[1] + "-" + name
        group = subprocess.check_output(
            ["systemctl", "--user", "show", "-p", "ControlGroup", "--value", unit],
            text=True).strip()
        if not group.startswith("/") or group == "/":
            sys.exit(f"Missing cgroup for {unit}")
        jobs[name] = Path("/sys/fs/cgroup" + group)

    while jobs:
        for name, group in list(jobs.items()):
            row = sample(group, None, name, directory / f"{name}.log")
            print(json.dumps(row), flush=True)
            if "cgroup_errno" in row:
                del jobs[name]
        if jobs:
            time.sleep(10)
