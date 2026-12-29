"""Active writer control. See docs/remote-game-benchmark.md for the two-host setup."""
import argparse
from contextlib import ExitStack
import json
import math
import os
from pathlib import Path
import pwd
import re
import shutil
import signal
from statistics import median
import subprocess as sp
import sys
import tempfile
import time


def stats(values, precise=False):
    if not values:
        return None
    values = sorted(values)
    result = {}
    for p in (50, 95, 99, 100):
        ms = values[math.ceil(p * len(values) / 100) - 1] / 1e6
        result[f"p{p}"] = ms if precise else round(ms, 3)
    return result


def check_input_timing(keys):
    last_sent = last_due = -1
    for sent, _, due in keys:
        if sent < last_sent or not last_due < due <= sent:
            raise ValueError("invalid viewer input timing")
        last_sent, last_due = sent, due


def injections_on_time(keys):
    return all(sent - due < 250_000_000 for sent, _, due in keys)


def responses(raw):
    matched = {}
    for t, _, marker in raw["frame"]:
        matched.setdefault(marker, t)
    latency, missed = [], []
    for sent, marker, due in raw["key"]:
        if marker not in matched or matched[marker] > due + 1_000_000_000:
            missed.append(marker)
        elif matched[marker] < sent:
            raise ValueError("marker preceded its input")
        else:
            latency.append(matched[marker] - sent)
    return latency, missed


def measurement_window(raw):
    (start, rx, tx), (end, rx2, tx2) = raw["bytes"]
    if end <= start or rx2 < rx or tx2 < tx:
        raise ValueError("invalid byte snapshots")
    return start, end


def check_video_window(raw):
    (start, rx, _), (end, rx2, _) = raw["bytes"]
    if rx2 <= rx:
        raise ValueError("no downstream video bytes")
    if any(not start <= sent < end for sent, _, _ in raw["key"]):
        raise ValueError("video key outside measurement window")


def processes_ok(result):
    mode = result.get("mode")
    exits = [result.get("gui_exit")]
    if mode == "video" or "host_exit" in result:
        exits.append(result.get("host_exit"))
    return (mode in ("local", "loopback", "viewer", "video")
            and result.get("timed_out") is False and "error" not in result
            and result.get("codec_errors", []) == []
            and all(type(code) is int and code == 0 for code in exits))


def frame_intervals(raw):
    start, end = measurement_window(raw)
    times = [t for t, _, _ in raw["frame"] if start <= t < end]
    gaps = [b - a for a, b in zip(times, times[1:])]
    return times, gaps


def summarize(raw, precise=False, local=False):
    (start, rx, tx), (end, rx2, tx2) = raw["bytes"]
    times, gaps = frame_intervals(raw)
    latency, missed = responses(raw)
    longest = max(times[0] - start, end - times[-1], max(gaps, default=0)) if times else end - start
    seconds = (end - start) / 1e9
    fps = len(times) * 1_000_000_000 / (end - start) if precise else round(len(times) / seconds, 2)
    down = 8000 * (rx2 - rx) / (end - start) if precise else round(8e-6 * (rx2 - rx) / seconds, 3)
    return dict(seconds=seconds, distinct=len(times), fps=fps,
                gap_ms=stats(gaps), longest_hold_ms=longest / 1e6,
                response_ms=stats(latency, precise), matched=len(latency), missed=missed,
                injection_lag_ms=stats([t - due for t, _, due in raw["key"]]),
                down_mbps=None if local else down,
                up_mbps=None if local else round(8e-6 * (tx2 - tx) / seconds, 3))


def marker_timing(seconds):
    if type(seconds) is not int or seconds not in (5, 60):
        raise ValueError("invalid production duration")
    return "after_present" if seconds == 60 else "before_present"


def check_host_duration(server, seconds):
    markers = [line.strip() for line in server if line.startswith("n2t-bench-seconds")]
    if not markers and seconds == 5:
        return  # Historical five-second logs predate the marker.
    if markers != [f"n2t-bench-seconds {seconds}"]:
        raise ValueError("missing or inconsistent host duration")


def production_metrics(raw, seconds):
    timing = marker_timing(seconds)
    keys = raw["key"]
    if [k for _, k, _ in keys] != list(range(1, 21)):
        raise ValueError("expected keys 1 through 20 in order")
    start, end = [row[0] for row in raw["bytes"]]
    first = keys[0][2]
    previous = start - 1
    for sent, k, due in keys:
        if due != first + (k - 1) * seconds * 50_000_000 or not (due <= sent < end and previous < sent):
            raise ValueError("invalid production key schedule")
        previous = sent
    if not (first <= start and 0 <= end - first - seconds * 1_000_000_000 < 250_000_000):
        raise ValueError("invalid production measurement window")
    times, _ = frame_intervals(raw)
    bins = [0] * seconds
    for t in times:
        index = (t - start) // 1_000_000_000
        if index < seconds:
            bins[index] += 1
    rates = bins.copy()
    last_ns = end - start - (seconds - 1) * 1_000_000_000
    if 0 < last_ns < 1_000_000_000:
        rates[-1] = bins[-1] * 1_000_000_000 / last_ns
    worst = min(rates)
    return dict(marker_timing=timing, distinct_fps=round(len(times) * 1e9 / (end - start), 2),
                distinct_per_second=bins, worst_second_fps=round(worst, 2),
                worst_seconds=[i for i, rate in enumerate(rates) if rate == worst])


def aggregate(trials):
    failed = [i for i, trial in enumerate(trials, 1) if not trial["complete"]]
    # Keep missed-marker trials in the pool and separate runs without a full input window.
    measured = [trial for trial in trials if "summary" in trial]
    latency, gaps = [], []
    for trial in measured:
        matched, _ = responses(trial["raw"])
        latency.extend(matched)
        _, intervals = frame_intervals(trial["raw"])
        gaps.extend(intervals)
    fps = [trial["summary"]["fps"] for trial in measured]
    holds = [trial["summary"]["longest_hold_ms"] for trial in measured]
    summary = dict(failed_trials=failed, measured_trials=len(measured),
                   matched=len(latency), missed=sum(len(t["summary"]["missed"]) for t in measured),
                   unmeasured_inputs=20 * (len(trials) - len(measured)),
                   response_ms=stats(latency), gap_ms=stats(gaps), fps_min=min(fps, default=None),
                   fps_max=max(fps, default=None), longest_hold_ms=max(holds, default=None))
    return dict(complete=not failed, summary=summary, trials=trials)


def stability_check(trials):
    failures = []
    if len(trials) != 10:
        failures.append(f"expected 10 attempts, got {len(trials)}")
    pairs = set()
    for i, trial in enumerate(trials, 1):
        summary = trial.get("summary") or {}
        response = summary.get("response_ms") or {}
        pair = trial.get("encoder"), trial.get("decoder")
        pairs.add(pair)
        if not all(pair) or "auto" in pair:
            failures.append(f"attempt {i}: missing effective codec pair")
        if not trial.get("complete") or summary.get("matched") != 20 or summary.get("missed") != []:
            failures.append(f"attempt {i}: expected complete 20/20")
        for name, value, low, high in (
            ("fps", summary.get("fps"), 57, math.inf),
            ("response p50 ms", response.get("p50"), 0, 50),
            ("down_mbps", summary.get("down_mbps"), 0, 25),
            ("response p95 ms", response.get("p95"), 0, math.inf),
            ("longest_hold_ms", summary.get("longest_hold_ms"), 0, math.inf),
        ):
            if type(value) not in (int, float) or not low <= value < high or (
                    name == "down_mbps" and value == 0):
                failures.append(f"attempt {i}: {name}={value}")
    if len(pairs) > 1:
        failures.append("effective codec pair changed")
    return dict(passed=not failures, failures=failures)


