"""Run with python3 tools/bench/test-endurance-monitor.py."""
import errno
import json
import runpy
import tempfile
from pathlib import Path
from unittest.mock import Mock, patch

driver = str(Path(__file__).with_name("endurance-monitor.py"))
monitor = runpy.run_path(driver)
sample = monitor["sample"]
with tempfile.TemporaryDirectory() as tmp:
    group = Path(tmp)
    events = group / "cgroup.events"
    procs = group / "cgroup.procs"
    events.write_text("populated 1\nfrozen 0\n")
    procs.write_text("")
    assert "error" in sample(group, group, "terminal")  # missing work file
    (group / "app.log").write_text("0\n1\n")
    assert sample(group, group, "terminal")["edit"] == "1"
    events.write_text("")
    assert "error" in sample(group, group, "terminal")
    events.write_text("populated 1\nfrozen 1\n")
    assert sample(group, group, "terminal")["frozen"]
    procs.unlink()
    assert sample(group, group, "terminal")["cgroup_errno"] == errno.ENOENT
    events.unlink()
    assert sample(group, group, "gpu")["cgroup_errno"] == errno.ENOENT

for operation in ("seek", "read"):
    fd = Mock()
    getattr(fd, operation).side_effect = OSError(errno.ENODEV, "removed")
    assert monitor["read_events"](fd) == {"cgroup_errno": errno.ENODEV}
fd = Mock()
fd.seek.side_effect = PermissionError(errno.EACCES, "denied")
assert "error" in monitor["read_events"](fd)

with tempfile.TemporaryDirectory() as tmp:
    group = Path(tmp)
    (group / "cgroup.events").write_text("populated 1\nfrozen 0\n")
    (group / "cgroup.procs").write_text("")
    (group / "viewer").write_text("frame 1 4 0\n")
    (group / "captured").touch()
    (group / "hold").touch()
    row = sample(group, group, "gpu")
    assert row["hold"] and row["frames"] == 1 and row["captures"] == 0

    for job in ("terminal", "gpu"):
        (group / f"{job}.log").write_text(f"work={group}\n")
    log = group / "app.log"
    log.write_text("a\nb\nc\n")

    def between_polls():
        # Truncate and refill the same inode beyond the previous end of file.
        log.write_text("one\ntwo\nthree\nfour\n")
        yield
        (group / "cgroup.events").unlink()
        yield

    with patch("sys.argv", [driver, "test", tmp]), \
            patch("subprocess.check_output", return_value="/test"), \
            patch("pathlib.Path", side_effect=lambda p: group if p == "/sys/fs/cgroup/test" else Path(p)), \
            patch("time.sleep", side_effect=between_polls()), patch("builtins.print") as output:
        runpy.run_path(driver, run_name="__main__")
    rows = [json.loads(call.args[0]) for call in output.call_args_list]
    edits = [(row["entries"], row["edit"]) for row in rows if "entries" in row]
    assert edits == [(3, "c"), (4, "four")], edits
