# Remote game benchmarks for raster and H.264 over SSH

Start with the [raster control](#reproduce) or [production H.264](#two-host-production-h264-measurement). The [streaming report](remote-game-streaming.md) separates live results from prototype and replay evidence.

## Reproduce

Run the [driver](../tools/bench/remote-game.py) with the [SDL scene and probe](../tools/bench/remote-game.c) to measure an **active writer**. Machine A runs the synthetic game under n2t-wl and the server. Machine B runs n2t-gui and injects keys. The SSH arm uses the ordinary n2t SSH transport and bridge. No spectator, codec, desktop capture or production patch is involved.

Use a Linux checkout at the same revision on each machine, with the normal n2t build dependencies, dynamically linked SDL3, Mesa software GLES, Python 3, pkg-config, cc and OpenSSH. Run as an ordinary user. From the repository root, with a short absolute private TMPDIR on an executable filesystem, build the binaries and run the controls. Pass a prebuilt Ghostty prefix to make if needed. The driver also accepts `--build PATH`.

```sh
make -j2 build/n2t build/n2t-server build/n2t-wl build/n2t-gui
python3 tools/bench/remote-game.py check
python3 tools/bench/remote-game.py local >local.json
python3 tools/bench/remote-game.py loopback >loopback.json
```

Local uses Unix with shared memory available. Loopback uses fresh keys and an unprivileged sshd in inetd mode via ProxyCommand, following [visible.cpp](../tools/bench/native/visible.cpp). It opens no listener and uses no TCP link. Both arms use a private runtime directory and server socket, offscreen GUI, software GLES requested with two llvmpipe threads, and GPU link disabled.

On **A**, start a fresh private game for each two-host run.

```sh
python3 tools/bench/remote-game.py host
```

Copy the printed absolute directory to B. The host waits up to 180 seconds. Stop it with Ctrl-C after the viewer finishes. Use only a trusted benchmark account and directory. On **B**, use a dedicated SSH config with alias `game-a`, HostName, User, absolute IdentityFile and UserKnownHostsFile with a previously verified host key. The wrapper disables connection sharing, forwarding and host key updates. Authentication must work in batch mode without an agent. Replace the sample path with A's output.

```sh
python3 tools/bench/remote-game.py viewer --host game-a \
  --config /private/bench/ssh.conf --remote /tmp/tmp01234567 >viewer.json
```

The viewer connects to `ssh://game-a//tmp/tmp01234567/cli bridge --socket /tmp/tmp01234567/sock`. The temporary cli symlink selects A's built n2t. B needs only the GUI build and probe dependencies. Keep stderr, exit status, JSON, revision, host specs, load, SSH configuration without secrets and path conditions per trial. Use fresh output filenames. A missing marker, a full interval of injection lag, viewer failure or timeout fails the trial. Setup failures can exit before JSON is available. The viewer watchdog is 25 seconds.

## Two-host production H.264 measurement

Use the same checkout and the SSH prerequisites above. This uses the ordinary
writer, Wayland game, server and GUI. Both binaries need a trusted sibling
`n2t-video` built with libavcodec, libavutil and libswscale. Use fresh private
files for each run. The separate `video` mode and `video-pairs.py` exercise the
standalone adapter and cannot verify this path.

**A, game host** — leave this running and give B the printed directory.

```sh
make -j2 build/n2t build/n2t-server build/n2t-wl build/n2t-video
python3 tools/bench/remote-game.py host --production --game-trace game.log 2>server.log
```

**B, viewer** — substitute A's printed directory and the dedicated configuration.

```sh
make -j2 build/n2t-gui build/n2t-video
python3 tools/bench/remote-game.py viewer --production --host game-a \
  --config /private/bench/ssh.conf --remote /tmp/tmp01234567 >viewer.json 2>gui.log
```

**A** — stop the host with Ctrl-C after B finishes. Bring A's game.log and
server.log together with B's viewer.json and gui.log for the same trial.
Keep stderr private since other diagnostics may appear there.

**Either host, offline** — run this even if the viewer failed. Require both
the viewer and comparison to exit successfully.

```sh
python3 tools/bench/remote-game.py compare --game-trace game.log --viewer-json viewer.json \
  --server-log server.log --gui-log gui.log >comparison.json
```

The driver opts each endpoint into `N2T_VIDEO_TRACE=1`. Lines beginning with
`n2t-video ` contain only event, stream, sequence, frame type, base sequence
and effective backend. Server encode follows queue acceptance. GUI present
follows successful presentation. Failed decode or presentation has no decoder
credit. The first exact presentation after video or failure counts as repair,
even at the same sequence. Initial and subsequent exact frames earn no video
credit. No trace travels on the wire.

Comparison matches packets in order by stream, sequence, type and base.
It rejects missing or duplicate packets, broken references, failed frames and
zero verified H.264 presentations. Pair counts use encoder/decoder order.
Mixed means multiple observed pairs. Fallback lists report observed alternatives
to NVIDIA for encode and to the viewer’s recorded decoder preference
(NVIDIA by default), without inferring why a backend was skipped.
Stream IDs and sequences can repeat across trials, so never combine runs.

The remote GUI reserves four extra rows for its origin bar. Two complementary
rows of black and white blocks carry a 16-bit tick and five input bits.
The game checks keyboard focus for each received key and freezes the pan
350 ms after T by default to let the viewer drain and observe idle repair. The original
raster controls retain RGB markers and run without GUI helper discovery.

For a minute of production measurement set `N2T_BENCH_SECONDS=60` on
both host and viewer, or once for loopback. The only other value is the
default `5`. The 20 inputs remain A through T. Their spacing changes from
250 ms to 3 s, with T at 57 s and the freeze 3.1 s after T. Both runs
allow one second to drain after the window. Keep the one-second response
deadline and 250 ms injection lag limit in mind when reviewing failures.
Trial completion and production comparison require every injection lag to be
strictly below 250,000,000 ns. The JSON summary rounds lag to three decimal
places in milliseconds, so a passing trial can still show 250.0 ms.

For a timed RGB minute, build both endpoints as above before starting A.
Use the default GOP 60 helper. Run from the checkout root with fresh
private log files for each trial.
For the control change `timed` to `adaptive` on both machines.

**A** — send B the printed temporary directory and leave the host running.

```sh
N2T_BENCH_SECONDS=60 N2T_VIDEO_OVERLAP=timed N2T_VIDEO_STAGES=1 N2T_NVENC_RGB=1 \
  python3 tools/bench/remote-game.py host --production --game-trace game.log 2>server.log
```

**B** — replace the remote directory and config path before running.

```sh
N2T_BENCH_SECONDS=60 N2T_VIDEO_OVERLAP=timed N2T_VIDEO_STAGES=1 N2T_VIDEO_DECODER=nvidia \
  python3 tools/bench/remote-game.py viewer --production --host game-a \
  --config /private/bench/ssh.conf --remote /tmp/tmp01234567 >viewer.json 2>gui.log
```

Stop A after B exits and run the offline comparison above. It checks the
server log’s `n2t-bench-seconds` marker against the viewer duration.
Only historical five-second runs may omit the marker. Viewer input times
must never decrease and deadlines must increase and precede or equal submission.

The probe reads pixels before presentation in both modes. Five-second
`before_present` samples retain the original timestamp. Minute-long
`after_present` samples timestamp distinct ticks after a successful
`SDL_RenderPresent` return. This includes time blocked in that call.
The offscreen renderer cannot measure physical scanout or panel latency.
Compare latency only within the same timing mode.

Viewer and comparison JSON include `measurement.marker_timing`,
`distinct_fps` over the byte snapshot window, `distinct_per_second`,
`worst_second_fps` and all tied `worst_seconds` (zero-based). Bins start
at the first snapshot, include empty seconds and exclude the right edge.
The final bin ends at the earlier of the last snapshot or nominal window
end. Counts stay raw. The worst rate and ties use each count divided by
the observed bin duration in seconds, before rounding. For a 59.8 s
snapshot window the last bin spans 0.8 s. For a 60.1 s window the extra
0.1 s contributes only to aggregate fps on a nominal 60 s run.
Comparison reads duration from viewer JSON. Its `video.timed_events`
counts server `n2t-timed` lines across the whole trace. Enable stage
logging to distinguish zero submissions from missing instrumentation.

**Either host, local checks** — run `python3 tools/bench/remote-game.py check`
for deterministic correlation checks and `make test-game-production` for the
software helper, server and GUI socketpair marker test. These need no SSH.


### Host source timing and four RGB minute runs

On A, combine `--production --game-trace game.log` with
`N2T_BENCH_SECONDS=60 N2T_VIDEO_STAGES=1` as above. Set stages to 0
to disable timing. Key rows and five-second runs keep four fields.
Timed rows use `surface tick marker done_ns due_ns wake_ns events_ns drawn_ns`.
All timestamps use the game's SDL clock. The nominal deadline comes from
the original 60 Hz schedule. Wake is sampled after any delay, events after
polling and the freeze check, drawn after pan and stamp, and done on return
from `SDL_UpdateWindowSurface`.

`comparison.json` reports `source_timing` across all completed game surfaces,
including startup. It is null without timed rows. With partial coverage,
`count` and `missing` count timed and untimed surfaces. Skipped ticks have
no samples. Each span reports nearest-rank p50 and p95 in milliseconds
and `over_budget`, the count strictly above 1/60 s. The consecutive spans
are `wake_lag`, `events`, `pan_stamp` and `update`. The totals are `work`
(wake to done) and `deadline_to_done` (due to done). Trace writes can
affect subsequent ticks. Update completion does not establish when the
compositor consumed the frame. Never subtract viewer times from game times.

These four saved runs used RGB and stage logging before source timing was
added. Source fps and completion gaps use `cadence.window.source` between
the first and last matched ticks in the viewer window. Viewer fps and
the slowest one-second bin use `measurement`. All four matched 20/20 inputs.

| Run | Overlap | Source fps | Source gap p50 / p95 (ms) | Viewer fps | Worst second (fps) |
| --- | --- | ---: | ---: | ---: | ---: |
| live-5v15twll | adaptive | 46.56 | 21.27 / 27.04 | 44.00 | 36 |
| live-9j5hhgir | adaptive | 47.47 | 20.74 / 26.49 | 43.83 | 11 |
| live-h05ljsfs | timed | 45.80 | 21.69 / 27.33 | 44.23 | 37 |
| live-0c9ij1p9 | timed | 45.46 | 21.90 / 27.17 | 43.33 | 32 |

The median source gap exceeded the 16.67 ms budget in every run.
These historical gaps include scheduling and any blocking in the game.
They cannot isolate individual stages or establish an overlap winner.

### Minute probe smoke test

This dummy SDL viewer draws advancing marker blocks and handles the real
probe’s injected events. It tests local presentation and scheduling only.
The mock keeps drawing through the drain. Require every bin to advance
and reject any hold of a second or longer, including at the window edges.

```bash
set -e
d=$(mktemp -d)
cc -O2 -DPROBE -DPRODUCTION -DN2T_BENCH_SECONDS=60 -shared -fPIC tools/bench/remote-game.c \
  $(pkg-config --cflags --libs sdl3) -ldl -o "$d/probe.so"
cc -O2 tools/bench/test-minute-probe.c $(pkg-config --cflags --libs sdl3) -o "$d/mock"
timeout 75 env SDL_VIDEO_DRIVER=dummy LD_PRELOAD="$d/probe.so" "$d/mock" >"$d/trace"
python3 - "$d" <<'PY'
import os, runpy, sys
from types import SimpleNamespace
driver = runpy.run_path("tools/bench/remote-game.py")
os.chdir(sys.argv[1])
args = SimpleNamespace(mode="viewer", seconds=60, stability_check=False)
r = driver["report"](args, SimpleNamespace(returncode=0), False, production=True)
assert r["complete"], r.get("error")
m, s = r["measurement"], r["summary"]
bins = m["distinct_per_second"]
assert m["marker_timing"] == "after_present" and len(bins) == 60 and min(bins) > 0
assert s["matched"] == 20 and s["longest_hold_ms"] < 1000
assert r["raw"]["frame"][-1][0] > r["raw"]["bytes"][-1][0]
print(len(bins), min(bins), s["matched"], s["longest_hold_ms"])
PY
```

### Production SSH loopback

For a single-machine check with the same game and viewer, use the existing
inetd SSH fixture. It runs a private sshd over pipes with temporary keys and
no network listener. Build the programs for both endpoints as above. Pick a
fresh directory for every run.

```sh
out=$(mktemp -d) && (
  viewer=0
  compare=0
  python3 tools/bench/remote-game.py loopback --production \
    --game-trace "$out/game.log" --server-log "$out/server.log" \
    >"$out/viewer.json" 2>"$out/gui.log" || viewer=$?
  python3 tools/bench/remote-game.py compare --game-trace "$out/game.log" \
    --viewer-json "$out/viewer.json" --server-log "$out/server.log" \
    --gui-log "$out/gui.log" >"$out/comparison.json" || compare=$?
  printf 'viewer=%s compare=%s\n' "$viewer" "$compare"
  [ "$viewer" -eq 0 ] && [ "$compare" -eq 0 ]
)
```

Both exit codes must be zero. A backend change on a predicted frame or a missing
final exact presentation invalidates a trial. The measurement window runs
from input 1 to 20 plus the final input interval. Traffic in that window
excludes initial setup and can exclude the final repair. The video count
covers the entire session.

On 22 December 2026 ten production loopback trials on the RTX 2050 used
NVIDIA at both endpoints. Each matched 20/20 keys, presented two IDRs and
one exact repair and reported no failed frames. These runs include n2t-wl,
the SSH bridge, SDL offscreen rendering and marker readback. They exclude
Wi-Fi and physical scanout.

| Trial | H.264 frames | Distinct fps | Input p50 / p95 ms | Downstream Mbps |
|---|---:|---:|---:|---:|
| 1 | 74 | 12.8 | 249.01 / 322.95 | 2.305 |
| 2 | 76 | 13.2 | 244.98 / 382.46 | 2.339 |
| 3 | 75 | 13.4 | 257.11 / 346.34 | 2.380 |
| 4 | 74 | 13.0 | 291.79 / 322.03 | 2.304 |
| 5 | 73 | 12.6 | 243.39 / 315.85 | 2.354 |
| 6 | 71 | 12.4 | 261.22 / 356.59 | 2.249 |
| 7 | 81 | 14.2 | 240.69 / 300.71 | 2.580 |
| 8 | 81 | 14.0 | 234.31 / 277.10 | 2.505 |
| 9 | 72 | 12.4 | 254.42 / 317.38 | 2.282 |
| 10 | 79 | 13.8 | 261.47 / 318.42 | 2.489 |

All 756 presentations and 200 inputs matched. No trial reached the
57 fps or sub-50 ms median response targets.

### Debian NVIDIA LAN run `live-rk7tqyt9`

On 22 December 2026 the synthetic Wayland game over SSH matched 20/20
inputs. This single production GUI run excludes X11 and physical display
delay. All 199 NVIDIA-to-NVIDIA video presentations verified across the
session (4 IDR, 195 P), with one exact repair and no fallback. The five-second
window had 169 distinct frames (33.8 fps), 6.704 Mbit/s down and 0.008 up.
Frame gaps were 28.602/40.827 ms at p50/p95. The 168 gaps advanced
1/2/3/4 source ticks 58/92/16/2 times respectively. The game can skip ticks.

Nearest-rank percentiles use sorted sample ⌈pn/100⌉, counting from one.
Injection to first matching pixels took 89.472/107.376 ms at p50/p95
(131.457 ms maximum). Eleven keys appeared on the game poll tick
(79.964 ms median) and nine appeared 1–3 ticks later (96.742 ms median).
Poll to first surface took 18.468 ms median. Later matches added a median
15.020 ms between surface updates. Subtracting poll-to-matched-surface
duration per key left 61.665 ms median across both directions combined.
Across the 169 frames, viewer time minus matching surface time rose
17.958/31.248 ms at p50/p95 above its window minimum. This measures
relative age assuming stable clock offset and cannot isolate one-way delay.

The server coalesces updates while one video frame awaits ACK. To target
a median below 50 ms, first time input delivery, encode, ACK wait, decode
and presentation on each endpoint’s own clock. Then A/B one overlapping
encode at equal byte budgets, retaining the reference ACK gate and never
ACKing early. Earlier local software overlap saved 29.83 ms at input p95
but cost 32.5% more H.264 bytes.

The NVIDIA GBM device probe failed nonfatally at startup. `N2T_GPU_LINK=0`
still probes DMA-BUF. Isolate that probe by passing `--software` to the
benchmark’s `n2t-wl` bridge alone.

### Injected codec failures

`make test-video-fallback` requires NVIDIA, VA-API and software codecs.
The test links a private helper that returns a codec error on the seventh
hardware send at each endpoint. Its socketpair trace must show six NVIDIA
frames, six VA-API frames, then software with an IDR at each switch and
an exact final repair. The production binary has no injection switch.

A separate SSH loopback run with these faults recovered through both
switches, but skipped the first visible input response during a 400 ms
hold. Comparison correctly failed the trial. A second experiment rejected
the twentieth decoder packet, a P frame. The GUI reported the failure,
then presented exact replay for the rest of the session with 20/20 visible
responses. Downstream traffic rose to 284.94 Mbps. The comparison still
reported a failed video frame. These experiments inject API errors and do
not simulate a physical device reset.

## Reading the JSON

The 1920 × 1080 scene pans 13 pixels per scheduled tick across a deterministic texture, with a 60 Hz target and skipped overdue ticks. The [GPU marker technique](../tools/bench/native/gpu-marker.c) samples two complementary RGB patches just before SDL presentation. Green and blue encode the scheduled tick. Red identifies the last key sampled by the game. Invalid complementary pixels after startup or decreasing IDs fail the probe. Two synchronous reads can stall rendering. They check only the markers.

* `raw.frame` rows contain viewer nanoseconds, distinct tick ID and input ID. Skipped IDs combine producer skips and downstream losses. Repeated presents do not count.
* `raw.key` rows contain viewer nanoseconds immediately before SDL injection, unique ID (A through T, 1–20) and scheduled nanoseconds. An independent thread starts one second after the first valid frame and injects every 250 ms, aligned to 15 nominal ticks. The fixed phase can bias latency. Repeat with other phases before drawing conclusions.
* `summary.response_ms` uses the first matching ID within one second of its scheduled key, including a drain interval. Both timestamps use the viewer SDL clock. An unrelated present cannot satisfy the key. A superseded response may never become visible even when the game received the key. Inspect `missed` alongside nearest-rank p50, p95, p99 and p100 of matches. With 20 inputs p99 is the maximum.
* `raw.bytes` gives two snapshots of viewer nanoseconds and cumulative successful readv and writev bytes around the five-second input window. SSH `down_mbps` and `up_mbps` estimate plaintext rates from **all GUI descriptors**. The SSH pipes use these calls in [n2t_transport.c](../libn2t/n2t_transport.c). Other I/O may contribute. This excludes encryption overhead and misses shared memory, so Unix rates are null.
* `distinct` and `fps` count changes in the half-open interval between snapshots. `gap_ms` uses consecutive changes inside it. `longest_hold_ms` also includes either edge of the window, counting the full window during a complete freeze. Neither measure establishes image age or on-time delivery.

## Two-machine LAN baseline

On 21 December 2026, the viewer matched **50 of 60 inputs** within the deadline across three untraced runs. Among those 50 matches, pooled response was **580.1 ms p50 and 693.9 ms p95**. The 1080p60 scene delivered 3.2–4.4 distinct fps. Every trial failed the all-inputs criterion despite normal GUI exits. The [raw results](https://github.com/hugoocoto/n2t/blob/main/docs/paper/bench-results/remote-game-lan.json) include both game traces, comparison reports, loads, stderr and exit codes.

Both machines built `a617240` with the working-tree benchmark driver identified by hash in the results. Debian 13.8 hosted the game on a Ryzen 5 3600 with SDL 3.2.10 and gigabit Ethernet. The Arch Linux viewer used a Core i5-12450H, SDL 3.4.22 and Wi-Fi. Ten pings before the trials ranged from 3.1 to 57.1 ms. Each run opened a fresh SSH connection. Mesa warned about forcing software rendering. A separate viewer probe logged OpenGL ES 2 and llvmpipe on its first valid frame.

| Trial | Matched | Distinct fps | Longest hold ms | Matched response p50 / p95 ms | Down Mbit/s | Missed IDs |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Baseline 1 | 18/20 | 4.0 | 516.1 | 601.3 / 737.1 | 224.8 | 1, 19 |
| Baseline 2 | 13/20 | 3.2 | 1416.7 | 580.1 / 644.4 | 182.3 | 14–20 |
| Baseline 3 | 19/20 | 4.4 | 310.9 | 563.0 / 649.9 | 242.6 | 14 |
| Game trace 1 | 18/20 | 4.2 | 285.8 | 460.1 / 739.7 | 238.0 | 7, 14 |
| Game trace 2 | 18/20 | 4.0 | 425.0 | 555.5 / 807.4 | 231.9 | 1, 18 |
| Renderer check | 19/20 | 4.4 | 306.5 | 514.1 / 681.0 | 247.1 | 17 |

Baseline 2 had the lowest p95 and the most misses. A 2.11 s gap crossed the end of the measurement window. Markers 14 and 15 appeared about 2.4 s after injection, beyond the one-second deadline. The probe never sampled 16–20.

In the two traced runs, the game polled all 40 keys in order and updated the surface for every marker. Within the first and last sampled ticks of each input window, the game recorded 201 and 164 successful surface updates. The viewer sampled 21 and 20 of them. Every sampled tick agreed with the game. All four missed markers had 8–17 successful updates each and zero viewer samples. The traces locate those misses after the game produced the responses. They cannot distinguish bridge, server, transport or viewer delays. Timing ends before presentation.

## H.264 over SSH prototype

On 21 December 2026, a standalone [video probe](../tools/bench/game-video.c) ran on the same wired Debian host and Wi-Fi laptop. It shares the [pan](../tools/bench/game-scene.h), input schedule and summary calculations with the raster benchmark. **59 of 60 responses matched**, with pooled p50 of **42.5 ms** and p95 of **70.5 ms** across the three VA-API trials. The [raw results](https://github.com/hugoocoto/n2t/blob/main/docs/paper/bench-results/game-video-lan.json) retain the failed trials and development runs.

| Viewer | Matched | Distinct fps | Longest hold ms | Matched p50 / p95 ms | Down Mbit/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| VA-API 1 | 20/20 | 58.0 | 92.0 | 43.9 / 63.8 | 10.48 |
| VA-API 2 | 19/20 | 53.8 | 365.8 | 44.3 / 130.0 | 9.97 |
| VA-API 3 | 20/20 | 59.4 | 66.8 | 33.1 / 52.2 | 10.79 |
| Software | 20/20 | 13.2 | 228.7 | 260.0 / 296.7 | 2.45 |

The host encoded with x264 on the CPU. The GTX 1660 SUPER used Nouveau and the NVENC initialization check failed to load `libcuda.so.1`. The VA-API viewer required hardware frames, downloaded NV12 and uploaded it to an SDL texture. These trials also allowed GPU rendering, so the software row changes two variables. The second trial jumped from tick 246 with input 12 to tick 267 with input 14. The host checks input order, but multiple inputs can precede one sample. The third trial logged an x264 VBV underflow. In a separate 120-frame capture, mean / worst SSIM against the regenerated YUV420P pan was 0.8372 / 0.6426. Image quality still needs evaluation with real content.

The probe sends one-byte synthetic input IDs directly to the scene over SSH and times their first matching rendered pixels before offscreen presentation. This bypasses the n2t input, Wayland, server and GUI paths and excludes physical display delay. Rates count complete compressed records including the eight-byte header before SSH encryption. Each rendered frame returns one credit after presentation. At most three can be outstanding, and the host skips overdue ticks. An earlier unbounded software trial missed every deadline. These short sequential runs cannot isolate the effect of credit.

The marker uses 16 tick bits and five input bits, with complementary rows of 16 × 16 grayscale blocks. The viewer reads the central 8 × 8 green samples per block, rejects low contrast and checks every reconstructed code against the source header. Only rendered pixels supply the measured ID. The first x264 trial with a 200 kbit VBV erased the marker. The reported x264 runs use the superfast preset, zero latency tuning, a 12 Mbit/s target and a 1.2 Mbit VBV.

### n2t-backed SSH results

The [integrated traces](https://github.com/hugoocoto/n2t/blob/main/docs/paper/bench-results/game-video-n2t-ssh.json) preserve numeric viewer samples, settings and summaries from the supplied `n2t.json` and `pacing.json` captures with original file hashes. Each batch contains three five-second input windows. Quantiles pool matched responses or within-window gaps. Rates span trials and holds include window edges.

| SSH source | Matched | Distinct fps | Response p50 / p95 ms | Gap p95 ms | Max hold ms | Down Mbit/s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Standalone bounded1–3 | 59/60 | 53.8–59.4 | 42.5 / 70.5 | 23.2 | 365.8 | 9.97–10.79 |
| n2t | 60/60 | 44.8–49.2 | 112.5 / 141.8 | 30.8 | 228.5 | 8.52–9.44 |
| pacing | 60/60 | 45.8–49.2 | 111.0 / 136.6 | 31.2 | 46.8 | 8.93–9.37 |

All three rows use CPU libx264 and hardware VA-API decode. With `--source n2t`, the [adapter](../tools/bench/game-source.c) injects ordinary n2t keys and reads local SHM replay from the server serving the Wayland SDL game. The probe owns the SSH media records and credits outside the n2t protocol. It still bypasses the production GUI. The standalone archive hashes cover its bounded and software builds only. Of the three standalone source hashes, only `game-scene.h` matches this checkout. Both `game-video.c` and `remote-game.py` have changed. Earlier development runs differed in buffering and marker conversion. The integrated files lack build IDs and a documented intervention. Neither the latency difference nor the shorter worst hold isolates a stage or proves a pacing improvement.

### Run the video probe

Build on both hosts with SDL3 and FFmpeg development packages. Start with a local pipe check. The video mode accepts `--build` for the local binary directory.

```sh
make -j2 build/game-video build/n2t build/n2t-server build/n2t-wl
python3 tools/bench/remote-game.py video
```

### Live H.264 matrix

Choose the host encoder and viewer decoder independently for synthetic and n2t sources. Each cell is a supported route, with hardware availability checked at runtime.

| Host `--encoder` | `--decoder software` | `--decoder vaapi` | `--decoder cuda` |
| --- | --- | --- | --- |
| `libx264` | CPU → CPU (default) | CPU → VA-API | CPU → NVDEC |
| `h264_nvenc` | NVENC → CPU | NVENC → VA-API | NVENC → NVDEC |
| `h264_vaapi` | VA-API → CPU | VA-API → VA-API | VA-API → NVDEC |

Run all nine explicit pairs locally or from the viewer on two hosts. Use the build and dedicated SSH configuration described below. Keep credentials out of commands and logs.

```sh
python3 tools/bench/video-pairs.py --source synthetic
python3 tools/bench/video-pairs.py --source n2t --host game-a \
  --config /private/bench/ssh.conf --remote /absolute/path/to/build
```

Either source works with either transport. Each pair gets one smoke trial by default, without fallback or device skips. Add `--stability-check` for the driver's ten fresh trials per pair. Completion alone says nothing about stability. The helper prints a private temporary directory with each pair's stdout (`.json`) and stderr (`.log`). Check `codec_errors` for the failing endpoint, then its FFmpeg diagnostics in the log. Startup errors can leave empty JSON. For gated runs inspect `trials` and `stability.failures`. The helper finishes the matrix and exits nonzero if any pair fails.

Codec names do not identify physical GPUs. On multi-GPU systems the default VA-API device, CUDA device 0, NVENC and SDL may use different adapters. Verify device mapping independently on each endpoint before attributing results to a card.

VA-API needs a usable default render device and driver with H.264 support for the selected direction. NVIDIA paths need compatible drivers and NVENC or NVDEC support. CUDA decode uses device 0. Each endpoint needs the corresponding FFmpeg support. VA-API encoding converts BGRA to NV12 and uploads to a VA-API surface. Both hardware decoders require the requested surface type and download NV12 for SDL. Transfer and rendering costs count toward the measurement. Hardware decode also permits GPU rendering.

The video driver defaults to SDL’s software renderer for software decode, including auto fallback. It sets `SDL_FRAMEBUFFER_ACCELERATION=0` for that renderer unless overridden, avoiding a second upload through software GL at presentation. Hardware decode still defaults to `opengles2`. Set `SDL_RENDER_DRIVER=opengles2` to reproduce the previous software decode path. Save stderr with the JSON to identify the actual renderer. Every frame still goes through full 1920×1080 SDL rendering, marker readback and presentation before credit returns.

On 22 December 2026, local synthetic auto/auto trials selected libx264 and software decode. One forced software GL run reached 11.2 fps with 333 ms median response. SDL software with framebuffer acceleration left on reached 12.8 fps and 225 ms. Three runs with acceleration disabled reached 19.8–32.8 fps with 88 ms pooled median and 60/60 matches. These short runs shared CPU resources and varied in load. Compare like renderer and framebuffer settings when evaluating codecs. The results measure offscreen response and cannot predict physical display latency or sustained 60 fps.

All pairs share the same H.264 8-bit 4:2:0 format at 1080p60 without B frames. NVENC and x264 target 12 Mbit/s. VA-API uses constant QP 32 and its bitrate varies with content. VA-API async depth stays at one to limit delay. The host allows three transmitted frames awaiting presentation credits. The encoder has a separate bounded queue for submitted frames awaiting packets. It must leave fewer than three pending after draining available packets. The decoder must likewise produce output before exhausting the three transmitted credits. Named codecs are strict. Missing devices, unsupported formats and excessive delays fail that choice. Omitting both flags still selects libx264 and software decode.

Use `python3 tools/bench/remote-game.py video --encoder auto --decoder auto` to opt in on both ends, or set either flag independently. For each requested run the host encodes a synthetic 1080p test access unit using the live FFmpeg settings. Encoder auto tries h264_nvenc, h264_vaapi, then libx264. Decoder auto tests that packet locally with cuda, vaapi, then software, including hardware surface download. Even with a fixed encoder, decoder auto needs the host packet. Probes run before starting either source. SSH uses the same host checks for probes and trials. Install matching binaries on both ends.

JSON records requested and effective codecs. Each entry under `probes` gives the role, codec, exit status (null if unavailable) and any failure category. Keep detailed stderr diagnostics private. A rejected codec probe costs no measurement. A runtime codec error on automatically selected hardware permits one fresh software retry per affected endpoint, keeping any unaffected selection. If both automatic hardware endpoints report codec errors together, one fresh attempt switches both to software. A simultaneous failure involving a fixed codec or a malformed trace stops retries. An attached `--source-socket` cannot be restarted. Timeouts, SSH errors, source errors, rendering errors and missed markers never trigger fallback. When a retry occurs, the result uses the repeated-run format even for one requested run. Each attempt retains its raw trace, exits and available summary in `trials`, grouped by `run`. A failed attempt still fails the batch and contributes any full measurement window to the pooled statistics. Inspect individual codec pairs before comparing results.

```sh
make build/game-video
python3 tools/bench/remote-game.py check
python3 tools/bench/test-game-video.py -v
python3 tools/bench/remote-game.py video --encoder h264_vaapi --decoder cuda
```

The tests check local and SSH command routing offline for all nine pairs and both sources. Before each local synthetic trial, the tests probe the encoder and feed its packet to the decoder probe. They skip a pair only when a hardware probe returns `CODEC_ERROR` (70). The software pair is required. All other probes and every trial that starts must succeed.

### Integrated 1080p60 local control

The command above defaults to a synthetic source. For ten fresh runs through the SDL game, Wayland bridge, n2t server and video adapter, use the Make target above to link the adapter. If a standalone binary already exists, force a rebuild with `make -W tools/bench/game-video.c build/game-video`.

```sh
out=$(mktemp -d /tmp/game-video-local.XXXXXX) || exit 1
echo "$out"
# Synthetic pipe control
python3 tools/bench/remote-game.py video --source synthetic --encoder libx264 --decoder software --repeat 10 \
  >"$out/synthetic.json" 2>"$out/synthetic.log"
# Integrated pipe control
python3 tools/bench/remote-game.py video --source n2t --encoder libx264 --decoder software --repeat 10 \
  >"$out/trials.json" 2>"$out/trials.log"
```

Use `--decoder vaapi` when a working render device is available. The JSON retains individual traces and pooled results. The local pipe avoids SSH, but the server still needs permission to bind a private Unix socket. On 21 December 2026 the sandbox exposed no `/dev/dri` and denied that bind with `EPERM`. Software decoding could not get past server startup. No inputs or frames were measured. A working local run shares host and viewer resources and excludes Wi-Fi and physical display latency.

### SSH video probe

For SSH, pass the host's absolute **build directory** and the dedicated SSH configuration described above. The driver starts the host automatically. Only the encoder selection travels to the host. Both machines need `game-video`. For `--source n2t`, build the host binary with the adapter and stage `n2t`, `n2t-server` and `n2t-wl` in the same remote build directory. Copy the matching `remote-game.py`, `remote-game.c` and `game-scene.h` there together. The driver compiles the scene on the host at launch, so it also needs Python 3, `cc`, `pkg-config` and SDL3 development files.

Run the integrated hardware check on B with NVENC on A and VA-API on B. Substitute the dedicated config and A’s absolute build path. For a local hardware control, use the same pair in the pipe commands above on a machine supporting both devices. Keep local results separate from SSH results.

```sh
out=$(mktemp -d /tmp/game-video-ssh.XXXXXX) || exit 1
echo "$out"
python3 tools/bench/remote-game.py video --source n2t --encoder h264_nvenc --decoder vaapi \
  --host game-a --config /private/bench/ssh.conf --remote /absolute/path/to/build \
  --repeat 10 --stability-check >"$out/trials.json" 2>"$out/trials.log"
```

`--stability-check` requires ten requested video trials with the same effective codec pair and no failed attempts. Every trial must complete with 20/20 matches, at least 57 distinct fps, response p50 below 50 ms and downstream below 25 Mbit/s. The check uses unrounded values for these thresholds. Missing metrics fail. Inspect response p95 and worst hold (`longest_hold_ms`) in each summary and the pooled summary. Neither has a numeric cutoff. A gate failure exits nonzero and records reasons in `stability.failures` with `stability.passed` false. The independent `complete` field still reports measurement completion. Omit the flag for ordinary measurements.

## Single-machine smoke evidence

21 December 2026, bd12b7e production binaries, Core i5-12450H, SDL 3.4.22 and OpenSSH 10.6p2. Two Unix/inetd pairs and two runs of separate host and viewer commands using a private pipe sshd on the **same machine**. The latter allowed the viewer's explicit remote command instead of forcing the bridge. All six used the same scene. During development the initial framebuffer setup failed and uncleared SDL event fields caused first-key rejection on both paths. The table starts after those fixes.

| Trial | Matched | Distinct fps | Gap p95 / max ms | Matched response p50 / p95 / p99 ms | Down / up Mbit/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Unix 1 | 20/20 | 14.4 | 101.2 / 110.9 | 173.7 / 214.8 / 228.8 | — |
| SSH 1 | 20/20 | 7.4 | 172.3 / 184.7 | 389.8 / 503.5 / 507.8 | 413.24 / 0.003 |
| Unix 2 | 20/20 | 14.0 | 100.8 / 106.4 | 175.1 / 208.6 / 215.0 | — |
| SSH 2 | 20/20 | 7.6 | 173.7 / 175.6 | 362.1 / 582.8 / 595.8 | 428.48 / 0.003 |
| Split 1, failed | 19/20 | 6.8 | 178.2 / 183.9 | 393.8 / 549.8 / 549.8 | 387.51 / 0.003 |
| Split 2 | 20/20 | 7.2 | 178.0 / 182.5 | 417.5 / 535.4 / 539.4 | 405.65 / 0.003 |

Split 1 skipped marker 5. Retain the failure even though the GUI exited normally. These short software runs share CPU and memory bandwidth and differ in replay representation between Unix and SSH. They cannot isolate SSH overhead, predict LAN performance, or measure physical input, scanout or panel delay. Before ranking changes, run the [paired comparison protocol](research.md#research-proposals-for-n2t-after-m7) on two hosts and verify physical response separately.

## Trace a missing marker

In three fresh same-machine split runs with a private pipe sshd and a traced copy of the scene, the viewer matched 20/20, 20/20 and 19/20 at 7.0, 10.2 and 6.8 distinct fps. In the third run the game polled key 6 at tick 197. `SDL_UpdateWindowSurface` succeeded for marker 6 at ticks 197 and 205 before the game polled key 7 at tick 207. The viewer jumped from tick 192 (5) to 207 (7). **The game received the key and updated the surface, but the viewer never sampled that response.** The trace cannot identify which downstream stage skipped it.

A separate 100 ms stress run matched 12/20 at 6.5 fps. Across all four runs the game polled all 20 keys in order, updated the surface for every marker and agreed with every sampled viewer tick. Both incomplete trials failed despite normal GUI exits. The original Split 1 had no game trace, so the cause of its missing marker 5 remains unknown.

For a one-host control, use fresh files in a private directory. For separate processes, add `--game-trace /private/bench/game.log` to **host** and keep the usual viewer command. Pair files from the same trial after stopping the host. Tracing is optional because line-buffered writes can change timing. The game records event, scheduled tick, marker and game SDL nanoseconds. Join by tick only. The SDL clocks have separate origins.

```sh
python3 tools/bench/remote-game.py loopback --game-trace game.log >viewer.json
```

Run the offline comparison even if the viewer exits 1. Supply one trial’s JSON.
A failed trial may omit its summary or have only partial byte snapshots.
An early video codec probe failure can also lack a raw trace. Comparison
keeps available diagnostics and returns 1 for an incomplete trial. A complete
trial needs a response summary and both byte snapshots. Comparison checks
the supplied measurements against raw events.

```sh
python3 tools/bench/remote-game.py compare --game-trace game.log --viewer-json viewer.json
```

The JSON lists each missed marker’s game poll tick, successful surface ticks and sampled viewer ticks. Empty viewer ticks mean the probe never sampled the marker. A sampled miss arrived after the viewer deadline. Every surface must carry the latest key polled by the game, starting at zero before the first poll. The comparison checks both key sequences against 1–20, surface coverage for every marker and every viewer tick against the game surface at that tick. It exits 1 for a failed viewer trial or failed checks, and 2 for unreadable or malformed inputs. A consistent trace cannot turn a failed trial into a pass.

### Matched cadence

Run the same `compare` command above, adding both endpoint logs for production.
`cadence.full` uses the first and last viewer ticks in the trace.
`cadence.window` first selects viewer samples in the half-open interval
between the two `raw.bytes` timestamps. Both include every successful
surface from the first through last selected tick. Exact tick joins must
agree on marker, including zero. A missing or mismatched surface makes
`cadence` null. Duplicate or decreasing ticks and backwards frame or
game timestamps are malformed. Fewer than two samples give a null range.
Without byte snapshots only the full range is available.

* `source_skips` counts scheduled ticks without a logged surface.
  `downstream_omissions` counts logged surfaces absent at the viewer.
  This assumes a complete game trace. Omissions cannot identify the
  responsible stage or distinguish coalescing from loss.
* Each stream reports `count`, elapsed `span_ns` on its own clock and
  `fps` as (count − 1) divided by elapsed seconds. `gap_ms` uses nearest
  ranks between consecutive samples. `longest_hold_ms` is the maximum
  gap. Both omit partial edge holds, unlike the viewer summary. Equal
  timestamps retain zero gaps and a zero span gives null fps. Nanosecond
  units preserve recorded precision without implying clock accuracy.
* `relative_age_ms` subtracts the smallest viewer minus surface timestamp
  difference in that range from each joined difference. This cancels a
  constant clock offset and removes the fastest sample's unknown latency.
  Drift and timestamp resolution still affect the result. It measures
  variation through viewer sampling, before physical display.

Five archived RGB production loopbacks under `build/hw-check/live-*`
used NVIDIA RGBA input. Replay each directory's `game.log`, `viewer.json`,
`server.log` and `gui.log`. Input window gap columns show p95 / p99 /
longest hold in ms. Counts and fps list source / viewer.

| Run suffix | Counts | Skips / omissions | fps | Source gaps | Viewer gaps | Relative age p95 / p99 ms |
|---|---:|---:|---:|---:|---:|---:|
| 3zw1ys20 | 292 / 266 | 9 / 26 | 58.38 / 53.11 | 21.49 / 24.87 / 25.69 | 26.53 / 36.25 / 41.93 | 23.36 / 32.28 |
| 2_21f5h3 | 277 / 257 | 24 / 20 | 55.38 / 51.31 | 24.82 / 27.41 / 27.96 | 26.94 / 35.27 / 38.08 | 24.37 / 32.13 |
| q8cva6ka | 298 / 280 | 3 / 18 | 59.54 / 55.89 | 20.73 / 23.51 / 25.13 | 25.47 / 39.57 / 42.80 | 25.54 / 33.41 |
| 68_jbj0u | 290 / 260 | 11 / 30 | 58.02 / 51.98 | 21.37 / 22.98 / 25.01 | 27.15 / 37.53 / 43.63 | 27.27 / 34.52 |
| 6xjofhah | 297 / 259 | 3 / 38 | 59.55 / 51.87 | 20.33 / 22.61 / 24.05 | 26.59 / 34.52 / 45.34 | 31.30 / 36.04 |

The windows cover 1,504 scheduled ticks, 50 source skips, 1,454 surfaces,
132 omissions and 1,322 samples. Full ranges include startup and cover
1,991 ticks, 141 skips, 1,850 surfaces, 347 omissions and 1,503 samples.
Full viewer holds reached 350.79–428.81 ms across runs. Even in the
windows both streams exceeded the 16.67 ms budget at p95. These short
runs include backpressure and cannot establish standalone rendering
speed or sustained 60 fps.

To repeat the stress variant, copy `remote-game.py`, `remote-game.c` and `game-scene.h` into a private directory. In the copy of `inject`, replace `INPUT_INTERVAL` in the due increment with `100000000` to retain one second of drain. Run the copied driver with the same build. The input window becomes two seconds. Check injection lag separately against 100 ms because the driver still uses 250 ms.

### Headless source control

On main at `38b9e82`, the unchanged production game ran its 1920×1080
pan and tick stamp at the usual 60 Hz target without injected keys.
Bash commands from the repository root (expect timeout status 124)

```bash
mkdir -p build
d=$(mktemp -d build/source-only.XXXXXX)
cc -O2 -DPRODUCTION tools/bench/remote-game.c $(pkg-config --cflags --libs sdl3) -o "$d/game"
readelf -d "$d/game" | grep NEEDED
time env -i SDL_VIDEO_DRIVER=dummy SDL_FRAMEBUFFER_ACCELERATION=0 \
  N2T_BENCH_GAME_TRACE="$d/game.trace" timeout 65s "$d/game"
python3 - "$d/game.trace" <<'PY'
import sys
from math import ceil
S = 10**9
rows = [(int(i), int(t)) for e,i,m,t,*stages in map(str.split, open(sys.argv[1])) if e == "surface"]
assert all(a[1] < b[1] for a,b in zip(rows, rows[1:]))
start = rows[0][1] + 3*S
assert rows[-1][1] >= start + 60*S
ids, times = zip(*[(i,t-start) for i,t in rows if start <= t < start + 60*S])
assert all(a < b for a,b in zip(ids, ids[1:]))
g = sorted((b-a)/1e6 for a,b in zip(times, times[1:]))
print(len(ids), len(g)*S/(times[-1]-times[0]), ids[-1]-ids[0]+1-len(ids))
print([g[ceil(p*len(g)/100)-1] for p in (95,99,100)])
print(min((sum(t//S == s for t in times), s) for s in range(60)))
PY
```

On an i5-12450H with SDL 3.4.22, the 60 seconds starting three seconds
after the first successful surface contained **3,600 distinct ticks
(181–3780), 60.00 ticks/s and zero skips**. Nearest-rank surface gaps
were 17.77 ms p95, 18.80 ms p99 and 22.89 ms maximum. The worst aligned
one-second bin had 59 updates (first at offset 27 s). Jitter moved
updates across bin boundaries. Whole-run CPU including startup and
timeout was 15.310 s user plus 0.278 s system over 65.017 s wall,
or 24.0% of one logical CPU.

Only SDL3 and libc were direct dependencies. A separate launch with
the same settings showed no codec or SSH libraries in the process maps
and no children at one second. The dummy software surface has no
compositor, viewer, codec or SSH path. Replaying the five production
windows above gave 55.38–59.55 source ticks/s, 20.33–24.82 ms source
p95 and 51.31–55.89 viewer ticks/s. The pan kept pace here despite
occasional gaps over budget. Different durations, input, host load
and downstream backpressure prevent attributing the difference to
any one stage. Neither run measures physical display timing.

## Local production video benchmark

On Linux with the GUI build dependencies, libavcodec with libx264,
libavutil and libswscale, run `make bench-gui-video`. This opt-in test
connects a producer and the production server and GUI through socketpairs.
It uses the software-only helper and SDL software renderer. A separate
producer thread submits 180 full 1920 × 1080 game pans at a target of
60 Hz. The GUI runs with its usual idle sleeps. The separate
`test-gui-video` test holds an ACK to force coalescing.

The software benchmark passes the helper’s borrowed RGBA buffer directly to
`SDL_UpdateTexture`, avoiding one 8,294,400-byte staging copy per 1080p
frame. SDL still uploads the pixels. True zero-copy is deferred because
sharing decoder surfaces across processes requires compatible renderer
imports and synchronization before the decoder can reuse each surface.
The next exact repair rebuilds the CPU raster for partial updates.

On renderers advertising the matching native format, the production GUI can
upload packed NV12 or IYUV (3,110,400 bytes at 1080p) from private shared
memory and skip swscale for BT.601 limited video. Hardware decode still
requires a download. The helper profile measures the RGBA baseline.
After `make test-gui-video`, run `build/video-test/test_gui video-yuv opengl`
or substitute `opengles2` to check the offscreen upload and repair path.
The printed mask uses bit 0 for NV12 and bit 1 for IYUV. Offscreen GL can
run on a software driver.

Both rates start when the benchmark launches the producer. Source fps
ends at the last source flush. Video fps counts H.264 presentations
through the first successful presentation of frame 180. Latency measures
each presented video frame from the start of its pan through the GUI
callback return. The report gives mean, nearest-rank p50 and p95, and
maximum latency in milliseconds.

IDR and P count access units. Gaps count P frames spanning skipped source
sequences. The report also counts exact commits (including startup and
repair) and failed GUI video commits. H.264 bytes count packet data alone.
Viewer bytes include protocol headers and initial exact replay through
frame 180. If frame 180 arrives as video, repair time and additional
viewer bytes cover the wait for its exact replay. Both are zero when it
arrives exact. The benchmark requires IDR and P frames and compares every
final RGBA row with the source.

### Automatic helper and software control

Run these commands from the same Linux checkout with the same build flags.

```sh
make bench-gui-video
for run in 1 2 3; do
    make -s bench-gui-video-auto || exit 1
done
make test-video test-gui-video
```

The first command forces software codecs. The automatic target copies the
production `build/n2t-video` and test executable into a fresh private
directory for each run. Both use the SDL software renderer. Each presented
H.264 frame must display the source sequence in eight black and white blocks.
Each `seq` line reports the encoder and decoder from the completed helper
jobs. The default order is NVIDIA, VAAPI, software, independently at
each end. Encoder fallback from `auto` describes initial selection.
`decoder_change` shows a change from the previous presentation. Count only the actual
backend fields as evidence of acceleration. The final exact replay must
match all pixels, including the marker. With the codec development packages
installed, Linux `make test` runs both video tests with isolated helpers.

### Matched local lossless and automatic runs

`PAIR` places the lossless run first or last. Leave it unset for the
original automatic benchmark. Run each pair sequentially.

```sh
for order in first last first; do
    make -s bench-gui-video-auto PAIR="$order" || exit 1
done
```

Both processes use the same 180-frame pan and target cadence. Only the
automatic executable has the production helper beside it. The test checks
the actual viewer handshake for remote raster replay and the expected
presence or absence of H.264. Each process has a 45-second watchdog.

The GUI submits 20 distinct SDL text events at least 100 ms apart after
focus reaches the producer. On each pan the producer draws the latest ID
received from the server in five additional black or white blocks. The
test reads the rendered blocks, rejects ambiguous values and checks the
ID against the producer's record for that sequence. Input latency runs
from GUI event submission to the first callback return displaying that
ID. Only responses within one second enter the nearest-rank percentiles.
Late, skipped and unseen IDs appear individually as `missed_id`.

Use the `paired` lines for comparison. FPS counts distinct verified
presentations including exact startup frames. Holds are the intervals
between those presentations. Replaying the same sequence for repair adds
no presentation or hold. Mbps divides all viewer bytes including repair
by elapsed seconds from producer launch to first presentation of frame
180, in decimal megabits. Repair time is reported separately.

Local socketpair results in execution order follow. Times are milliseconds.
All six runs received 20 IDs and passed the final full RGBA comparison.
Automatic encoding and decoding used software throughout. Source throughput
varied under load, so these results describe this host and renderer.

| Pair | Mode | Source fps | Shown | FPS | Mbps | Hold p50 / p95 / max | Timely / missed | Input p50 / p95 | Missed IDs | Repair ms / bytes |
|---|---|---:|---:|---:|---:|---|---|---|---|---|
| 1 | lossless | 42.71 | 27 | 5.91 | 330.61 | 170.54 / 220.74 / 240.99 | 14 / 6 | 300.00 / 357.72 | 3, 6, 8, 10, 12, 15 | 0.00 / 0 |
| 1 | auto | 47.74 | 40 | 10.29 | 30.97 | 86.16 / 113.61 / 426.08 | 16 / 4 | 184.95 / 545.86 | 1, 3, 4, 5 | 397.83 / 7000033 |
| 2 | auto | 44.49 | 41 | 9.85 | 28.74 | 88.09 / 107.32 / 484.07 | 14 / 6 | 173.99 / 542.43 | 1, 3, 4, 5, 7, 11 | 420.74 / 7000033 |
| 2 | lossless | 42.35 | 28 | 6.11 | 341.94 | 168.18 / 212.90 / 220.04 | 12 / 8 | 296.02 / 389.14 | 1, 5, 7, 9, 11, 13, 15, 18 | 0.00 / 0 |
| 3 | lossless | 45.25 | 27 | 6.33 | 353.98 | 150.94 / 221.09 / 244.20 | 14 / 6 | 283.27 / 402.69 | 1, 8, 11, 13, 15, 17 | 0.00 / 0 |
| 3 | auto | 48.69 | 39 | 10.16 | 31.18 | 85.23 / 115.25 / 458.72 | 16 / 4 | 180.73 / 504.20 | 1, 3, 4, 5 | 382.02 / 7000033 |

### Production GUI at the remote-game input cadence

Run the opt-in local pairs in alternating order. Each invocation runs both
arms and exits unsuccessfully if either fails. The earlier 100 ms stress
target remains available.

```sh
status=0
for order in first last first; do
    make -s bench-gui-video-matched PAIR="$order" || status=1
done
test "$status" = 0
```

The same capability checks, software renderer and exact replay comparison
apply. Both arms draw 480 frames at a target of 60 Hz with nine sequence
bits and five input bits. The first verified presentation starts a one-second
warmup. The GUI submits 20 text events on the first iteration at or after
each absolute 250 ms deadline in the next five seconds. The source must
continue through a one-second drain after that window and at least one
second after the final submission. Rates and holds cover the full run
through frame 480, including startup. Input latency starts at submission.

Every ID must reach the source and appear in a distinct verified presentation
within one second of submission. The source records even IDs superseded
before drawing. Missing receipts print `missing_source_id` and late or absent
responses print `missed_id`. Percentiles include only timely responses.
Cold delay runs from producer launch to the first verified presentation
of either kind. First video measures the first displayed H.264 frame from
its own pan start. All times below are milliseconds.

On 22 December 2026 all six local socketpair runs passed the capability
and full RGBA checks. All 328 video presentations used software at both
ends. Auto had zero failed commits and each exact repair added 6,991,248
bytes. Lossless needed no repair.

| Pair | Mode | Cold | First video | Source fps | Shown / fps | Mbps | Hold p50 / p95 / max | Received / timely | Input p50 / p95 | Repair |
|---|---|---:|---:|---:|---:|---:|---|---|---|---:|
| 1 | lossless | 347.24 | — | 51.37 | 65 / 6.82 | 381.37 | 146.34 / 213.92 / 254.46 | 20 / 20 | 246.81 / 377.66 | 0 |
| 1 | auto | 240.76 | 392.23 | 48.69 | 113 / 11.27 | 13.41 | 86.72 / 107.07 / 229.98 | 20 / 20 | 146.95 / 225.12 | 354.71 |
| 2 | auto | 339.69 | 522.95 | 50.91 | 108 / 11.26 | 13.77 | 86.51 / 103.12 / 303.11 | 20 / 20 | 165.86 / 216.00 | 365.36 |
| 2 | lossless | 266.97 | — | 48.31 | 64 / 6.26 | 350.12 | 169.62 / 224.52 / 227.89 | 20 / 20 | 347.54 / 476.92 | 0 |
| 3 | lossless | 228.80 | — | 42.88 | 70 / 6.10 | 340.98 | 170.54 / 229.19 / 245.39 | 20 / 20 | 344.76 / 473.19 | 0 |
| 3 | auto | 302.37 | 348.00 | 49.41 | 110 / 11.15 | 13.39 | 87.51 / 103.08 / 218.04 | 20 / 20 | 158.41 / 206.31 | 365.69 |

Auto reduced input p95 by 152.54, 260.92 and 266.88 ms in pairs 1–3.
It reached the first presentation sooner only in pair 1. Pair 2 also had
a longer maximum hold on auto. These comparisons include local CPU
contention and exclude physical display delay.

### Encoding while waiting for a video ACK

On 22 December 2026 we tested two changes to pre-alpha main. Only nightly
builds need to interoperate. Neither experiment changed the wire format.
Both started at most one new encode on broad motion while a predicted
frame awaited ACK. Sending still required the reference ACK and writer
authorization. The second version allowed one such opportunity after input.

We ran `build/video-test/test_gui matched-auto` with the software-only
sibling helper for both builds, using the 480-frame schedule above.
Each comparison used three pairs. Baseline ran first, second, first
against continuous overlap and second, first, second against input-triggered
overlap. Values are medians of three runs. Age measures each displayed
video frame from source pan start to verified presentation. Viewer totals
include the 6,221,164-byte final exact repair. Every run passed the pixel check.

| Version | Input p95 ms | Age p95 ms | Video fps | H.264 bytes | Viewer bytes before repair | Viewer total bytes | Missed IDs |
|---|---:|---:|---:|---:|---:|---:|---:|
| Baseline 1 | 214.57 | 145.63 | 11.62 | 2,817,636 | 9,045,880 | 15,267,044 | 0/60 |
| Continuous overlap | 184.74 | 143.12 | 14.61 | 3,734,046 | 9,964,330 | 16,185,494 | 0/60 |
| Baseline 2 | 201.45 | 149.63 | 11.64 | 2,958,555 | 9,186,859 | 15,408,023 | 0/60 |
| After input | 201.57 | 146.78 | 12.03 | 3,013,364 | 9,241,848 | 15,463,012 | 0/60 |

We reverted both experiments. Continuous overlap cut input p95 by 29.83 ms
but increased H.264 payload by 32.5% and pre-repair viewer traffic by 10.2%.
Input-triggered overlap improved input p95 in only one pair. These short
local runs share CPU resources and exclude network and display delay.

### ACK-timed overlap experiment

On Linux, `N2T_VIDEO_OVERLAP=0` (default) disables H.264 writer overlap.
The baseline below uses `N2T_VIDEO_OVERLAP=1`. The server replaced the fixed 500 ms cooldown with a per-view
wait of half the last predicted frame’s send-to-ACK time. An IDR ACK
resets the wait to zero so decoder startup does not set the pace.

For split production runs set `N2T_VIDEO_OVERLAP` (0, 1, adaptive, early or timed) and
`N2T_VIDEO_STAGES` (0 or 1) on both drivers. Set `N2T_NVENC_RGB` (0 or 1)
on the host only. All three default to 0. For loopback, prefix the production
command above with the same assignments. For split trials use the
[production prerequisites](#two-host-production-h264-measurement) and
the dedicated SSH configuration above. Keep the revision, scene, drivers
and decoder preference fixed. Use these settings for separate runs.

| Trial | Overlap on both | RGB on A | GOP on both |
|---|---|---|---|
| Half-ACK | 1 | 0 | 60 |
| Adaptive | adaptive | 0 | 60 |
| Adaptive RGB | adaptive | 1 | 60 |
| Longer chains | adaptive | 0 | on-demand |

Compare the last row with Adaptive. For an RGB GOP pair use RGB 1 on A
in both runs. The on-demand helper can exceed the protocol limit of 59
P frames. Use only on isolated, consenting test endpoints. Never install,
package or mix it with normal peers.

**Both endpoints** — from the repository root in a fresh shell per trial,
set the row values below. Use a short private executable TMPDIR. Stop on
any build error. A new directory forces recompilation even when Make
cannot detect a flag change. Keep the printed results path private.

```sh
umask 077
run=$(mktemp -d) || exit 1
echo "$run"
gop=60
export N2T_VIDEO_OVERLAP=adaptive N2T_VIDEO_STAGES=1
case "$gop" in
  60) flags= ;;
  on-demand) flags=-DN2T_BENCH_ON_DEMAND ;;
  *) exit 1 ;;
esac
make BUILD_DIR="$run" VIDEO_FLAGS="$flags" "$run/n2t-video" || exit 1
printf '%s\n' "$gop" >"$run/gop.txt"
```

**A** — set the row's RGB value. Copy binaries so the server resolves
the private sibling helper. Give B only the directory printed by the
driver, which differs from `$run`.

```sh
export N2T_NVENC_RGB=0
make -j2 build/n2t build/n2t-server build/n2t-wl || exit 1
cp build/n2t build/n2t-server build/n2t-wl "$run/" || exit 1
python3 tools/bench/remote-game.py host --production --build "$run" \
  --game-trace "$run/game.log" 2>"$run/server.log"
```

**B** — prepare the GUI before A starts the host timer (180 s by default, 235 s for the minute run).
Replace the config path and remote directory. Use one fresh writer.

```sh
make -j2 build/n2t-gui || exit 1
cp build/n2t-gui "$run/" || exit 1
export N2T_VIDEO_DECODER=nvidia
python3 tools/bench/remote-game.py viewer --production --build "$run" \
  --host game-a --config /private/bench/ssh.conf --remote /tmp/tmp01234567 \
  >"$run/viewer.json" 2>"$run/gui.log"
```

After B finishes, stop A with Ctrl-C. Check both `gop.txt` values and
privately copy only A's game.log and server.log into B's run directory.
Keep logs private and redact machine names, accounts and paths before
sharing results. On **B**, compare even after failure for diagnostics.

```sh
grep '^n2t-arm ' "$run/server.log" "$run/gui.log"
python3 tools/bench/remote-game.py compare --game-trace "$run/game.log" \
  --viewer-json "$run/viewer.json" --server-log "$run/server.log" \
  --gui-log "$run/gui.log" >"$run/comparison.json"
```

Require successful viewer and compare exits, matching overlap and stages
and the requested `nvenc_rgb` in server.log. In each run directory, compare `viewer.json` summary fields
`fps`, `gap_ms`, `longest_hold_ms`, `response_ms`, `matched`, `missed`,
`down_mbps` and `up_mbps`. Check `comparison.json` for errors, video pairs,
verified presentations, failures and exact repairs. With stages enabled,
`video.encoder_paths` counts server `n2t-encoder` records by backend and
input format. Only `nvidia/rgba` or `nvidia/bgra` confirms RGB. With RGB
requested, `nvidia/yuv420p`, `vaapi/nv12` and `software/yuv420p` indicate
fallback. Keep mixed paths separate. An empty map means the format is
unknown. Use `video.pairs` for the verified backend combination.

In comparison.json check `video.verified = video.IDR + video.P > 0`,
zero failures, at least one repair and empty `awaiting_repair`. Require
only the NVIDIA encoder and requested decoder in `video.pairs` and empty
`encoder_fallback` and `decoder_fallback` for the hardware comparison.
Use `video.longest_p_chain`, not total P frames or the build setting.
IDRs and exact repairs reset each stream's chain. Control must stay at
59 or below. Only a chain of at least 60 verifies the longer interval.
Short runs, frequent repairs or hardware limits can leave it unverified.
A long chain proves only the observed interval. Discard experimental
binaries after testing. The offline software test uses FFmpeg's ffprobe.

Offline checks include the following commands.

```sh
python3 tools/bench/remote-game.py check
make test-gui-video test-video test-game-production test-video-gop
N2T_VIDEO_OVERLAP=1 make test-game-production
```

Production `compare` adds `stages` to comparison.json. Each `n2t-stage`
line records event, stream, sequence and local monotonic nanoseconds.
For each adjacent pair, the report gives count, median and nearest-rank
p95 in milliseconds. Missing counts cover keys seen on that endpoint
with absent, repeated or reversed boundaries. Entirely unlogged keys are
invisible. Use one fresh writer per log and retain the video verification
and repair checks.

When complete pairs exist, `stages.ack_residual` reports P and nonstartup
IDR frames separately across the full trace. Skip the first verified
presentation per stream even if its timestamps are missing. Join each
remaining presentation by **(stream, sequence)** and compute
`(server acked − queued) − (viewer ack − decode)` before taking the
median and nearest-rank p95 in ms. Omit pairs with missing or repeated
boundaries or reversed local intervals. Empty groups are absent.
`count` includes signed samples below zero, also counted in `negative`.

Constant clock offsets cancel. Queueing, transport in both directions,
endpoint scheduling, logging and clock rate differences can affect the
residual. Work can start before the queue timestamp or the ACK can
travel before the viewer stamps submission, so negative values are
possible. The residual cannot isolate network RTT. The calculation
reads existing logs and sends no probes.

Across the five short RGB runs listed under cadence, per-run P medians
were 4.483–5.228 ms and later IDR medians were 11.353–14.991 ms
(only 4–5 later IDRs per run). Across the four minute runs above,
the corresponding ranges were 4.342–5.750 and 11.453–13.144 ms.
No complete pair was negative. The runs differ in source cadence and
may have different network conditions. Concurrent streams can compete
for bandwidth and scheduling time even when their frame keys are
distinct. These ranges cannot establish a causal effect of frame type
or overlap mode.

With `N2T_VIDEO_STAGES=1`, the Wayland bridge also emits separate
`n2t-wl-input` lines on stderr. Compare `dispatch_ns` (first input event
queued in a batch) with `flush_ns` (return from the flush attempt).
`before_render=1` marks a flush ahead of composition or tile work.
A second interval runs from the first visible damage commit that consumes
pending input (`damage_ns`) to render start (`render_ns`). These local
monotonic timestamps measure scheduling, without identifying which input
caused a frame or when the client read it. The comparison ignores them.

Server encode ends when the server collects the packet. With overlap,
this can include waiting for the previous ACK. Queue time ends after the
frame and commit are enqueued. Queued to ACK includes transport and viewer
work. While idle with a pending decode, the Linux viewer polls the decoder
for up to 1 ms. SDL events cannot wake that poll, and the next GUI iteration
collects the result. Viewer decode ends on collection, followed by any commit wait,
target checks and texture upload, presentation return and ACK submission.
These are application boundaries, including scheduling and logging costs.
They do not measure scanout. Never subtract clocks across hosts or sum
overlapping intervals.

While a predicted frame awaits presentation ACK, the first eligible broad
raster update after the wait can start one prediction if output is drained.
No timer wakes the server to start work. Later updates coalesce. The server
leaves the result in the helper without polling it until the reference ACK
arrives. The original ACK deadline, writer and reference checks, and exact
repair paths still apply. The wire protocol and nonvideo paths are unchanged.

On 22 December 2026 we ran two local `matched-auto` pairs in opposite
orders with the software helper and the 480-frame schedule above. All four
runs delivered 20/20 inputs and passed the final 6,221,164-byte exact repair.

| Run | Source fps | Input p95 ms | Age p95 ms | Video fps | H.264 bytes | Viewer bytes before repair |
|---|---:|---:|---:|---:|---:|---:|
| 1 off | 48.07 | 174.79 | 150.55 | 11.49 | 2,710,054 | 8,938,178 |
| 1 on | 48.62 | 217.24 | 145.95 | 12.34 | 3,195,669 | 9,424,213 |
| 2 on | 47.82 | 204.82 | 148.60 | 12.50 | 3,321,087 | 9,549,871 |
| 2 off | 48.57 | 208.01 | 146.26 | 11.43 | 2,958,067 | 9,186,071 |

Overlap gained 0.85 and 1.07 video fps, sent three IDRs instead of two
in each pair and increased H.264 bytes by 17.9% and 12.3%. Input p95
rose 42.45 ms in the first pair and fell 3.19 ms in the second. Neither
input nor frame age showed a consistent p95 gain. Overlap remains off by
default. These short runs exclude SSH latency, hardware codecs and physical
display timing.

Both NVIDIA-to-NVIDIA runs matched 20/20 inputs and verified every video
frame with one exact repair each. The five-second viewer windows showed the
following results.

| Run | Overlap | Distinct fps | Down/up Mbit/s | Input p50/p95 ms | Frame gap p95 ms |
|---|---|---:|---:|---:|---:|
| `live-yj2bwdej` | Off | 27.6 | 4.897/0.007 | 96.481/276.760 | 138.323 |
| `live-g0xsuz19` | On | 37.4 | 7.254/0.008 | 80.285/101.818 | 35.711 |

Across the full logs, queued-to-ACK times exceeded 100 ms on 11/150
baseline frames and 1/212 with overlap. None fell within server frame IDs
180–370. Within that range, consecutive encode starts were 28.84/40.09 ms
apart off and 25.98/33.20 ms on (median/p95). The next encode began before
the previous ACK in 0/109 intervals off and 62/126 on, with a median head
start of 4.41 ms among those 62. This single pair cannot isolate the effect
of overlap on latency.

### Feedback-driven overlap

In `live-g0xsuz19` frames 180–370, the median queued-to-ACK interval
was 13.39 ms (127 frames). The median encode-to-encoded interval was
14.25 ms for the 64 frames that started after the preceding ACK, including
the first frame in range. A half-ACK wait can leave much of that work
on the critical path. Following [Salsify](https://www.usenix.org/conference/nsdi18/presentation/fouladi),
use delivery feedback before admitting work. Here the decision changes
only when to start a prediction. The wire format and credit stay fixed.

Set `N2T_VIDEO_OVERLAP=adaptive` directly on the Linux server. On a
qualifying broad-motion commit, start at most one prediction after
`max(0, smoothed ACK − smoothed encode)` ms from queueing. Both per-view
estimates use 25% new sample weight, rounded to milliseconds with samples
clamped to 1–50 ms. Warm encode time includes submission through observed
completion. Exclude overlapping jobs because the helper result can wait
for credit. IDRs and teardown clear history.

Skip prediction when the current wait reaches twice the ACK estimate,
the last ACK is 100 ms old or the encode sample is 350 ms old. A measured
ACK delay of 100 ms or more clears both estimates. Existing writer,
reference, queue and credit checks still apply. Later commits coalesce
until ACK. No new timer or retry loop runs, and the original ACK deadline
still bounds the outstanding send.

One local software pair ran `build/video-test/test_gui matched-auto` with
`N2T_VIDEO_STAGES=1`, half first, then adaptive. Both passed exact repair,
had zero failed commits and returned all 20 responses on time.

| Overlap | Starts before prior ACK / intervals | Video fps | Input p95 ms | Age p95 ms | H.264 bytes |
|---|---:|---:|---:|---:|---:|
| Half | 76/120 | 12.39 | 196.00 | 148.94 | 3,260,003 |
| Adaptive | 101/139 | 13.89 | 190.01 | 140.30 | 3,501,811 |

Adaptive sent more payload. This single shared-CPU pair cannot establish
a latency improvement over a network.

#### Experimental 2 ms lead

`N2T_VIDEO_OVERLAP=early` uses the adaptive checks and feedback with
`max(0, smoothed ACK − smoothed encode − 2)` ms of delay. It only changes
when a qualifying commit can start work. There is no timer to wake it
at the threshold.

On 2026-12-22 we ran two consecutive pairs in opposite orders on dirty
main with `N2T_VIDEO_STAGES=1` and `build/video-test/test_gui matched-auto`
(1080p software encode and decode). Starts count encode timestamps before
the preceding frame’s server ACK. Viewer totals include exact repair.

| Start UTC | Mode | Starts / intervals | Video fps | Input p50 ms | Input p95 ms | H.264 bytes | Viewer total bytes |
|---|---|---:|---:|---:|---:|---:|---:|
| 14:24:09 | adaptive | 99/141 | 13.72 | 146.61 | 187.55 | 3450291 | 15901139 |
| 14:24:19 | early | 105/145 | 14.20 | 150.09 | 188.85 | 3639913 | 16091001 |
| 14:24:30 | early | 100/141 | 13.59 | 144.39 | 181.89 | 3611958 | 16062806 |
| 14:24:41 | adaptive | 97/143 | 13.64 | 150.66 | 182.65 | 3660534 | 16111502 |

All four runs returned 20/20 inputs on time with zero failed commits and
exact repair. Early increased the overlap fraction in both pairs. Input
latency and byte differences changed sign across pairs. Two shared-CPU
pairs with 20 inputs per run give little evidence about tail latency and
do not measure network, hardware codec or physical display delays.

#### Timed adaptive wake

On Linux, `N2T_VIDEO_OVERLAP=timed` uses the adaptive delay above. If an
otherwise eligible broad-motion commit arrives early, the server shortens
its existing poll timeout to the threshold. A newer qualifying commit
replaces the pending sequence. The server checks the writer, current
sequence, outstanding reference, credit, queue and sample freshness again
before submitting once. The ACK cancels the wake. Encoding leaves the
original ACK deadline and send window intact.

With `N2T_VIDEO_STAGES=1`, count lines beginning with `n2t-timed ` on
server stderr. Each records stream and sequence after a successful timed
submission. Ordinary commit-triggered starts only contribute to the
existing stage trace. The starts column counts all encodes before the
preceding ACK over consecutive video frame intervals.

We ran `build/video-test/test_gui matched-auto` at 1080p with software
encode and decode and stages enabled, repeating the four-run order once
because source cadence varied. Local logs are in `build/timed.cSaldV/`.

| Run | Timed starts | Starts / intervals | Source fps | Video fps | Input p50 ms | Input p95 ms | Age p95 ms | H.264 bytes | Viewer total bytes |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| adaptive1 | 0 | 99/139 | 50.51 | 14.63 | 139.11 | 208.62 | 145.29 | 3454398 | 15905126 |
| timed1 | 0 | 101/140 | 50.92 | 14.81 | 134.30 | 175.60 | 140.81 | 3426549 | 15877337 |
| timed2 | 0 | 107/142 | 54.52 | 16.18 | 136.57 | 167.66 | 133.36 | 3332485 | 15783393 |
| adaptive2 | 0 | 150/241 | 60.04 | 30.08 | 72.44 | 89.83 | 87.59 | 6013761 | 18470609 |
| adaptive3 | 0 | 108/150 | 48.98 | 15.24 | 156.37 | 189.07 | 140.83 | 3814438 | 16265826 |
| timed3 | 0 | 104/145 | 48.01 | 14.48 | 145.94 | 175.29 | 134.94 | 3705669 | 16156757 |
| timed4 | 0 | 106/145 | 47.27 | 14.25 | 138.71 | 183.75 | 140.88 | 3776143 | 16227231 |
| adaptive4 | 0 | 103/144 | 48.09 | 14.37 | 137.11 | 175.93 | 145.29 | 3626757 | 16077785 |

All eight runs returned 20/20 inputs on time, with exact repair and zero
failed commits. Neither timed pair recorded a timed start. Software
encoding often took longer than the ACK wait, leaving zero adaptive
delay. These runs give no evidence of a benefit from waking early.
The pressure test exercises a positive 12 ms delay with a controlled clock.
Keep timed opt-in pending measurements with longer ACK waits.

#### Controlled ACK check with the software encoder

On Linux we ran 10 alternating pairs with the timed changes in the
working tree on main (`38b9e82`). The ignored directory
`build/ackprobe.al2U/` holds the server diff, fixture, runner and raw
logs. To reproduce, copy `tests/test_server.c` under `build/`, link it
like `tests/bin/test_server` and place the software-only
`build/video-test/n2t-video` beside the executable. Run its `overlap`
scenario with `N2T_VIDEO_OVERLAP=timed N2T_VIDEO_STAGES=1`. Modify
`video_replay` to keep the 128×96 updates and exact peer, ACK frame 4
immediately, wait 35 ms before ACKing prediction 5 and commit 7 as soon
as prediction 6 arrives.

* Withhold ACK 6. Check `quiet(v)`, call `n2t_server_step(server, 55)`
  once, check again, sleep 12 ms and check again before releasing ACK 6.
  All 10 trials produced exactly one `n2t-timed 1 7` before release.
  Stage timestamps put submission 32.89–34.68 ms after queueing 6 and
  12.33–12.59 ms before ACK 6. The viewer stayed quiet and the server
  queued 7 only after ACK 6.
* For cancellation, release ACK 6 immediately after the first quiet
  check. All 10 controls started encoding 7 after ACK 6 with zero timed
  events. In both cases check for one nonempty H.264 frame 7 with base
  6 and its commit, ACK it, then check for silence after 60 ms.

All 20 runs passed. This checks submission order and wire references.
The server defers reading the helper result until ACK, so the trace
cannot establish when encoding finished. This manual timing check
measures neither decoded quality nor end-to-end latency.

### Software GOP 60 versus on-demand IDRs

On 2026-12-22 UTC we ran two opposite-order pairs on a shared i5-12450H
(dirty 327a60b, libavcodec 63.24.100). A used the normal GOP of 60.
B compiled the same production helper with `N2T_BENCH_ON_DEMAND`.
Both used adaptive overlap, software encode and decode throughout and
the same existing 1080p GUI binary (SHA-256 prefix `a8c8bbc9c0b19e49`).

| Run | Start UTC | Source / video / distinct fps | Input p50/p95 ms | Video gap p95/max ms | Distinct hold p95/max ms |
|---|---|---:|---:|---:|---:|
| A1 | 15:19:24.598 | 48.19 / 14.50 / 14.60 | 160.05 / 191.16 | 92.67 / 104.47 | 95.18 / 167.91 |
| B1 | 15:19:35.308 | 50.05 / 15.19 / 15.29 | 144.80 / 196.53 | 91.50 / 102.43 | 91.44 / 102.55 |
| B2 | 15:19:45.699 | 50.40 / 14.73 / 14.83 | 147.17 / 181.77 | 90.46 / 135.22 | 90.69 / 149.51 |
| A2 | 15:19:55.987 | 47.74 / 14.25 / 14.35 | 152.32 / 179.68 | 94.52 / 106.38 | 94.91 / 244.65 |

| Run | IDR / P | H.264 bytes / video frame | Viewer bytes / distinct frame | Exact repair ms |
|---|---:|---:|---:|---:|
| A1 | 3 / 142 | 24957 | 110068 | 505.98 |
| B1 | 1 / 147 | 22910 | 106321 | 406.41 |
| B2 | 1 / 141 | 24194 | 111094 | 435.66 |
| A2 | 3 / 142 | 23340 | 108461 | 425.02 |

Each run submitted 480 frames, matched 20/20 inputs within one second,
had zero failed commits and passed bytewise final repair (6221164 bytes).
The harness checked slice NAL types 5 and 1 against base sequences and
verified prediction references. Each B run thus sustained a single chain
beyond 59 P frames. Video gaps use consecutive `presented` stage timestamps
(nearest-rank p95). Harness holds include the initial exact presentation.
Divide `h264_bytes` by `markers` and `viewer_total` including repair by
`presentations`. Repair adds no distinct frame.

B had higher video fps and lower median input latency in both pairs,
with slightly higher input p95. Bytes per frame changed direction.
Source cadence also varied. Two local pairs with 20 inputs each cannot
establish a tail benefit or predict network loss recovery, hardware
codec performance or physical display timing.

From the repository root with the existing test binary, run in Bash
(local logs for this run are under `build/gop.7gEYcl/`).

```bash
set -e
d=$(mktemp -d build/gop.XXXXXX)
for m in A B; do
  mkdir "$d/$m"
  cp build/video-test/test_gui "$d/$m/"
  flag=
  if [ "$m" = B ]; then flag=-DN2T_BENCH_ON_DEMAND; fi
  cc -O2 -g -Ilibn2t -Iprotocol -DN2T_VIDEO_TEST_ENCODER=SOFTWARE \
    -DN2T_VIDEO_TEST_DECODER=SOFTWARE $flag video/main.c -o "$d/$m/n2t-video" \
    $(pkg-config --cflags --libs libavcodec libavutil libswscale)
done
for run in A1 B1 B2 A2; do
  date -u -Ins >>"$d/times"
  N2T_VIDEO_OVERLAP=adaptive N2T_VIDEO_STAGES=1 "${d}/${run:0:1}/test_gui" matched-auto \
    >"$d/$run.out" 2>"$d/$run.err"
  date -u -Ins >>"$d/times"
  tail -3 "$d/$run.out"
  awk '$1=="n2t-stage" && $2=="presented" {if (p) print $5-p; p=$5}' "$d/$run.err" |
    sort -n | awk '{g[NR]=$1} END {print g[int((95*NR+99)/100)]/1e6, g[NR]/1e6}'
done
```

### Local hardware interoperability

Run `make bench-video-pairs` on a Linux host with NVIDIA, VA-API and
libx264. It builds three private variants of the production helper, each
restricted to one backend. For each encoder it saves a fresh capture and
replays it through all three decoders. Unavailable backends fail the test.
Use the separate encode and decode commands below for machines with fewer
backends. These checks cover IPC and pixel motion. They exclude transport,
GUI scheduling, ACK delays and monitor refresh.

On 22 December 2026 the RTX 2050 (620.85.02), Intel iHD (26.3.5) and CPU
passed all nine local routes. Each cell covers 120 measured 1080p frames
plus one cold frame. The test verifies IDR cadence, opaque output and
sampled pixels closer to the current pan than the previous one.

| Encoder | NVIDIA decode | Intel decode | CPU decode | Mean packet bytes | Largest packet bytes |
|---|---|---|---|---:|---:|
| NVENC | pass | pass | pass | 23,748 | 282,545 |
| Intel VA-API | pass | pass | pass | 34,123 | 523,417 |
| libx264 | pass | pass | pass | 23,349 | 228,803 |

With Intel rate control at 12 Mbps, all three decoders failed the pan
position check. Using constant QP 32 on VA-API fixed this case. It projects
to 16.38 Mbps at 60 fps for this scene. More complex images can exceed
the packet limit and trigger exact replay. NVENC and libx264 retain a
12 Mbps target and a 3 Mbit buffer. The standalone adapter uses these
settings too. Historical measurements retain their original settings.

A separate local run of `python3 tools/bench/video-pairs.py` with the
synthetic source completed all nine standalone routes. Each matched 20/20
inputs. Across the nine smoke trials, the range was 20.4–36.0 distinct
fps with median input responses of 52.3–98.1 ms. These trials fall short
of the 57 fps and sub-50 ms targets.

Run `make bench-gui-video-pairs` for the same nine forced routes through
the production server and GUI over a socketpair. Each uses the matched
input schedule and exact repair checks. The test only builds strict helpers
in its temporary directory. Normal builds retain automatic selection.

In the first GUI matrix the Intel → NVIDIA and software → NVIDIA trials
each missed input 2 during decoder startup. After allowing an IDR ACK up
to one second during continuous motion, a full rerun verified the following
effective pairs. Each trial presented 20/20 inputs, two IDRs, zero failed
commits and an exact final repair. Totals include 777 video presentations.
The rates include startup and repair traffic. Shown fps counts all distinct
presentations through the last source update, excluding the final repair.

| Encoder | Decoder | Video frames | Shown fps | Mbps | Input p50 / p95 ms |
|---|---|---:|---:|---:|---:|
| NVIDIA | NVIDIA | 87 | 10.00 | 14.67 | 156.08 / 203.00 |
| NVIDIA | Intel | 85 | 10.00 | 14.99 | 180.86 / 239.86 |
| NVIDIA | CPU | 91 | 11.26 | 15.90 | 165.27 / 226.58 |
| Intel | NVIDIA | 85 | 9.96 | 17.09 | 176.99 / 226.21 |
| Intel | Intel | 84 | 9.99 | 17.31 | 167.30 / 209.65 |
| Intel | CPU | 68 | 8.31 | 17.52 | 195.16 / 274.52 |
| CPU | NVIDIA | 78 | 8.61 | 14.00 | 176.81 / 267.61 |
| CPU | Intel | 81 | 8.74 | 13.77 | 186.73 / 246.97 |
| CPU | CPU | 118 | 11.58 | 13.04 | 145.01 / 205.08 |

One run per route establishes local interoperability only. The same laptop
ran the publisher, server, codecs and SDL software renderer. CPU speed and
load varied. The fastest route on another host may differ.

### Automatic NVIDIA selection on the laptop

Three local `N2T_VIDEO_TRACE=1 make bench-gui-video-matched` pairs used
`PAIR=last`, `first`, then `last`. Before extending the cold encode
deadline, one isolated auto run reverted repeatedly to exact replay,
showed 19/20 inputs and used 236.53 Mbps. The trials below allowed up to one second for the first encode during
continuous motion. The subsequent mixed-vendor tests also extended the
IDR acknowledgment budget to one second for decoder startup. Idle motion
and predicted frames retain the 350 ms limit.

| Pair | Mode | Shown fps | Mbps | Timely | Input p50 / p95 ms | First video ms | Repair ms |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 | NVIDIA → NVIDIA | 10.33 | 14.72 | 20 | 156.45 / 206.63 | 775.39 | 358.16 |
| 1 | Lossless | 6.42 | 358.95 | 20 | 338.11 / 453.43 | — | — |
| 2 | Lossless | 5.98 | 334.30 | 20 | 352.66 / 464.93 | — | — |
| 2 | NVIDIA → NVIDIA | 10.14 | 14.27 | 20 | 175.92 / 218.90 | 739.14 | 380.63 |
| 3 | NVIDIA → NVIDIA | 10.21 | 14.54 | 20 | 162.44 / 215.85 | 814.23 | 428.54 |
| 3 | Lossless | 6.74 | 376.53 | 20 | 360.01 / 500.02 | — | — |

The three video runs presented 271 H.264 frames including six IDRs, with
zero failed commits. All six runs matched every final pixel. The GUI
rendered to an SDL software surface on the same laptop. This comparison
excludes Wi-Fi and optical display delay. It provides no evidence of
sustained 60 fps or of a speed advantage over the software codec.

### Separate production helper tests

Use `make bench-video-helper` for a local encode/decode pair. For independent
measurements, use a fresh capture path on Debian and replay the same file
on the laptop with the matching checkout and native build.

```sh
# Debian
make bench-video-helper VIDEO_ARGS='encode pan.bin'
# Laptop, after copying pan.bin
make bench-video-helper VIDEO_ARGS='decode pan.bin'
```

The capture contains one cold frame and 120 measured 1080p Annex B packets,
each prefixed by a four-byte network-order length. Use trusted captures.
Encoding refuses to overwrite an existing file. Replay checks packet bounds,
IDR cadence, opaque output and sampled RGB against the current and previous
pan. Each backend line applies until the next change for that direction.
Job counts exclude frame zero. Timings exclude file I/O, scene generation
and pixel checks. These rates measure helper IPC and codec work alone.

#### Per-frame encode and decode profiling

Run `make bench-video-profile VIDEO_ARGS='decode pan.bin'` for automatic
selection or omit `VIDEO_ARGS` for a local round trip. Compare with
`make bench-video-helper VIDEO_ARGS='decode pan.bin'` using the same file
and backend. The profile target builds separate siblings under
`build/video-profile`. Both sides need `-DN2T_VIDEO_PROFILE`.
`make bench-video-pairs` enables it for strict pairs, as does the local
hardware-check script for automatic and strict replay. Run
`make test-video-profile` for the software and mismatched-helper checks.

Use `make bench-video-profile VIDEO_ARGS='encode pan.bin'` for encode only.
The `encode ms` line measures caller roundtrip. Helper preparation includes
all time spent on failed attempts, plus setup, conversion and any upload for
the successful attempt. Submit/retrieve covers
send-frame through receive-packet. Validation checks size, borrowed buffers,
IDR cadence and the access unit. Helper other includes packet copy and cleanup.
These four wall spans sum to helper total. Caller remainder is roundtrip less
helper total. Helper CPU uses `CLOCK_PROCESS_CPUTIME_ID` across helper threads
and can exceed wall time. Input counts identify actual packed RGBA and planar jobs.

The reader checks the sequence and monotonic nanosecond timestamps on
every encode and decode including frame zero, then reports independent p50/p95
values over frames 1–120. Input copy is the compressed packet memcpy
inside the helper. Send/receive includes frame validation. GPU download
includes any synchronization during transfer and is zero for software.
Other GPU waits can occur in send/receive. RGBA conversion includes
scaler lookup. Native NV12 or IYUV replay reports YUV packing instead,
which copies the decoded planes into contiguous shared memory. Helper other includes packet allocation, access-unit
checks, session setup or flush and cleanup. These five intervals sum to
helper total per frame. Caller remainder is elapsed decode time less
helper total on that frame, including shared-memory input staging, IPC
and scheduling. It is not a pure IPC measurement. Do not add percentiles
or subtract aggregate p95s. Timer calls and system load can affect results.

#### Calibrate the viewer decoder

Run `make calibrate-video CAPTURE=pan.bin` on the viewer with a trusted
1080p capture, or omit `CAPTURE` to encode one temporary pan locally.
Run `tools/bench/debian-video.sh user@host` from the viewer to check Secure
Boot and NVIDIA status, probe NVENC and NVDEC, then encode on Debian and
calibrate locally. Set `N2T_NVENC_RGB=1` on this command to require packed
RGBA on Debian. The default is `0` for planar input. Other values fail before
SSH. A backend or input fallback fails the run after printing observed counts.
The SSH host key must already be trusted. The remote
host needs mokutil, nvidia-smi, FFmpeg and the helper build dependencies.
Both require Python 3, the profile build dependencies and SDL video.
Run in the viewer's display environment. For a single rendered replay use
`make bench-video-profile VIDEO_ARGS='render pan.bin'`. Plain `decode`
keeps the renderer-free RGBA baseline.

Compare the Debian NVENC presets with the same input on both runs. Use
`N2T_NVENC_RGB=1` in the loop for packed RGBA.

```sh
(
  for preset in p4 p1; do
    N2T_NVENC_RGB=0 N2T_BENCH_NVENC_PRESET="$preset" tools/bench/debian-video.sh user@host || exit "$?"
  done
)
```

Only `p4` (default) and `p1` are accepted before SSH. The choice applies
to the Debian probe and profile encoder. Production stays on P4.
`requested_nvenc_preset` records the request, without driver confirmation.
Check NVIDIA job and input counts, then compare encode p95 and packet
sizes alongside replay pan checks and sampled RGB PSNR on the same decoder
and renderer. Each preset produces its own capture. A pan pass can still
hide quality loss, and helper timing excludes live transport and display.

Rendered replay opens a hidden 1080p window and queries the GUI's SDL
texture formats (mask 1 for NV12, 2 for IYUV). The helper can return
either advertised layout for compatible limited-range BT.601 frames.
RGBA remains the fallback. Upload measures the streaming texture update.
Present measures clear, draw and the call to SDL_RenderPresent. Pipeline
times each frame from decode submission through that call's return.
A separate redraw and RGB readback check the pan outside these timers.
Readback can synchronize GPU work between frames. The serial IPC rate
still covers only the helper round trip.

One unhinted replay identifies the default. Three strict rounds rotate
NVIDIA, VAAPI and software over the same file. Each candidate must finish
all three replays on one backend from frame zero through all 120 timed
jobs. The renderer and advertised mask must match across runs. Each
decoder must keep a consistent output layout, which can differ between
decoders. Rank by median pipeline p95, breaking ties by median pipeline
p50. Prefer hardware within 10% of the fastest p95, keeping the automatic
hardware choice if it qualifies.
The `calibrated decoder=...` line reports strict medians in milliseconds.
No surviving candidate means failure without an export.

Copy the printed export into the viewer shell or prefix a single command
with `N2T_VIDEO_DECODER=software`, `vaapi` or `nvidia`. Only 1920×1080
decodes use the preference. The remaining decoders retain their default
order. Unset or invalid values use the default. Encoders and strict pairs
ignore the hint. The production benchmark passes it to the viewer only.
Calibration writes no preferences or cache and never races live frames.
These timings exclude transport, GUI overlays and physical display delay.
Repeat after changing hardware, drivers or workload. Run
`make test-video-calibration` for ranking, software fallback and offscreen
SDL checks using the software renderer and Mesa software OpenGL.

#### Debian capture and laptop replay

The latest supplied `output.txt` (22 December 2026, 05:13:56 driver
snapshot) recorded one NVIDIA capture and three laptop replays. Each
selection held from frame zero through 120 measured jobs. Automatic
selection used NVIDIA, so the script skipped duplicate strict NVIDIA.

| Stage | Serial IPC fps | p50 ms | p95 ms | Sampled RGB PSNR dB |
|---|---:|---:|---:|---:|
| Debian NVIDIA encode | 70.26 | 14.641 | 15.503 | — |
| Laptop automatic NVIDIA | 35.51 | 29.221 | 31.035 | 18.42 |
| Laptop strict VA-API | 40.45 | 33.789 | 35.680 | 18.42 |
| Laptop strict software | 39.29 | 26.981 | 31.815 | 18.41 |

All replays passed the pan check and exceeded 16.67 ms at p95.
Packet statistics matched the earlier run below. This log predates
stage profiling, so it cannot identify where the decoder spent its time.

##### Earlier NVIDIA run

The earlier 22 December 2026 log (`output.txt`) covers two separate
production helper runs built from current uncommitted sources. Debian
reported Secure Boot disabled and NVIDIA driver 550.163.01. Separate FFmpeg
NVENC and NVDEC probes each completed 120 frames at a 1080p60 input rate.
The helpers selected NVIDIA from frame zero through all 120 timed jobs
in each direction, with no VA-API or software fallback.

| Stage | Serial IPC fps | p50 ms | p95 ms | Mbps at measured rate |
|---|---:|---:|---:|---:|
| Debian encode | 72.59 | 14.316 | 15.737 | 13.711 |
| Laptop replay of the transferred capture | 34.34 | 29.259 | 29.842 | 6.487 |

Packets averaged 23,609.6 bytes (p50 22,519, p95 26,348, maximum 280,982),
equivalent to 11.333 Mbps at 60 fps. Replay passed the pan check with
18.42 dB sampled RGB PSNR. Encode p95 fit the 16.67 ms frame budget.
Decode alone exceeded it even at the median. The completed file crossed
SSH between runs. These results establish neither live 60 fps nor
end-to-end latency.

### Local verification without a GPU

Three fresh automatic runs with the production helper reported software
encoding and decoding on all 113 presentations. The host exposed neither
`/dev/dri` nor NVIDIA device nodes. Each run had zero failed commits and a
7,017,547-byte exact repair. All marker and final RGBA checks passed.

Each run sent one IDR and committed two exact images including repair.
Gaps count P frames that crossed skipped source sequences. The reference
remained the last acknowledged video frame.

| Run | Source fps | Verified markers | P frames | Gaps | Video fps | p95 ms | Repair ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 51.58 | 37 | 36 | 35 | 10.21 | 158.65 | 417.57 |
| 2 | 45.55 | 39 | 38 | 38 | 9.51 | 169.51 | 379.12 |
| 3 | 48.80 | 37 | 36 | 36 | 9.83 | 177.37 | 452.11 |

These local socketpair runs measure pan start to GUI callback return.
The earlier Wi-Fi probe timed input to marker readback over private SSH
framing. Neither measures physical display delay. The [Debian LAN run](#debian-nvidia-lan-run-live-rk7tqyt9)
and [follow-up SSH trials](remote-game-streaming.md#what-the-current-h264-experiments-test)
exercised negotiated video with the production GUI on two hosts.

Local capture and replay passed all 120 measured software jobs per
direction with sampled RGB PSNR of 17.94 dB. Sustained 60 distinct presentations per second and
recovery from a physical driver reset remain unverified.

## Local opaque replay comparison

A local fixed-frame check used the 1920×1080 RGBA32 scene from
`tools/bench/game-scene.h` with `game_pan` and `game_stamp`. The two
inputs used tick/input pairs 1/0 and 240/20. The check alternated
`RGB8_REPLAY` off and on with remote Zstd enabled, a 1 MiB replay
budget and the production server tile sender. It discarded one warmup
pair per image and measured 20 pairs. Each decoded RGBA image matched
the source byte for byte.

| Image | Ordinary tile bytes | RGB8 allowed | Median CPU time before → after |
| --- | ---: | ---: | ---: |
| Initial | 6,877,482 | 6,171,472 | 43.60 → 36.36 ms |
| Final repair input | 6,900,348 | 6,174,550 | 35.25 → 29.16 ms |

Bytes include tile headers and metadata. CPU time covers encoding,
frame parsing and pixel decoding including SDL RGB24 conversion.
This microbenchmark excludes transport framing, video, queueing and
presentation. It does not measure end-to-end latency or session totals.

## Local Wayland composition at 1920×1080

For one identity-mapped surface covering the damage, n2t-wl can replace
the damaged canvas pixels with Pixman SRC. Overlapping children still
require ordered blending. The existing RGBA direct SHM path stays separate.

| Source | Clear then OVER | SRC | CPU time saved |
| --- | ---: | ---: | ---: |
| XRGB8888 | 2.689 ms | 2.084 ms | 23% |
| Premultiplied ARGB8888 (alpha 128) | 5.561 ms | 1.859 ms | 67% |

A local C fixture compiled with -O2 and Pixman 0.46.4 alternated the
two composition paths on the same full-frame image and RGBA canvas.
Values are median process CPU time per composition over 100 pairs after
10 warmup pairs. The fixture compared the full outputs byte for byte.
Timing starts with acquired pixels and excludes layer selection, SHM
copies, game rendering, encoding, transport and presentation.

The prior loopback trace summary reported 13.96 fps at the source and
13.24 fps at the viewer, including backpressure. Source cadence limits
how many distinct frames the viewer can receive. These rates include
downstream stalls and cannot establish the game's standalone rendering
rate. The isolated savings do not establish an end-to-end fps gain.

## Warm encoder submission

Local medians in microseconds per frame on an Intel Core i5-12450H,
pinned to logical CPU 2 (GCC 16.2.1, `-O2 -g`, default CPU target).
Each time column shows old → fused. Savings are medians of the paired
percentage reductions, computed before rounding.

| RGBA input | Source frames | Process CPU µs | Wall µs | CPU / wall saved |
|---|---:|---:|---:|---:|
| 640×360 | 1 | 241 → 89 | 243 → 90 | 61.6% / 61.6% |
| 640×360 | 16 | 229 → 104 | 230 → 105 | 54.6% / 54.5% |
| 1920×1080 | 1 | 1911 → 1097 | 1923 → 1106 | 44.3% / 44.3% |
| 1920×1080 | 16 | 2221 → 1157 | 2238 → 1165 | 48.1% / 48.1% |

A temporary local fixture linked separate builds of the working tree's
actual `n2t_video_encode_frame` before and after the change, renaming
the old object’s exported symbols. The baseline checked opacity then
called `memmove`. The fused loop copies each pixel and ANDs the words
to check the fourth byte. GCC reported 16-byte vectorization.

After eight warmup pairs, 60 pairs alternated execution order. Each
batch submitted 64 small or 16 full-HD opaque frames with prediction
enabled, reusing one hot source or cycling through the same 16 sources
in order. Both used the same shared mapping and Unix seqpacket socket.
Timing included draining each job locally and clearing the busy deadline
for reuse. The fixture checked job sizes and compared the last snapshot
of each batch byte for byte outside timing. Both clocks favored fusion
in every pair. Hot reuse does not guarantee cache residency.

These measurements exclude startup preflight, codec work, transport to
the viewer and presentation. They establish no end-to-end fps gain.
Overlapping inputs retain the original scan and move. Disjoint invalid
frames now write idle scratch even for early alpha failures, but send
no job. Invalid inputs and other CPUs or compilers were not timed.