VIDEO_BACKENDS = ("nvidia", "vaapi", "software")


def encoder_paths(server):
    paths = {}
    for line in server:
        if line.startswith("n2t-encoder "):
            _, backend, pixel = line.split()
            path = f"{backend}/{pixel}"
            if path not in ("nvidia/rgba", "nvidia/bgra", "nvidia/yuv420p", "vaapi/nv12", "software/yuv420p"):
                raise ValueError("invalid encoder path")
            paths[path] = paths.get(path, 0) + 1
    return paths


def stage_summary(server, gui):
    result = {}
    enabled = False
    hosts, viewers = {}, {}
    seen = set()
    kinds = {}
    for lines, frames, events in ((server, hosts, "encode encoded queued acked"),
                                  (gui, viewers, "decode decoded upload uploaded presented ack")):
        order = events.split()
        for line in lines:
            if line.startswith("n2t-arm ") and "stages=1" in line.split():
                enabled = True
            # correlate has already verified the presentation records.
            if frames is viewers and line.startswith("n2t-video present "):
                _, _, stream, sequence, kind, _, _ = line.split()
                if stream in seen:
                    kinds[int(stream), int(sequence)] = kind
                seen.add(stream)
            if not line.startswith("n2t-stage "):
                continue
            enabled = True
            _, event, stream, sequence, stamp = line.split()
            if event not in order or not all(v.isdecimal() for v in (stream, sequence, stamp)):
                raise ValueError("invalid stage trace")
            frame = frames.setdefault((int(stream), int(sequence)), {})
            # A repeated key makes the attempt ambiguous.
            frame[event] = None if event in frame else int(stamp)
        for start, end in zip(order, order[1:]):
            samples = [f[end] - f[start] for f in frames.values()
                       if f.get(start) is not None and f.get(end) is not None and f[end] >= f[start]]
            result[f"{start}_to_{end}"] = dict(
                count=len(samples), missing=len(frames) - len(samples),
                median_ms=round(median(samples) / 1e6, 3) if samples else None,
                p95_ms=stats(samples)["p95"] if samples else None)

    residuals = {"P": [], "IDR": []}
    for key, kind in kinds.items():
        host, viewer = hosts.get(key, {}), viewers.get(key, {})
        start, end = host.get("queued"), host.get("acked")
        decode, ack = viewer.get("decode"), viewer.get("ack")
        if None not in (start, end, decode, ack) and end >= start and ack >= decode:
            residuals[kind].append((end - start) - (ack - decode))
    for kind, samples in residuals.items():
        if samples:
            result.setdefault("ack_residual", {})[kind] = dict(
                count=len(samples), negative=sum(v < 0 for v in samples),
                median_ms=round(median(samples) / 1e6, 3), p95_ms=stats(samples)["p95"])
    return result if enabled else None


def correlate(server, gui, preferred="nvidia", encoder_first="nvidia", *, incomplete=False):
    """Match one fresh writer trial. Exact commits can reuse a video sequence."""
    if preferred not in VIDEO_BACKENDS:
        preferred = "nvidia"

    counts = dict(IDR=0, P=0, longest_p_chain=0, failed=0, exact=0, repairs=0, timed_events=0)

    def events(lines, allowed):
        last = {}
        for line in lines:
            if allowed == ("encode",) and line.startswith("n2t-timed "):
                counts["timed_events"] += 1
            if not line.startswith("n2t-video "):
                continue
            _, event, stream, seq, kind, base, backend = line.split()
            if any(not re.fullmatch(r"0|[1-9][0-9]*", n) for n in (stream, seq, base)):
                raise ValueError("invalid numeric field in video trace")
            stream, seq, base = map(int, (stream, seq, base))
            expected = "exact" if event == "exact" else "P" if base else "IDR"
            codecs = VIDEO_BACKENDS if event in ("encode", "present") else ("-",)
            if (event not in allowed or kind != expected or backend not in codecs
                    or not 0 < stream < 2**32 or not 0 <= base < seq < 2**64
                    or (event == "exact" and base) or seq < last.get(stream, 0)
                    or (seq == last.get(stream) and event != "exact")):
                raise ValueError("invalid or out-of-order video trace")
            last[stream] = seq
            yield event, stream, seq, kind, base, backend

    packets = events(server, ("encode",))
    pairs, previous = {}, {}
    transitions, routes = [], {}
    encoders, decoders = set(), set()
    for event, stream, seq, kind, base, decoder in events(gui, ("present", "exact", "failed")):
        prior = previous.get(stream)
        if event == "exact":
            counts["exact"] += 1
            if previous.pop(stream, None):
                counts["repairs"] += 1
            continue
        packet = next(packets, None)
        if not packet or packet[1:5] != (stream, seq, kind, base):
            raise ValueError(f"unmatched GUI {event} {stream}/{seq}")
        if base and (not prior or prior[0] != base or prior[2] == "-"):
            raise ValueError("unverified P reference")
        encoder = packet[-1]
        if base and (encoder != prior[1] or (event == "present" and decoder != prior[2])):
            raise ValueError("backend changed without an IDR")
        chain = prior[3] + 1 if base else 0
        previous[stream] = seq, encoder, decoder, chain
        if event == "failed":
            counts["failed"] += 1
            continue
        encoders.add(encoder)
        decoders.add(decoder)
        pair = f"{encoder}/{decoder}"
        pairs[pair] = pairs.get(pair, 0) + 1
        counts[kind] += 1
        counts["longest_p_chain"] = max(counts["longest_p_chain"], chain)
        if routes.get(stream, pair) != pair:
            transitions.append(dict(stream=stream, sequence=seq, before=routes[stream], after=pair))
        routes[stream] = pair
    if next(packets, None):
        if not incomplete:
            raise ValueError("unmatched server encode")
        # A failed viewer can exit while the last encoded frames are in flight.
        counts["unmatched"] = 1 + sum(1 for _ in packets)
    return dict(**counts, pairs=pairs, mixed=len(pairs) > 1, transitions=transitions,
                verified=sum(pairs.values()), passed=bool(pairs) and not counts["failed"] and "unmatched" not in counts,
                awaiting_repair=sorted(previous),
                encoder_fallback=sorted(encoders - {encoder_first}),
                decoder_fallback=sorted(decoders - {preferred}))


def cadence(source, viewer):
    if len(viewer) < 2:
        return None
    first, last = next(iter(viewer)), next(reversed(viewer))
    surfaces = [ns for tick, ns in source.items() if first <= tick <= last]

    def stream(times):
        span = times[-1] - times[0]
        gaps = [b - a for a, b in zip(times, times[1:])]
        return dict(count=len(times), span_ns=span,
                    fps=round(len(gaps) * 1e9 / span, 2) if span else None,
                    gap_ms=stats(gaps, precise=True), longest_hold_ms=max(gaps) / 1e6)

    offsets = [ns - source[tick] for tick, ns in viewer.items()]
    baseline = min(offsets)
    return dict(first_tick=first, last_tick=last,
                source_skips=last - first + 1 - len(surfaces),
                downstream_omissions=len(surfaces) - len(viewer),
                source=stream(surfaces), viewer=stream(list(viewer.values())),
                relative_age_ms=stats([x - baseline for x in offsets], precise=True))


