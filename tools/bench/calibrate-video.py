"""Replay a single video-helper capture with automatic and strict profiled siblings."""
from decimal import Decimal
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import sys

BACKENDS = ("NVIDIA", "VAAPI", "software")


def sample(log, expected):
    records = log.splitlines()
    changes = [line for line in records if line.startswith("frame=")]
    if len(changes) != 1:
        raise ValueError("missing or changing decoder")
    for backend in BACKENDS:
        if changes[0] == f"frame=0 decoder={backend} previous=auto":
            break
    else:
        raise ValueError("unknown decoder")
    if expected != "auto" and backend != expected:
        raise ValueError("strict decoder mismatch")
    jobs = " ".join(f"{name} {120 if name == backend else 0}" for name in BACKENDS)
    paths = [line for line in records if line.startswith("renderer=")]
    match = re.fullmatch(r"renderer=(\S+) formats=([0-3]) output=(RGBA|NV12|IYUV)", paths[0]) if len(paths) == 1 else None
    if not match:
        raise ValueError("missing or changing renderer")
    renderer, mask, output = match.groups()
    if output != "RGBA" and not int(mask) & {"NV12": 1, "IYUV": 2}[output]:
        raise ValueError("unsupported upload format")
    profile = "RGBA conversion" if output == "RGBA" else "YUV packing"
    if re.findall(r"^decode (RGBA conversion|YUV packing) ms ", log, re.M) != [profile]:
        raise ValueError("profile path mismatch")
    if len(re.findall(r"^pan pixels=ok sampled RGB PSNR \d+\.\d+ dB$", log, re.M)) != 1:
        raise ValueError("missing readback")

    def timing(stage, suffix):
        lines = [line for line in records if line.startswith(stage + " ms ")]
        pattern = stage + r" ms p50 (\d+\.\d+) p95 (\d+\.\d+)"
        match = re.fullmatch(pattern + suffix, lines[0]) if len(lines) == 1 else None
        if not match:
            raise ValueError(f"incomplete {stage}")
        p50, p95 = map(Decimal, match.groups())
        if not 0 < p50 <= p95:
            raise ValueError(f"invalid {stage} timing")
        return p95, p50

    conversion = timing("decode " + profile, "")
    total = timing("pipeline", " jobs " + jobs)
    parts = [timing(stage, " jobs " + jobs) for stage in ("decode", "upload", "present")]
    if any(a > b for a, b in zip(conversion, parts[0])):
        raise ValueError(f"{profile} exceeds decode")
    if any(a > b for pair in parts for a, b in zip(pair, total)):
        raise ValueError("stage exceeds pipeline")
    return backend, (renderer, mask), output, total


def choose(samples, default):
    scores = {name: tuple(map(median, zip(*runs))) for name, runs in samples.items() if len(runs) == 3}
    if not scores:
        sys.exit("No decoder passed all three strict rounds")
    best = min(scores, key=scores.get)
    close = [name for name in scores if name != "software" and scores[name][0] * 10 <= scores[best][0] * 11]
    if close:
        best = default if default in close else min(close, key=scores.get)
    return best, scores[best]


def calibrate(root, capture):
    env = os.environ.copy()
    env.pop("N2T_VIDEO_DECODER", None)
    samples = {name: [] for name in BACKENDS}
    default = path = None
    outputs = {}
    for i in range(3):
        order = BACKENDS[i:] + BACKENDS[:i]
        for name in (("auto",) if i == 0 else ()) + order:
            print(f"round={i+1} decoder={name}", flush=True)
            try:
                run = subprocess.run([root / name / "video-helper", "render", capture],
                                     env=env, stdout=subprocess.PIPE, text=True, timeout=60, check=True)
                print(run.stdout, end="")
                actual, renderer, output, timing = sample(run.stdout, name)
                if path is not None and path != renderer:
                    raise ValueError("renderer changed")
                path = renderer
                if outputs.setdefault(actual, output) != output:
                    raise ValueError("decoder upload format changed")
            except (subprocess.SubprocessError, OSError, ValueError) as error:
                print(f"Rejected {name}: {error}", file=sys.stderr)
                continue
            budget = "within" if timing[0] <= Decimal(1000) / 60 else "over"
            print(f"Pipeline p95 {timing[0]} ms is {budget} the 16.67 ms/frame budget")
            if name == "auto":
                default = actual
            else:
                samples[name].append(timing)
    best, (p95, p50) = choose(samples, default)
    print(f"calibrated decoder={best.lower()} output={outputs[best]} rounds=3 p95_ms={p95:.3f} p50_ms={p50:.3f}")
    print(f"export N2T_VIDEO_DECODER={best.lower()}")


if __name__ == "__main__":
    calibrate(Path(sys.argv[1]), sys.argv[2])
