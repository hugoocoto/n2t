"""Run with make test-game-production or make test-video-fallback. Both endpoints share the fixture's stderr."""
import os
from pathlib import Path
import runpy
import subprocess
import sys

driver = runpy.run_path(str(Path(__file__).with_name("remote-game.py")))
driver["self_test"]()
fallback = sys.argv[2:] == ["fallback"]
trial = subprocess.run([sys.argv[1], "bench-video-auto" if fallback else "production"],
                       env=dict(os.environ, N2T_VIDEO_TRACE="1", N2T_VIDEO_STAGES="0" if fallback else "1"),
                       text=True, capture_output=True, timeout=50)
if trial.returncode:
    sys.exit(trial.stdout + trial.stderr)
lines = trial.stderr.splitlines()
if not fallback:
    assert "n2t-select viewer offered=1 accepted=1" in lines
assert "n2t-select server offered=1 accepted=1" in lines
assert any(line.startswith("n2t-select stream=") and
           f"broad=1 motion={motion} blocked=2 pressure=1 prepare=1" in line
           for line in lines for motion in (3, 4))
server = [line for line in lines if line.startswith("n2t-video encode ")]
gui = [line for line in lines if not line.startswith("n2t-video encode ")]
first = "nvidia" if fallback else "software"
video = driver["correlate"](server, gui, preferred=first, encoder_first=first)
print(video)
assert video["passed"] and video["IDR"] and video["P"]
if fallback:
    assert len(server) > 12
    assert video["pairs"] == {"nvidia/nvidia": 6, "vaapi/vaapi": 6, "software/software": len(server) - 12}
    assert [t["after"] for t in video["transitions"]] == ["vaapi/vaapi", "software/software"]
else:
    assert video["pairs"] == {"software/software": len(server)}
    assert not video["decoder_fallback"] and not video["encoder_fallback"]
assert video["verified"] == sum(line.startswith("seq=") for line in trial.stdout.splitlines())
assert video["exact"] and video["repairs"] and not video["awaiting_repair"]

events = [line for line in lines if line.startswith("n2t-stage ")]
if fallback:
    assert not events
else:
    paths = driver["encoder_paths"](lines)
    assert paths.get("software/yuv420p") and len(paths) == 1, paths
    host = {"encode", "encoded", "queued", "acked"}
    stages = driver["stage_summary"]([line for line in events if line.split()[1] in host],
                                     [line for line in events if line.split()[1] not in host])
    assert all(stage["count"] for stage in stages.values()), stages