def compare(lines, result):
    # A failed codec probe exits before the viewer can open its trace.
    if ("raw" not in result and result["complete"] is False and result.get("mode") == "video"
            and isinstance(result.get("error"), str) and result["error"]):
        raw = dict(key=[], frame=[], bytes=[])
    else:
        raw = result["raw"]
    summary = result.get("summary", {})
    if not isinstance(summary, dict) or not isinstance(raw, dict):
        raise ValueError("expected viewer summary and raw objects")
    claimed = summary.get("missed", [])
    complete = result["complete"]
    if type(complete) is not bool:
        raise ValueError("expected boolean viewer complete")
    if not isinstance(claimed, list) or any(type(k) is not int or not 1 <= k <= 20 for k in claimed):
        raise ValueError("invalid viewer missed markers")
    if "matched" in summary and type(summary["matched"]) is not int:
        raise ValueError("invalid viewer matched count")
    for kind in ("key", "frame"):
        if not isinstance(raw[kind], list):
            raise ValueError(f"expected viewer {kind} list")
        for row in raw[kind]:
            if (not isinstance(row, list) or len(row) != 3
                    or any(type(n) is not int or n < 0 for n in row)
                    or (kind == "key" and not 1 <= row[1] <= 20)
                    or (kind == "frame" and (not 1 <= row[1] <= 65535 or row[2] > 20))):
                raise ValueError(f"invalid viewer {kind} row: {row}")

    check_input_timing(raw["key"])

    errors = []
    game_keys = []
    polls, surfaces, frames = {}, {}, {}
    source, observed = {}, {}
    spans = {name: [] for name in ("wake_lag", "events", "pan_stamp", "update", "work", "deadline_to_done")}
    origin = None
    last_tick = last_surface = last_ns = 0
    for line in lines:
        event, tick, marker, ns, *extra = line.split()
        tick, marker, ns = map(int, (tick, marker, ns))
        if not (last_surface < tick <= 65535 and tick >= last_tick and 0 <= marker <= 20 and ns >= last_ns):
            raise ValueError(f"invalid game record: {line.strip()}")
        if extra:
            if event != "surface" or len(extra) != 4 or not all(v.isascii() and v.isdecimal() for v in extra):
                raise ValueError("invalid source timing fields")
            due, wake, events, drawn = map(int, extra)
            start = due - (tick - 1) * 1_000_000_000 // 60
            if (start < 0 or origin not in (None, start)
                    or not due <= wake <= events <= drawn <= ns < 2**64
                    or wake < source.get(last_surface, 0) or events < last_ns):
                raise ValueError("invalid source timing sequence")
            origin = start
            spans["wake_lag"].append(wake - due)
            spans["events"].append(events - wake)
            spans["pan_stamp"].append(drawn - events)
            spans["update"].append(ns - drawn)
            spans["work"].append(ns - wake)
            spans["deadline_to_done"].append(ns - due)
        last_tick, last_ns = tick, ns
        if event == "key" and marker:
            game_keys.append(marker)
            polls.setdefault(marker, tick)
        elif event == "surface":
            latest = game_keys[-1] if game_keys else 0
            if marker != latest:
                errors.append(f"tick {tick}: latest key {latest}, surface {marker}")
            last_surface = tick
            surfaces[tick] = marker
            source[tick] = ns
        else:
            raise ValueError(f"unexpected game record: {line.strip()}")

    expected = list(range(1, 21))
    ordered = [k for _, k, _ in raw["key"]] == expected
    if not ordered:
        errors.append("expected viewer keys 1 through 20 in order")
    if game_keys != expected:
        errors.append(f"unexpected game keys: {game_keys}")
    missing = sorted(set(expected) - set(surfaces.values()))
    if missing:
        errors.append(f"no surface for markers {missing}")
    previous = last_ns = 0
    for ns, tick, marker in raw["frame"]:
        if tick <= previous:
            raise ValueError(f"out-of-order viewer tick {tick}")
        if ns < last_ns:
            raise ValueError("decreasing viewer frame time")
        previous, last_ns = tick, ns
        frames[tick] = marker
        if surfaces.get(tick) != marker:
            errors.append(f"tick {tick}: surface {surfaces.get(tick)}, viewer {marker}")
        else:
            observed[tick] = ns
    if not frames:
        errors.append("no viewer frames")

    window = None
    snapshots = raw.get("bytes", [])
    if (not isinstance(snapshots, list) or len(snapshots) > 2
            or any(not isinstance(row, list) or len(row) != 3
                   or any(type(n) is not int or n < 0 for n in row) for row in snapshots)):
        raise ValueError("invalid byte snapshots")
    if len(snapshots) == 2:
        start, end = measurement_window(raw)
        window = cadence(source, {t: ns for t, ns in observed.items() if start <= ns < end})
        if complete and result.get("mode") == "video":
            try:
                check_video_window(raw)
            except ValueError as error:
                errors.append(str(error))
                complete = False
    else:
        errors.append("missing viewer byte snapshots")
        complete = False

    latency, missed = responses(raw)
    if "missed" not in summary or "matched" not in summary:
        errors.append("missing viewer response summary")
        complete = False
    elif claimed != missed or summary["matched"] != len(latency):
        errors.append("viewer summary disagrees with raw responses")
        complete = False
    if complete and (not ordered or missed or not injections_on_time(raw["key"]) or not processes_ok(result)):
        errors.append("inconsistent viewer completion")
        complete = False
    if complete and not result.get("production"):
        # Historical reports omit some fields. Stability trials retain unrounded video metrics.
        mode = result["mode"]
        for precise in ((False, True) if mode == "video" else (False,)):
            expected_summary = summarize(raw, precise, mode == "local")
            if all(summary.get(k, v) == v for k, v in expected_summary.items()):
                break
        else:
            errors.append("viewer measurements disagree with raw events")
            complete = False
    details = [dict(marker=k, poll_tick=polls.get(k),
                    surface_ticks=[t for t, m in surfaces.items() if m == k],
                    viewer_ticks=[t for t, m in frames.items() if m == k])
               for k in missed]
    timing = None
    if origin is not None:
        timing = dict(count=len(spans["work"]), missing=len(source) - len(spans["work"]))
        for name, values in spans.items():
            ms = stats(values, precise=True)
            timing[name] = dict(p50_ms=ms["p50"], p95_ms=ms["p95"],
                                over_budget=sum(v * 60 > 1_000_000_000 for v in values))
    return dict(source_timing=timing, viewer_complete=complete, viewer_ticks=len(frames),
                surface_ticks=len(surfaces), missed=details, errors=errors,
                cadence=dict(full=cadence(source, observed), window=window)
                if len(observed) == len(frames) else None)


def self_test():
    for lag, expected in ((249_999_999, True), (250_000_000, False), (250_000_001, False)):
        assert stats([lag])["p100"] == 250
        assert injections_on_time([(1, 1, 1), (lag + 2, 2, 2)]) == expected
    for keys in ([(1, 1, 2)], [(4, 1, 1), (3, 2, 2)], [(2, 1, 2), (3, 2, 1)]):
        try:
            check_input_timing(keys)
        except ValueError:
            continue
        raise AssertionError("accepted invalid input timing")
    assert encoder_paths(["n2t-encoder nvidia rgba", "n2t-encoder nvidia rgba",
                          "n2t-encoder nvidia yuv420p", "n2t-encoder vaapi nv12"]) == {
        "nvidia/rgba": 2, "nvidia/yuv420p": 1, "vaapi/nv12": 1}
    assert not encoder_paths(["n2t-arm overlap=adaptive stages=1 nvenc_rgb=1"])
    stages = stage_summary(["n2t-wl-input dispatch_ns=1 flush_ns=2 before_render=1",
                            "n2t-stage encode 1 4 10000000", "n2t-stage encode 2 4 9000000",
                            "n2t-stage encoded 2 4 12000000", "n2t-stage encoded 1 4 11000000",
                            "n2t-stage encode 1 5 13000000"], ["n2t-stage decode 1 4 1"])
    assert stages["encode_to_encoded"] == dict(count=2, missing=1, median_ms=2, p95_ms=3)
    assert stages["decode_to_decoded"]["missing"] == 1
    server = ["n2t-video encode 1 4 IDR 0 nvidia", "n2t-video encode 1 7 P 4 vaapi"]
    gui = ["n2t-video present 1 4 IDR 0 vaapi", "n2t-video present 1 7 P 4 software"]
    exact = "n2t-video exact 1 7 exact 0 -"
    switched = [server[0], "n2t-video encode 1 7 IDR 0 vaapi"]
    displayed = [gui[0], "n2t-video present 1 7 IDR 0 software"]
    host = [f"n2t-stage {event} {stream} {seq} {stamp}"
            for stream in (1, 2) for seq in (4, 7)
            for event, stamp in (("queued", 10), ("acked", 5000010))]
    for offset in (0, 10**18):
        viewer = [*displayed, "n2t-video present 2 4 IDR 0 software",
                  "n2t-video present 2 7 P 4 software"]
        for stream in (1, 2):
            for seq in (4, 7):
                viewer.extend([f"n2t-stage decode {stream} {seq} {offset}",
                               f"n2t-stage ack {stream} {seq} {offset + stream * 3000000}"])
        paired = stage_summary(host, viewer)["ack_residual"]
        assert paired == dict(IDR=dict(count=1, negative=0, median_ms=2, p95_ms=2),
                              P=dict(count=1, negative=1, median_ms=-1, p95_ms=-1))
        assert "ack_residual" not in stage_summary(host[:-1] + ["n2t-stage queued 1 7 10"], viewer)
        assert "ack_residual" not in stage_summary(host, viewer[:-1] + [f"n2t-stage decode 1 7 {offset}"])
        reversed_host = host[:-1] + ["n2t-stage acked 2 7 9"]
        assert stage_summary(reversed_host, viewer)["ack_residual"] == {"IDR": paired["IDR"]}
    timed = "n2t-timed 1 7"
    video_stats = correlate([*switched, timed], [timed, *displayed, exact])
    assert video_stats["timed_events"] == 1
    assert not video_stats["awaiting_repair"] and correlate(switched, displayed)["awaiting_repair"] == [1]
    assert video_stats["passed"] and video_stats["mixed"] and video_stats["repairs"] == 1
    assert video_stats["pairs"] == {"nvidia/vaapi": 1, "vaapi/software": 1}
    assert video_stats["decoder_fallback"] == ["software", "vaapi"] and len(video_stats["transitions"]) == 1
    assert correlate(switched, displayed, "software")["decoder_fallback"] == ["vaapi"]
    assert not correlate([], [exact])["passed"]
    same = [server[0], "n2t-video encode 1 7 P 4 nvidia"]
    failed = correlate(same, [gui[0], "n2t-video failed 1 7 P 4 -", exact])
    assert not failed["passed"] and failed["failed"] == failed["verified"] == failed["repairs"] == 1
    partial = correlate(same, gui[:1], incomplete=True)
    assert not partial["passed"] and partial["verified"] == partial["unmatched"] == 1
    for sent, shown in ((server, gui), (same, gui), (server, gui[:1]), (server[:1], gui), (server, [*gui, gui[1]]),
                        (server, [gui[0], exact]), (server[1:], gui[1:]),
                        (server, [gui[0], "n2t-video present 2 7 P 4 software"]),
                        (server, [gui[0], "n2t-video present 1 7 IDR 0 software"]),
                        (server, [gui[0], "n2t-video present 1 7 P 4 unknown"])):
        try:
            correlate(sent, shown)
        except ValueError:
            continue
        raise AssertionError("accepted unmatched video trace")

    raw = dict(bytes=[[0, 0, 0], [2_000_000_000, 250000, 0]],
               key=[[1, 1, 1], [2, 2, 2], [3, 3, 3]],
               frame=[[5, 1, 0], [25000001, 2, 1], [30000001, 3, 1],
                      [1200000000, 4, 3], [2000000000, 5, 3]])
    result = summarize(raw)
    assert result["missed"] == [2, 3] and result["response_ms"]["p95"] == 25
    assert result["fps"] == 2 and result["down_mbps"] == 1
    assert result["gap_ms"]["p100"] == 1170
    raw["frame"] = []
    assert summarize(raw)["longest_hold_ms"] == 2000

    check_host_duration([], 5)
    for seconds in (5, 60):
        marker = f"n2t-bench-seconds {seconds}"
        check_host_duration([marker], seconds)
        for log in ([f"n2t-bench-seconds {65 - seconds}"], [marker, marker], ["n2t-bench-seconds bad"], []):
            if not log and seconds == 5:
                continue
            try:
                check_host_duration(log, seconds)
            except ValueError:
                continue
            raise AssertionError("accepted inconsistent host duration")
        interval = seconds * 50_000_000
        scheduled = [[i * interval, i + 1, i * interval] for i in range(20)]
        end = seconds * 1_000_000_000
        sample = dict(bytes=[[0, 0, 0], [end, 1, 0]], key=scheduled,
                      frame=[[i * 1_000_000_000, i + 1, 0] for i in range(seconds + 1) if i != 2])
        metrics = production_metrics(sample, seconds)
        assert metrics["marker_timing"] == ("after_present" if seconds == 60 else "before_present")
        assert metrics["distinct_fps"] == round((seconds - 1) / seconds, 2)
        assert metrics["worst_seconds"] == [2] and metrics["worst_second_fps"] == 0
        for bad in ([interval, 1, interval], [interval, 2, interval + 1],
                    [interval, 2, interval - 1], [end, 2, interval], [interval - 1, 2, interval]):
            try:
                production_metrics(dict(sample, key=[scheduled[0], bad, *scheduled[2:]]), seconds)
            except ValueError:
                continue
            raise AssertionError("accepted invalid production schedule")

    # Five frames per second, with four in the last 800 ms.
    end = 60_000_000_000
    scheduled = [[i * 3_000_000_000, i + 1, i * 3_000_000_000] for i in range(20)]
    scheduled[0][0] = 200_000_000
    frames = [[i * 200_000_000, i, 0] for i in range(1, 301)]
    sample = dict(bytes=[[200_000_000, 0, 0], [end, 1, 0]], key=scheduled, frame=frames)
    metrics = production_metrics(sample, 60)
    assert metrics["distinct_per_second"] == [5] * 59 + [4]
    assert metrics["worst_second_fps"] == 5 and metrics["worst_seconds"] == list(range(60))
    metrics = production_metrics(dict(sample, frame=frames[:-2]), 60)
    assert metrics["worst_second_fps"] == 3.75 and metrics["worst_seconds"] == [59]
    metrics = production_metrics(dict(sample, frame=frames[:-5]), 60)
    assert metrics["worst_second_fps"] == 0 and metrics["worst_seconds"] == [59]
    sample["bytes"] = [[0, 0, 0], [end + 100_000_000, 1, 0]]
    metrics = production_metrics(sample, 60)
    assert metrics["distinct_fps"] == round(300 / 60.1, 2)
    assert metrics["distinct_per_second"] == [4] + [5] * 59
    assert metrics["worst_seconds"] == [0] and metrics["worst_second_fps"] == 4

    keys = list(range(1, 21))
    lines = [row for k in keys for row in
             (f"key {k} {k} {900000000000 + k}", f"surface {k} {k} {900000000000 + k}")]
    raw["key"] = [[k, k, k] for k in keys]
    raw["frame"] = [[k + 10, k, k] for k in keys]
    viewer = dict(raw=raw, summary=summarize(raw), complete=True, mode="video",
                  timed_out=False, gui_exit=0, host_exit=0)
    slow = dict(raw, frame=[[k * 1_000_000 + 90_000_000, k, k] for k in keys[:-1]])
    failed = dict(raw=slow, summary=summarize(slow), complete=False)
    missing = dict(complete=False)
    pooled = aggregate([viewer, failed, missing])["summary"]
    assert pooled["failed_trials"] == [2, 3] and pooled["unmeasured_inputs"] == 20
    assert pooled["matched"] == 39 and pooled["missed"] == 1
    assert pooled["response_ms"]["p50"] == 0 and pooled["response_ms"]["p95"] == 108
    assert pooled["fps_min"] == 9.5 and pooled["fps_max"] == 10
    assert pooled["gap_ms"]["p95"] == pooled["gap_ms"]["p100"] == 1
    assert pooled["longest_hold_ms"] == viewer["summary"]["longest_hold_ms"]
    assert aggregate([missing])["summary"]["response_ms"] is None
    success = compare(lines, viewer)
    assert success["viewer_complete"] and not success["errors"]
    for changed in (dict(raw, frame=[[k + 1000000, k, k] for k in keys]),
                    dict(raw, bytes=[[0, 0, 0], [2_000_000_000, 500000, 0]])):
        stale = compare(lines, dict(viewer, raw=changed))
        assert not stale["viewer_complete"] and not stale["missed"] and stale["errors"]
    for mode in ("local", "video"):
        summary = summarize(raw, precise=mode == "video", local=mode == "local")
        assert compare(lines, dict(viewer, mode=mode, summary=summary))["viewer_complete"]
    early = compare(lines, dict(mode="video", complete=False, error="codec probe failed"))
    assert not early["viewer_complete"] and early["surface_ticks"] == 20 and early["errors"]
    for field in ("mode", "host_exit", "gui_exit", "timed_out", "summary"):
        trial = viewer.copy()
        del trial[field]
        assert not compare(lines, trial)["viewer_complete"]
    for snapshots in ([], raw["bytes"][:1]):
        partial = compare(lines, dict(raw=dict(raw, bytes=snapshots), complete=False))
        assert partial["errors"] and not partial["viewer_complete"]
        assert partial["cadence"]["full"] and partial["cadence"]["window"] is None
    for snapshots in ([], [[0, 0, 0], [30, 0, 0]], [[2, 0, 0], [30, 1, 0]]):
        assert not compare(lines, dict(viewer, raw=dict(raw, bytes=snapshots)))["viewer_complete"]
    assert not compare(lines, dict(viewer, complete=False))["viewer_complete"]
    stale = compare(lines, dict(viewer, raw=slow))
    assert stale["errors"] and not stale["viewer_complete"] and stale["missed"][0]["marker"] == 20
    for change in (dict(summary=dict(missed=[], matched=19)), dict(summary=dict(missed=[])),
                   dict(summary=dict(missed=[1])),
                   dict(timed_out=True), dict(timed_out=0), dict(gui_exit=False), dict(host_exit=1),
                   dict(error="failed")):
        rejected = compare(lines, dict(viewer, **change))
        assert rejected["errors"] and not rejected["viewer_complete"]
    for log, error in [
            (["surface 1 1 1"], "tick 1: latest key 0, surface 1"),
            (["key 1 1 1", "surface 1 2 2"], "tick 1: latest key 1, surface 2"),
            (lines + ["surface 21 19 900000000021"], "tick 21: latest key 20, surface 19")]:
        assert error in compare(log, viewer)["errors"]
    trace = ["surface 1 0 100", "surface 2 0 101", "surface 4 0 101",
             "surface 5 0 105", "surface 6 0 110"]
    probe = dict(viewer, raw=dict(raw, bytes=[[10, 0, 0], [20, 0, 0]],
                                  frame=[[9, 1, 0], [10, 2, 0], [17, 5, 0], [20, 6, 0]]))
    assert compare(trace, probe)["source_timing"] is None
    timed = ["surface 1 0 16666666 0 0 0 0", "surface 2 0 36666666 16666666 17666666 19666666 22666666"]
    timing = compare(timed + ["surface 4 0 50000000"], probe)["source_timing"]
    assert timing["count"] == 2 and timing["missing"] == 1
    assert timing["update"] == dict(p50_ms=14, p95_ms=16.666666, over_budget=0)
    assert timing["work"]["over_budget"] == timing["deadline_to_done"]["over_budget"] == 1
    assert timing["wake_lag"]["p95_ms"] == 1 and timing["pan_stamp"]["p95_ms"] == 3
    measured = compare(trace, probe)["cadence"]
    assert measured["full"]["viewer"]["count"] == 4
    window = measured["window"]
    assert (window["first_tick"], window["last_tick"]) == (2, 5)
    assert window["source_skips"] == window["downstream_omissions"] == 1
    assert window["source"]["fps"] == 500_000_000
    assert window["source"]["gap_ms"]["p50"] == 0
    assert window["viewer"]["longest_hold_ms"] == 0.000007
    assert window["relative_age_ms"]["p99"] == 0.000003
    assert compare(trace[:-1], probe)["cadence"] is None
    assert cadence({}, {}) is None and cadence({1: 1}, {1: 2}) is None
    assert cadence({1: 1, 2: 1}, {1: 2, 2: 2})["source"]["fps"] is None
    for bad in (trace + trace[-1:], trace + ["surface 7 0 109"],
                ["surface 1 0 10 1 2 3"], ["key 1 1 10 1 2 3 4"],
                ["surface 1 0 10 1 3 2 4"], ["surface 1 0 10 1 2 x 4"],
                timed + ["surface 3 0 40000000 37000000 38000000 39000000 40000000"]):
        try:
            compare(bad, probe)
        except ValueError:
            continue
        raise AssertionError("accepted invalid surface sequence")
    assert compare(lines[:1] + lines, viewer)["errors"]
    for invalid in (
        dict(viewer, complete="false"),
        dict(viewer, raw=dict(raw, frame=[[1, 1, 1], [1, 1, 1]])),
        dict(viewer, raw=dict(raw, frame=[[2, 1, 1], [1, 2, 2]])),
        dict(viewer, raw=dict(raw, bytes=[[0, 0, 0], [False, 0, 0]])),
        dict(viewer, raw=dict(raw, frame=[[1, 21, None]])),
        dict(viewer, raw=dict(raw, frame=[[False, 1, 1]])),
        dict(viewer, raw=dict(raw, key=[[1, True, 1]] + raw["key"][1:])),
        dict(viewer, raw=dict(raw, key=[[1, 1]])),
        dict(viewer, raw=dict(raw, key=[[3, 1, 1], [2, 2, 2]])),
        dict(viewer, raw=dict(raw, key=[[2, 1, 2], [3, 2, 1]])),
        dict(viewer, raw=dict(raw, key=[[1, 1, 2]])),
        dict(viewer, summary=dict(missed={})),
        dict(viewer, summary=dict(missed=[False])),
        dict(viewer, summary=dict(missed=[], matched=True)),
    ):
        try:
            compare(lines, invalid)
        except ValueError:
            continue
        raise AssertionError("accepted malformed viewer data")

    raw["frame"] = raw["frame"][:18] + [[1_200_000_000, 20, 20]]
    viewer.update(summary=summarize(raw), complete=False)
    report = compare(lines, viewer)
    assert not report["errors"] and report["missed"] == [
        dict(marker=19, poll_tick=19, surface_ticks=[19], viewer_ticks=[]),
        dict(marker=20, poll_tick=20, surface_ticks=[20], viewer_ticks=[20])]
    assert compare(lines[1:], viewer)["errors"]
    assert compare(lines[:-1], viewer)["errors"] == [
        "no surface for markers [20]", "tick 20: surface None, viewer 20"]
    raw["frame"][-1][2] = 19
    assert compare(lines, viewer)["errors"] == ["tick 20: surface 20, viewer 19"]


def loopback(work):
    # Like native/visible.cpp, run an unprivileged inetd daemon without a listener.
    sshd = shutil.which("sshd", path="/usr/sbin:/usr/bin")
    if not sshd:
        sys.exit("loopback needs sshd")
    for key in ("host", "user"):
        sp.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", key], check=True)
    Path("known").write_text("fixture " + Path("host.pub").read_text())
    Path("daemon").write_text(f"""HostKey {work}/host
AuthorizedKeysFile {work}/user.pub
AllowUsers {pwd.getpwuid(os.getuid()).pw_name}
AuthenticationMethods publickey
LogLevel ERROR
UsePAM no
StrictModes no
DisableForwarding yes
PermitTTY no
PermitUserRC no
ForceCommand {work}/cli bridge --socket {work}/sock
""")
    Path("client").write_text(f"""ProxyCommand {sshd} -i -e -f {work}/daemon
IdentityFile {work}/user
UserKnownHostsFile {work}/known
GlobalKnownHostsFile none
IdentityAgent none
IdentitiesOnly yes
""")


def stop(proc):
    proc.terminate()
    try:
        proc.wait(timeout=3)
    except sp.TimeoutExpired:
        proc.kill()
        proc.wait()


ENCODERS = ("h264_nvenc", "h264_vaapi", "libx264")
DECODERS = ("cuda", "vaapi", "software")
CODEC_ERROR = 70
PEER_CLOSED = 71


SSH_OPTIONS = ["-S", "none", "-T", "-oBatchMode=yes", "-oStrictHostKeyChecking=yes",
               "-oUpdateHostKeys=no", "-oClearAllForwardings=yes", "-oForwardAgent=no",
               "-oForwardX11=no", "-oIdentityAgent=none", "-oIdentitiesOnly=yes"]


def host_command(args, command):
    if not args.host:
        return command
    return ["ssh", "-F", args.config, *SSH_OPTIONS, "--", args.host, *command]


def trial_environment(work):
    return dict(PATH="/usr/bin:/bin:/usr/sbin", HOME=work, TMPDIR=work, XDG_RUNTIME_DIR=work,
                XDG_STATE_HOME=work, XDG_CONFIG_HOME=work, SDL_VIDEO_DRIVER="offscreen",
                SDL_RENDER_DRIVER="opengles2", EGL_PLATFORM="surfaceless",
                LIBGL_ALWAYS_SOFTWARE="1", LP_NUM_THREADS="2", N2T_GPU_LINK="0", N2T_SSH_AUTO="0")


def decoder_environment(env, decoder):
    env = env.copy()
    if decoder != "software":
        del env["LIBGL_ALWAYS_SOFTWARE"]
    default_renderer = "software" if decoder == "software" else "opengles2"
    env["SDL_RENDER_DRIVER"] = os.environ.get("SDL_RENDER_DRIVER") or default_renderer
    if env["SDL_RENDER_DRIVER"] == "software":
        # SDL can otherwise upload the software framebuffer to GL on every present.
        env["SDL_FRAMEBUFFER_ACCELERATION"] = os.environ.get("SDL_FRAMEBUFFER_ACCELERATION", "0")
    return env


def probe(role, requested, choices, command, details, **kwargs):
    env = kwargs.get("env")
    for name in choices if requested == "auto" else [requested]:
        if role == "decoder":
            kwargs["env"] = decoder_environment(env, name)
        record = dict(role=role, codec=name, exit=None)
        details["probes"].append(record)
        try:
            # Leave endpoint diagnostics on private stderr, outside the JSON report.
            proc = sp.run([*command, name], stdout=sp.PIPE, timeout=10, **kwargs)
        except sp.TimeoutExpired:
            record["error"] = "timed out"
            return None
        except OSError as error:
            print(error, file=sys.stderr)
            record["error"] = "launch failed"
            return None
        record["exit"] = proc.returncode
        if proc.returncode == 0:
            if role == "encoder":
                size = int.from_bytes(proc.stdout[:4], "big")
                marker = int.from_bytes(proc.stdout[4:8], "big")
                if not (0 < size <= 4 * 1024 * 1024 and len(proc.stdout) == size + 8
                        and 0 < marker < 1 << 21 and marker % 32 == 0):
                    record["error"] = "invalid encoder probe packet"
                    return None
            details[role] = name
            return proc.stdout
        record["error"] = "unavailable" if proc.returncode == CODEC_ERROR else "probe failed"
        if proc.returncode != CODEC_ERROR:
            break
    return None


def video(args, env, stack):
    binary = args.build / "game-video"
    build = Path(args.remote) if args.host else args.build
    details = dict(encoder=args.encoder, decoder=args.decoder, transport="ssh" if args.host else "pipe",
                   source="n2t" if args.source_socket else args.source)
    if "auto" in (args.encoder, args.decoder):
        details.update(probes=[], encoder=None, decoder=None if args.decoder == "auto" else args.decoder)
        packet = probe("encoder", args.encoder, ENCODERS,
                       host_command(args, [build / "game-video", "probe-encoder"]), details,
                       stdin=sp.DEVNULL)
        if packet is not None and args.decoder == "auto":
            packet = probe("decoder", "auto", DECODERS, [binary, "probe-decoder"],
                           details, input=packet, env=env)
        if packet is None:
            return dict(mode="video", complete=False, error="codec probe failed", **details)
    encoder, decoder = details["encoder"], details["decoder"]
    env = decoder_environment(env, decoder)
    if args.source == "n2t":
        driver = build / "remote-game.py" if args.host else Path(__file__).resolve()
        command = ["python3", driver, "video-host", "--build", build, "--encoder", encoder]
    else:
        command = [build / "game-video", "host", encoder]
        if args.source_socket:
            command.append(args.source_socket)
    command = host_command(args, command)
    host = sp.Popen(command, stdin=sp.PIPE, stdout=sp.PIPE)
    stack.callback(stop, host)
    viewer = sp.Popen([binary, "viewer", decoder], env=env, stdin=host.stdout, stdout=host.stdin)
    stack.callback(stop, viewer)
    host.stdout.close()
    host.stdin.close()
    timed_out = False
    try:
        viewer.wait(timeout=25)
        host.wait(timeout=3)
    except sp.TimeoutExpired:
        timed_out = True
        stop(viewer)
        stop(host)
    failures = [role for role, status in (("encoder", host.returncode), ("decoder", viewer.returncode))
                if status == CODEC_ERROR]
    if failures:
        details["codec_errors"] = failures
    return report(args, viewer, timed_out, host_exit=host.returncode, **details)


def fallback(args, trial):
    if args.source_socket or "error" in trial or trial.get("timed_out", True):
        return None
    host, viewer = trial["host_exit"], trial["gui_exit"]
    peer = (0, PEER_CLOSED, -signal.SIGPIPE)
    encoder = args.encoder == "auto" and trial["encoder"] in ENCODERS[:-1]
    decoder = args.decoder == "auto" and trial["decoder"] in DECODERS[:-1]
    if host == viewer == CODEC_ERROR and encoder and decoder:
        return "both"
    if host == CODEC_ERROR and viewer in peer and encoder:
        return "encoder"
    if viewer == CODEC_ERROR and host in peer and decoder:
        return "decoder"
    return None


def run(args, work, stack):
    source = Path(__file__).resolve().with_suffix(".c")
    stack.callback(os.chdir, Path.cwd())
    os.chdir(work)
    if not re.fullmatch(r"/[\w./-]+", work, re.ASCII) or len(work) > 85:
        sys.exit("use a short TMPDIR with simple path components")
    env = trial_environment(work)
    if args.mode == "video":
        return video(args, env, stack)
    size = ["--width", "1920", "--height", "1080"]
    cc = ["cc", "-O2", "-Wall", "-Wextra", source,
          *sp.check_output(["pkg-config", "--cflags", "--libs", "sdl3"], text=True).split()]

    if args.production:
        cc.extend(["-DPRODUCTION", f"-DN2T_BENCH_SECONDS={args.seconds}"])
        env["N2T_VIDEO_TRACE"] = "1"
        overlap = os.getenv("N2T_VIDEO_OVERLAP", "0")
        stages = os.getenv("N2T_VIDEO_STAGES", "0")
        rgb = os.getenv("N2T_NVENC_RGB", "0")
        if overlap not in ("0", "1", "adaptive", "early", "timed"):
            sys.exit("N2T_VIDEO_OVERLAP must be 0, 1, adaptive, early or timed")
        if stages not in ("0", "1") or rgb not in ("0", "1"):
            sys.exit("N2T_VIDEO_STAGES and N2T_NVENC_RGB must be 0 or 1")
        arm = f"n2t-arm overlap={overlap} stages={stages}"
        arm_env = dict(N2T_VIDEO_OVERLAP=overlap, N2T_VIDEO_STAGES=stages)
        if not (args.build / "n2t-video").is_file():
            sys.exit("--production requires a sibling n2t-video")

    def start(program, *options, ready):
        log = (stack.enter_context(args.server_log.open("x"))
               if program == "n2t-server" and args.server_log else sys.stderr)
        child_env = env
        if args.production and program == "n2t-server":
            print(f"n2t-bench-seconds {args.seconds}", file=log)
            print(f"{arm} nvenc_rgb={rgb}", file=log, flush=True)
            child_env = dict(env, **arm_env, N2T_NVENC_RGB=rgb)
        elif args.production and program == "n2t-wl":
            child_env = dict(env, N2T_VIDEO_STAGES=stages)
        proc = sp.Popen([args.build / program, *options], env=child_env, stdin=sp.DEVNULL, stdout=log, stderr=log)
        stack.callback(stop, proc)
        for _ in range(500):
            if proc.poll() is not None:
                break
            if Path(ready.format(proc.pid)).is_socket():
                return proc
            time.sleep(.01)
        sys.exit(f"{program} did not start")

    if args.mode != "viewer":
        sp.run([*cc, "-o", "game"], check=True, stdout=sys.stderr)
        if args.mode in ("host", "loopback"):
            Path("cli").symlink_to(args.build / "n2t")
        uri = "unix://" + work + "/sock"
        start("n2t-server", "--socket", work + "/sock", ready="sock")
        if args.game_trace:
            env["N2T_BENCH_GAME_TRACE"] = str(args.game_trace)
        bridge = start("n2t-wl", "--connect", uri, *size, "--", work + "/game",
                       ready="n2t-wl-{}")
        if args.mode == "video-host":
            # Only the adapter owns the bidirectional SSH stream.
            command = [args.build / "game-video", "host", args.encoder, work + "/sock"]
            if args.encoder != "libx264":
                del env["LIBGL_ALWAYS_SOFTWARE"]
            status = sp.run(command, env=env, timeout=30).returncode
            sys.exit(PEER_CLOSED if status == -signal.SIGPIPE else status)
        if args.mode == "host":
            print(work, flush=True)
            try:
                sys.exit(bridge.wait(timeout=175 + args.seconds))
            except (sp.TimeoutExpired, KeyboardInterrupt):
                return
    if args.mode != "local":
        remote = args.remote or work
        if args.mode == "loopback":
            loopback(work)
        ssh = shutil.which("ssh", path="/usr/bin:/bin")
        if not ssh:
            sys.exit("ssh client missing")
        config = args.config or (work + "/client")
        Path("ssh").write_text(f'#!/bin/sh\nunset LD_PRELOAD N2T_VIDEO_DECODER N2T_VIDEO_OVERLAP N2T_VIDEO_STAGES N2T_NVENC_RGB\nexec {ssh} -F "$CONFIG" '
                               f'{" ".join(SSH_OPTIONS)} "$@"\n')
        Path("ssh").chmod(0o700)
        env.update(PATH=work + ":" + env["PATH"], CONFIG=str(config))
        uri = f"ssh://{args.host or 'fixture'}/{remote}/cli bridge --socket {remote}/sock"
    sp.run([*cc, "-DPROBE", "-shared", "-fPIC", "-ldl", "-o", "probe.so"], check=True)
    if args.production:
        print(arm, file=sys.stderr, flush=True)
        env.update(arm_env)
        preferred = os.getenv("N2T_VIDEO_DECODER")
        if preferred in VIDEO_BACKENDS:
            env["N2T_VIDEO_DECODER"] = preferred
        size[-1] = "1084"  # Four pixels for the remote origin bar.
    timed_out = False
    with open("trace", "w") as out:
        binary = args.build / "n2t-gui"
        if not args.production and (args.build / "n2t-video").exists():
            binary = shutil.copy(binary, work)  # Keep the raster control helper-free.
        gui = sp.Popen([binary, "--connect", uri, "--session", "Wayland", *size],
                       env=dict(env, LD_PRELOAD=work + "/probe.so"), stdout=out, stdin=sp.DEVNULL)
        stack.callback(stop, gui)
        try:
            gui.wait(timeout=20 + args.seconds)
        except sp.TimeoutExpired:
            timed_out = True
            stop(gui)
    result = report(args, gui, timed_out, production=args.production)
    if args.production:
        result["preferred_decoder"] = env.get("N2T_VIDEO_DECODER", "nvidia")
    return result


def report(args, gui, timed_out, **details):
    raw = dict(frame=[], key=[], bytes=[])
    trace = Path("trace")
    result = dict(mode=args.mode, raw=raw, gui_exit=gui.returncode, timed_out=timed_out,
                  complete=False, **details)
    if details.get("production"):
        result.update(bench_seconds=args.seconds, marker_timing=marker_timing(args.seconds))
    try:
        if trace.exists():
            with trace.open("rb") as stream:
                for number, line in enumerate(stream, 1):
                    try:
                        fields = line.decode("ascii").split()
                        if len(fields) == 5 and fields[0] == "bytes" and details.get("production"):
                            result.setdefault("monotonic_ns", []).append(int(fields.pop()))
                        kind, a, b, c = fields
                        row = list(map(int, (a, b, c)))
                        if min(row) < 0:
                            raise ValueError("negative sample")
                        raw[kind].append(row)
                    except (KeyError, ValueError) as error:
                        result.setdefault("error", f"invalid trace line {number}: {error}")
        if "error" in result:
            return result
        if "monotonic_ns" in result:
            stamps = result["monotonic_ns"]
            if (len(stamps) != len(raw["bytes"]) or stamps[0] < 0
                    or any(a >= b for a, b in zip(stamps, stamps[1:]))):
                raise ValueError("invalid monotonic snapshots")
        keys = raw["key"]
        check_input_timing(keys)
        if [k for _, k, _ in keys] != list(range(1, 21))[:len(keys)]:
            raise ValueError("expected keys 1 through 20 in order")
        if args.mode == "video" or details.get("production"):
            previous = last_time = 0
            for observed, tick, marker in raw["frame"]:
                if observed < last_time or not previous < tick <= 65535 or marker > 20:
                    raise ValueError("invalid video frame")
                previous, last_time = tick, observed
            if len(raw["bytes"]) < 2:
                responses(raw)  # Check marker timing even on a partial trace.
        if len(raw["bytes"]) >= 2:
            summary = summarize(raw, args.stability_check, args.mode == "local")
            if args.mode == "video":
                check_video_window(raw)
            if len(keys) == 20:
                if details.get("production"):
                    result["measurement"] = production_metrics(raw, args.seconds)
                result.update(summary=summary, complete=processes_ok(result) and not summary["missed"]
                              and injections_on_time(keys))
    except (OSError, ValueError, OverflowError) as error:
        result["error"] = str(error)
    if not result["complete"] and Path("n2t/n2t.log").exists():
        print(Path("n2t/n2t.log").read_text()[-1500:], file=sys.stderr)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["local", "loopback", "host", "viewer", "video",
                                         "video-host", "check", "compare"])
    parser.add_argument("--production", action="store_true", help="host/viewer or loopback H.264 markers and endpoint stderr trace")
    parser.add_argument("--encoder", choices=[*ENCODERS, "auto"])
    parser.add_argument("--decoder", choices=[*DECODERS, "auto"])
    parser.add_argument("--repeat", type=int, help="run N fresh video trials and pool their results")
    parser.add_argument("--stability-check", action="store_true", help="gate video --repeat 10")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--source", choices=["synthetic", "n2t"], help="start a fresh video source")
    source.add_argument("--source-socket", help="attach to an existing fresh n2t host socket")
    parser.add_argument("--build", type=Path, default=Path("build"))
    parser.add_argument("--game-trace", type=Path, help="game log to read for compare or create for local, loopback or host")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--host")
    parser.add_argument("--remote")
    parser.add_argument("--server-log", type=Path, help="host stderr file to create for production loopback or read for compare")
    parser.add_argument("--gui-log", type=Path, help="viewer stderr for production compare")
    parser.add_argument("--viewer-json", type=Path)
    args = parser.parse_args()
    seconds = os.getenv("N2T_BENCH_SECONDS", "5")
    if seconds not in ("5", "60"):
        parser.error("N2T_BENCH_SECONDS must be 5 or 60")
    args.seconds = int(seconds) if args.production else 5
    if args.production and args.mode not in ("host", "viewer", "loopback"):
        parser.error("--production requires host, viewer or loopback")
    if args.stability_check and (args.mode != "video" or args.repeat != 10):
        parser.error("--stability-check requires video --repeat 10")
    if args.repeat is not None and (args.mode != "video" or args.repeat < 1):
        parser.error("--repeat requires video mode and a positive trial count")
    if args.source_socket is not None:
        if args.mode != "video" or not re.fullmatch(r"/[a-zA-Z0-9_./-]+", args.source_socket):
            parser.error("--source-socket requires video mode and a simple absolute path")
        if args.repeat and args.repeat > 1:
            parser.error("start a fresh n2t source for each video trial")
    if args.mode in ("video", "video-host"):
        args.encoder = args.encoder or "libx264"
    elif args.encoder:
        parser.error("--encoder requires video or video-host mode")
    if args.mode == "video":
        args.source = args.source or "synthetic"
        args.decoder = args.decoder or "software"
    elif args.decoder or args.source:
        parser.error("--source and --decoder require video mode")
    if args.production and args.mode == "loopback":
        if not args.server_log or args.gui_log:
            parser.error("production loopback needs --server-log FILE and writes viewer diagnostics to stderr")
        args.server_log = args.server_log.absolute()
    elif (args.server_log or args.gui_log) and not (args.server_log and args.gui_log and args.mode == "compare"):
        parser.error("use both --server-log and --gui-log with compare")
    if args.mode == "compare":
        if not args.game_trace or not args.viewer_json:
            parser.error("compare needs --game-trace FILE --viewer-json FILE")
        try:
            with args.game_trace.open() as lines:
                result = json.loads(args.viewer_json.read_text())
                report = compare(lines, result)
            if result.get("production") or args.server_log:
                if not args.server_log or result.get("production") is not True or result.get("mode") not in ("viewer", "loopback"):
                    parser.error("production compare needs a production viewer and both endpoint logs")
                duration = result.get("bench_seconds", 5)
                raw = result["raw"]
                if len(raw.get("bytes", [])) == 2 and len(raw["key"]) == 20 and "summary" in result:
                    metrics = production_metrics(raw, duration)
                    report["measurement"] = metrics
                    if ("bench_seconds" in result or "measurement" in result or "marker_timing" in result) and (
                            result.get("measurement") != metrics or result.get("marker_timing") != metrics["marker_timing"]):
                        raise ValueError("inconsistent production measurement")
                    if result["summary"] != summarize(raw):
                        report["errors"].append("inconsistent production summary")
                if not report["viewer_complete"]:
                    report["errors"].append("inconsistent or incomplete production trial")
                with args.server_log.open() as server, args.gui_log.open() as gui:
                    check_host_duration(server, duration)
                    server.seek(0)
                    report["video"] = video_stats = correlate(
                        server, gui, result.get("preferred_decoder", "nvidia"), incomplete=not result["complete"])
                    server.seek(0)
                    gui.seek(0)
                    stages = stage_summary(server, gui)
                    if stages:
                        report["stages"] = stages
                        server.seek(0)
                        video_stats["encoder_paths"] = encoder_paths(server)
                if not video_stats["verified"]:
                    report["errors"].append("no verified H.264 presentation")
                if video_stats.get("unmatched"):
                    report["errors"].append("unmatched server encode")
                if video_stats["failed"]:
                    report["errors"].append("H.264 decode or presentation failure")
                if video_stats["awaiting_repair"]:
                    report["errors"].append("no exact repair after final video")
        except (OSError, ValueError, KeyError, TypeError, OverflowError) as error:
            parser.error(f"cannot compare traces: {error}")
        print(json.dumps(report))
        sys.exit(0 if report["viewer_complete"] and not report["errors"] and not report["missed"] else 1)
    if args.viewer_json:
        parser.error("--viewer-json requires compare")
    if args.game_trace:
        if args.mode in ("check", "viewer", "video"):
            parser.error("--game-trace requires local, loopback or host")
        args.game_trace = args.game_trace.absolute()
        if args.game_trace.exists():
            parser.error("--game-trace needs a new file")
    if args.mode == "check":
        self_test()
        sys.exit()
    args.build = args.build.resolve()
    if args.mode == "viewer" or (args.mode == "video" and args.host):
        if not (args.config and re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]*", args.host or "")
                and re.fullmatch(r"/[a-zA-Z0-9_./-]+", args.remote or "")):
            parser.error("SSH needs --config FILE --host ALIAS --remote /absolute/path")
        args.config = args.config.resolve()
    elif args.host or args.config or args.remote:
        parser.error("SSH options require viewer or video with --host")
    if args.mode == "video-host" and args.encoder == "auto":
        parser.error("select auto on the video driver")
    if args.mode == "video-host":
        # Unwind the server and bridge if the local viewer or SSH session closes.
        for sig in (signal.SIGTERM, signal.SIGHUP):
            signal.signal(sig, lambda signum, frame: sys.exit(128 + signum))
    count = args.repeat or 1
    trials = []
    for i in range(count):
        if count > 1:
            print(f"Trial {i + 1}/{count}", file=sys.stderr)
        attempt = argparse.Namespace(**vars(args))
        automatic = "auto" in (args.encoder, args.decoder)
        while True:
            try:
                with tempfile.TemporaryDirectory() as work, ExitStack() as stack:
                    trial = run(attempt, work, stack)
            except (OSError, KeyError, ValueError) as error:
                if count == 1 and not automatic:
                    raise
                print(error, file=sys.stderr)
                trial = dict(mode=args.mode, complete=False, error="trial setup failed")
            if trial is None:  # Host mode has no viewer trace.
                sys.exit()
            trials.append(trial)
            if not automatic:
                break
            trial.update(requested_encoder=args.encoder, requested_decoder=args.decoder, run=i + 1)
            role = fallback(args, trial)
            if not role:
                break
            trial["fallback"] = role
            attempt.encoder = "libx264" if role in ("encoder", "both") else trial["encoder"]
            attempt.decoder = "software" if role in ("decoder", "both") else trial["decoder"]
    result = aggregate(trials) if len(trials) > 1 else trials[0]
    if args.stability_check:
        result["stability"] = stability_check(trials)
    print(json.dumps(result))
    sys.exit(0 if result["complete"] and (not args.stability_check or result["stability"]["passed"]) else 1)
