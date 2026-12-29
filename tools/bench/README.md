# n2t benchmarks

Run from the repository root on Linux. For a separate build, pass
`BUILD_DIR=/tmp/my-build TEST_DIR=/tmp/my-tests` to make and substitute
those paths below. The default benchmark commands share one C++17 executable
and the generated protocol codecs in `libn2t.a`. The PTY fixture is C.

```sh
make -j4 benchmarks
make test-bench-native
make smoke-bridge
```

Install the normal n2t build dependencies, a C++17 compiler, pkg-config
and development packages for jsoncpp, OpenSSL libcrypto, liblz4, libzstd
and zlib. The P7.2 archive tests and runner also need SDL3, SDL3_ttf,
Lua, libsodium and a built Ghostty VT prefix with headers and shared
library. The test target uses the configured Ghostty build when available
and falls back to `build/ghostty-vt`. Override with
`make test-bench-native BENCH_GHOSTTY=/path/to/prefix`.

The test target checks the [archived path summaries](https://github.com/hugoocoto/n2t/tree/main/docs/paper/bench-results), frame hashes, CPU and
traffic calculations, burst and snapshot checks, replay timing and input
probes, per-commit sizes and both P7.2 tables. Exact archived Zstd sizes
require the recorded library version. For live text replay and corruption
checks, install Neovim and run with the archived font. The temporary
build links its runtime library directory to the selected Ghostty prefix.
The runner fixes the viewer grid at 10 × 18 and ignores inherited theme
and live configuration overrides so the 14 px fixture renders consistently.

```sh
ghostty="$PWD/build/ghostty-vt"
P72_TEXT=1 make test-bench-native BENCH_GHOSTTY="$ghostty"
```

Set `P72_FONT` if the font moved. It must match the archived SHA-256. The independent
`tests/bin/bench/smoke_bridge [BUILD_DIR]` test starts a private server and
checks default, hinted and non-Zstd bridge viewers for identical pixels,
the large replay sizes and a single raw pixel delta.

## P7.2 end-to-end trials

Install Neovim, Typst and a monospace font. Fontconfig locates the default
font. The runner builds the peers, server and plugins in a private temporary
directory. It uses a Unix socket and loopback TCP for standard trials.
SSH trials use the current user, private ephemeral keys, a local OpenSSH
daemon in inetd mode, and a bridge. They need ssh, ssh-keygen and sshd.
Set `ghostty` to the absolute prefix.

```sh
ghostty="$PWD/build/ghostty-vt"
build/bench/run --ghostty-prefix "$ghostty" --actions 3 --warmup 1 --repeats 1 --output /tmp/n2t-trials
build/bench/run --ghostty-prefix "$ghostty" --ssh --output /tmp/n2t-ssh-trials
```

Defaults are 30 actions, 6 warmups, 3 repeats, 40 ms RTT and 20 Mbit/s per
direction. Use `--rtt-ms`, `--mbps`, `--jobs`, `--nvim`, `--font`,
`--ghostty-prefix` and `--sshd` to select the profile, build parallelism
and local dependencies. The default prefix is `build/ghostty-vt`. The
default output is a fresh directory under /tmp for standard runs and
`/tmp/n2t-bench-ssh` for SSH. A successful run publishes JSON, Typst and PDF.
JSON retains per-action hashes and latency, per-role process-tree CPU and
sampled RSS, stream totals and build metadata. Native reports identify the
runner compiler in the `compiler` field. Archived reports stay unchanged.

| Workload | Main path | Baseline |
| --- | --- | --- |
| Terminal scroll | `n2t-term` with Ghostty VT. Each Enter appends four lines to an already full PTY viewport. | Render the same committed grid on the server side and send a full raw RGBA frame through n2t. |
| Neovim edit | `n2t-nvim` with real embedded Neovim and its line-grid UI. Each F5 replaces the first buffer line. | The same full RGBA path as terminal scroll. |
| Raster update | SDK producer changes one deterministic 64 × 64 patch. Unix sends that damage via a shared buffer with descriptor passing and release. WAN sends a Zstd dirty tile. | Unix sends the same damage as raw socket bytes. WAN sends the entire frame as one Zstd tile. |

The SDK viewer checks frame hashes across variants and repetitions at
640 × 432. Separate setup from measured actions. Compare stream bytes by
direction and report CPU and sampled RSS alongside latency.

## Path, fanout and replay

TCP runs of `pathbench` and `zstd_replay` need readable Linux
`/proc/PID/net/tcp` and `/proc/PID/fd` for the runner and its server.
The runner checks that the child owns the loopback listener and verifies
the same socket after each connection. A port collision can still prevent
startup on historical servers. Discard that attempt and rerun it. When
procfs access is restricted, use the `--pipes` commands with `pipe-server`.

By default, [build-pair.sh](build-pair.sh) applies [baseline.patch](baseline.patch) in a copy of the current
directory. The patch requires the `v0.3.0-rc3` (RC1–RC3) snapshot to
reconstruct the pre-M1 baseline (the earlier private beta uses its own script
and patch). From the post-M7 tree, set `release` to the unpacked `v0.3.0-rc3`
snapshot root. Keep reports outside the checkout.

Install GNU patch, GNU ld and a C compiler with `-fdebug-prefix-map`.
Keep the source trees stable while the script checks source hashes and
builds both revisions with the candidate Makefile. Save `base.sha256`,
`new.sha256` and toolchain versions with the reports.

```sh
pair=$(bash tools/bench/build-pair.sh "${release:?Set release to the v0.3.0-rc3 snapshot root}")
build/bench/pathbench --baseline "$pair/base/n2t-server" --new "$pair/new/n2t-server" \
  --samples 30 --warmup 3 --rtt-ms 10 --mbps 10 --costs --check-damage > "$pair/path.json"
build/bench/pathbench --pipes --baseline "$pair/base/pipe-server" --new "$pair/new/pipe-server" \
  --burst --burst-echo 3 --rtt-ms 100 --mbps 2 --check-damage > "$pair/bursts.json"
build/bench/fanout "$pair/new/pipe-server" --blocked --check-damage
build/bench/fanout "$pair/new/pipe-server" --large-replay --check-damage
build/bench/zstd_replay "$pair/new/n2t-server" --rounds 5 --check-wire
build/bench/zstd_replay "$pair/new/pipe-server" --pipes --probe-input --defer-decode \
  --latency --check-wire --check-latency --rounds 3 --rtt-ms 40 --mbps 10 --timeout 120
```

* `pathbench` compares local and shaped paths, including readiness, input
  delivery, committed raster updates and text. It measures each direction
  separately. `--costs` adds server process CPU and signed mean deltas.
  `--burst` sends eight keys during the initial raster and `--burst-echo N`
  adds N committed responses. Damage checking expects a full-frame baseline.
* `fanout` rotates three viewer credit schedules. Omit both blocking switches
  for normal operation. Large replay implies blocking and records server CPU.
* `zstd_replay` shapes only the viewer. RTT and bandwidth default to zero
  for an unpaced link. Latency checking requires positive bandwidth and at
  least three rounds. Input probing requires pipes. Deferred decoding moves
  pixel processing past the commit and key timers. All modes verify RGBA.

For delayed ACKs, compare against the preceding scheduler from
[deferred-baseline.patch](deferred-baseline.patch) in a separate compatible
source copy. Run `build/bench/pathbench --baseline OLD --new NEW --costs --defer-ack`
with the two server paths. Check the [recorded results](https://github.com/hugoocoto/n2t/blob/main/docs/paper/bench-results/deferred-ack.json)
for both pixel equality and per-commit bytes. Duplicate tiles can pass a pixel check.

For a standalone TCP compression comparison, run

```sh
build/bench/zstd_replay "$pair/new/n2t-server" --rounds 5 --latency --rtt-ms 10 --mbps 100
```

The same server receives raw RGBA in both trials. Only the viewer negotiates
Zstd. Each round tests one pixel, a 128 × 128 noise patch and a full striped
frame. Increase `--timeout` on slow links.

## SDK and codec comparisons

```sh
build/bench/sdkbench "$pair/baseline-src" /tmp/sdk.json "$pair/new-src"
build/bench/sdkbench "$pair/baseline-src" /tmp/input.json --check-input
build/bench/sdkbench "$pair/baseline-src" /tmp/upgrade.json --check-upgrade
build/bench/codec_compare > /tmp/codecs.json
```

SDK comparisons compile the existing C harnesses with cc and GNU linker
wrappers. The optional third positional argument selects the candidate
source tree and defaults to this checkout. The two check modes are mutually
exclusive. Each report includes two runs of 500 retained attempts per case
and build, status counts, timings, operation counts and sample hashes.
Codec comparison needs pdftoppm and ImageMagick convert, the paper source
and its PDF. It verifies gzip, Zstd and LZ4 round trips and reports process
CPU and estimated transfer time alongside raw sizes.

For paired grid validation, time a 120 × 40 row-major CELL_GRID_DELTA
with identical compiler flags. Alternate nine pairs on one CPU and compare
median process CPU per grid for ASCII, é and mixed text.

## DRAW prefix replay

The optional offline probe uses the existing Ghostty VT prefix and picker
core. Run from the repository root with an available CPU in place of 2.

```sh
make -j4 BUILD_DIR=build/codex-personal TEST_DIR=tests/bin-codex-personal GHOSTTY="$PWD/build/ghostty-vt" bench-prefix
taskset -c 2 build/codex-personal/bench/prefix_replay > build/codex-personal/prefix.json
```

The terminal starts at 100 × 32 with 31 colored test results. Each action
echoes one character, scrolls four lines or changes both dimensions by one
cell, reversing every eight resizes. The picker filters 240 synthetic
sessions by typing and erasing six application names. Each trace starts
with a complete initial DRAW and includes a complete DRAW per action.
Rendering and fixture generation happen before timing.

Each codec gets one warmup and 30 measured passes with rotating order.
Raw copies the payload in each direction. LZ4 uses default block compression.
Zstd uses level 1 and reused contexts. Both prefix variants start each
pass standalone, then reference the previous original and previous decoded
payload respectively. Only `prefix_ldm` enables long-distance matching.
Every decode must match the original length and bytes. Resize deliberately
tests cross-size reuse offline. With a reset on every resize, use the
standalone baseline for that trace.

JSON reports payload bytes per pass, including the first frame and excluding
framing. `min_raw_zstd_bytes` sums per-frame minima. Latencies are pooled
monotonic medians and nearest-rank p95 in microseconds, including prefix
setup. Process CPU per frame includes both directions, checks and timing.
Memory covers peak combined Zstd context bytes and the largest referenced
base per endpoint. It excludes shared working buffers, fixtures, stack and
allocator overhead. Samples include sizes in frame order, timings in pass
then frame order and process CPU per pass.

## PDF scroll replay

Build the optional probe with the PDF plugin dependencies (Poppler GLib
and Cairo). Select an available CPU in place of 2.

```sh
make -j4 BUILD_DIR=build/codex-bs2 bench-scroll
taskset -c 2 build/codex-bs2/bench/scroll_replay > build/codex-bs2/scroll.json
```

The PDF core renders `docs/paper/n2t-paper.pdf` at 1.5× into a 960 × 768
RGBA viewport. Each trace starts with a shared base, scrolls down 12 times
and back up 12 times at 16, 48, 120 or 768 pixels per step. Full and
CopyRect paths use independent LZ4 blocks or Zstd level 1 frames. The
dirty baseline compresses each emitted 64 × 64 tile separately with Zstd-1.

CopyRect checks the entire overlap against the previous original frame.
On a match the receiver moves those rows in place and decodes the exposed
strip. A mismatch or viewport jump sends a full tile. Every reconstruction
must match the renderer byte for byte. JSON reports successful copies and
modeled wire bytes per 24 updates, excluding the initial base. Count 12
header bytes and 26 metadata bytes per raster tile, plus 16 bytes per
[RFB CopyRect](https://www.rfc-editor.org/rfc/rfc6143#section-7.7.2).
Transport framing and common commit messages are excluded.

After one warmup, 30 passes rotate method order. JSON includes raw samples,
median and nearest-rank p95 wall times and mean process CPU per update in
microseconds. CPU covers both directions. Timing includes overlap checks
and framebuffer updates, excluding rendering, dirty tile extraction,
final equality checks, network and presentation.

## Terminal echo

Build the optional SDK probe with an existing Ghostty prefix. Stage its
library under `$ORIGIN/ghostty-vt/lib` because `env -i` clears
`LD_LIBRARY_PATH`. Run the entire block in Bash
with Linux user/network namespaces and iproute2. Set `profile=shaped` for
a second run with independent 20 ms, 10 Mbit/s queues in each direction.
As in `tests/native/network_loss.sh`, only the new namespace touches
loopback. Never run the inner commands on the host.

```bash
B=$(mktemp -d)
ghostty="$PWD/build/ghostty-vt"
make -j4 BUILD_DIR="$B" TEST_DIR="$B/tests" GHOSTTY="$ghostty" bench-echo
mkdir -p "$B/ghostty-vt"
cp -a "$ghostty/lib" "$B/ghostty-vt/"
profile=plain
unshare -Urn env -i PATH=/usr/bin:/bin bash -eu -s -- "$B" "$profile" <<'NS'
ip link set lo mtu 1500 gso_max_segs 1 up
if [[ $2 == shaped ]]; then
    tc qdisc add dev lo root handle 1: prio
    tc filter add dev lo parent 1: protocol ip prio 1 u32 match ip sport 7420 0xffff flowid 1:1
    tc filter add dev lo parent 1: protocol ip prio 2 u32 match ip dport 7420 0xffff flowid 1:2
    tc qdisc add dev lo parent 1:1 handle 10: netem delay 20ms rate 10mbit
    tc qdisc add dev lo parent 1:2 handle 20: netem delay 20ms rate 10mbit
fi
"$1/bench/echo-zstd"
sleep .15
tc -s qdisc show dev lo
grep '^Tcp:' /proc/net/snmp
NS
```

Compare `decoded_sha256` and downstream bytes per key with DRAW_ZSTD off
and on. Check both shaped queues for traffic, drops and retransmissions.
Timing ends at decoded commit, before display rendering.

## Terminal key to visible pixel

The optional Linux probe needs procfs, Xvfb with XTEST and the X11 and
Xtst development files used by the desktop smoke tests. SSH also needs
OpenSSH client, keygen, server and an account usable by the local fixture.

```sh
make -j4 bench-visible GHOSTTY="$PWD/build/ghostty-vt"
build/bench/visible baseline
build/bench/visible local --samples 20
build/bench/visible idle --samples 20
build/bench/visible ssh
```

Each invocation starts a cookie-protected 1024×768×24 Xvfb with TCP disabled
and verifies the X socket peer against its child PID and UID before input.
It ignores the inherited display and uses a temporary home. The supervisor
allows 50 seconds plus the idle pauses and up to three seconds for
descendant cleanup. Use TERM or INT to cancel. A forced kill of the
supervisor bypasses cleanup.

Use `baseline` for direct Xlib, `local` for SDL and a PTY, `idle` for viewer
CPU after settling and `ssh` for the bridge. Report the first key after idle
separately. Xvfb readback excludes physical display latency.

## Local GPU link and key response

[smoke-gpu.sh](smoke-gpu.sh) runs a private server, Wayland bridge and
offscreen GLES viewer at 1920×1080. It needs SDL3 and Wayland client development
files and compatible EGL devices for DMA-BUF sharing. On the Intel/Mesa test host
we set `__EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json`
in the environment. The smoke test checks changing pixels without bridge
readbacks, the first marker seen by a late read-only viewer on a paused image,
raster delivery during motion and a fresh GPU activation after disconnect.
The bridge stays stopped for one second after the writer observes GPU socket
revocation. Neither viewer may upload a raster before the injected read failure.
Both viewers check all 1920×1080 content pixels on repair and after adding a
257×301 subsurface, changing a 7×13 inset and removing the subsurface. One
viewer rejects the first partial upload. Any redraw before retry must retain
the previous image, and the retry must succeed before the next change.
The resumed viewer also checks the first uploaded image. Expected frame IDs
come from Wayland buffer attachments. The comparisons exclude the waiting
screen and any empty root drawn before the first upload.
Blue and the low seven bits of green encode the 15-bit frame ID. Red tracks
F4 independently and must match on the first resumed frame.
The test simulates texture allocation failure, a rejected viewer import, a failed
release send, one `GL_CONTEXT_LOST_KHR` after the bridge copy and a lost
release acknowledgement. The real context stays usable for readback.
Each fault must trigger bridge readback and changing raster frames that
respond to F4. The new marker color must survive GPU reactivation.
The `--keys` build omits fault injection. To exercise NVIDIA on a hybrid
host with the corresponding GLVND file, set
`__EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/10_nvidia.json`
for the entire smoke command. This tests matching devices. Offloading only
the application exercises a different path.

```sh
make -j4 build/n2t-server build/n2t-wl build/n2t-gui build/probe-wl.so
bash tools/bench/smoke-gpu.sh
for link in 0 1; do
  N2T_GPU_LINK=$link bash tools/bench/smoke-gpu.sh --keys > "marker-$link.log"
done
```

For Helium, put [playback.html](https://github.com/hugoocoto/n2t/blob/main/tools/bench/playback.html) next to a local VP9 clip.
The benchmark launches `helium` from PATH with a fresh temporary profile.

```sh
video=$(mktemp -d)
cp tools/bench/playback.html "$video/"
ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 4 -c:v libvpx-vp9 \
  -b:v 6M -deadline realtime -cpu-used 8 -row-mt 1 -threads 3 -an "$video/clip.webm"
results=$(mktemp -d)
echo "Results in $results"
pair=1
while [ "$pair" -le 30 ]; do
  for link in $((1-pair%2)) $((pair%2)); do
    run="$results/$pair-$link"
    status=0
    N2T_GPU_LINK=$link N2T_BENCH_PLAYBACK="$video/playback.html" \
      bash tools/bench/smoke-gpu.sh --keys > "$run.out" 2> "$run.err" || status=$?
    echo "$pair $link $status" >> "$results/status"
  done
  pair=$((pair+1))
done
rm "$video/clip.webm" "$video/playback.html"
rmdir "$video"
```

To repeat the [immediate-copy comparison](https://github.com/hugoocoto/n2t/blob/main/docs/paper/bench-results/gpu-immediate.json),
build the same revision in two checkouts. In the second, run
[`git apply tools/bench/immediate-gpu.patch`](immediate-gpu.patch) before building.
Keep `N2T_GPU_LINK=1` in both arms. Pass the corresponding absolute build
directory after `--keys`, alternating the order as above. Arm 0 uses the
standard scheduler and arm 1 the patched bridge. Capture stderr and time
the full harness, including its compiler and child processes.

The SDL marker receives F4 on the first frame and after each response.
For Helium, a separate SDL thread sends 22 alternating R/G keys every
250 ms starting three seconds after the first valid marker. The probe
prints `schedule first_deadline_ns period_ns`. A missing response by the
next deadline or an unexpected color transition fails the run. Keep failed
runs in the report and compare only complete pairs. Check GPU activations
in stderr (zero for raster, one expected for GPU). A single activation
does not establish that every sampled frame used the GPU.

Each `frame sample_ns blue_counter red` records a changed counter.
Each `key start_ns sample_ns` times SDL injection through the first
matching pixel read before presentation. The probe samples two pixels
for SDL and the center pixel for Helium. Readback may stall rendering.
These times exclude physical input, scanout and panel response.

Drop six warmups per run to retain 20 SDL or 16 Helium keys. For example,
`awk '$1 == "key" && ++n > 6 {print ($3-$2)/1e6}' "$results/1-1.out"`
prints milliseconds. Compare injection time with its scheduled deadline
separately. For Helium, include consecutive marker gaps with both ends
inside the same window relative to the first deadline. Use [−2, 0) seconds
for idle playback and [1.5, 5.5) for measured input in both arms. Never
join runs. Pool samples for the median and nearest-rank p95 and check
the direction of change per pair. The [earlier trials](https://github.com/hugoocoto/n2t/blob/main/docs/paper/bench-results/gpu-final.json)
waited for the preceding response before scheduling another key.

For timing diagnostics, repeat one GPU run with `N2T_GPU_TRACE=1` and
filter stderr for lines beginning with `N2T_GPU_TRACE `. Tracing adds I/O.
Match bridge (`wl`) and viewer (`gui`) records by sequence and base within
a single link. Stream IDs may differ across peers. All timestamps use
CLOCK_MONOTONIC nanoseconds. The probe's SDL ticks have a separate origin.
The bridge records buffer retention during commit, copy start, send,
callback dispatch completion and release receipt. Both sides include
the blocking `finish_ns` in `copy_ns`. The bridge's `slot_ns` spans send
through release receipt. The viewer records the start and duration of
the release call. A `present` record covers the next SDL presentation call
for the batch, including any probe readback. It cannot establish scanout.

### Helium startup without input

With the clip and page above, run this before removing `$video`. Use the
same lock path for all GPU experiments on the host.

```sh
export __EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json
for trial in 1 2 3; do
  N2T_GPU_LINK=1 N2T_BENCH_PLAYBACK="$video/playback.html" \
    flock -x /tmp/n2t-gpu.lock bash tools/bench/smoke-gpu.sh --startup build \
    > "$results/startup-$trial.out" 2> "$results/startup-$trial.err" || break
done
```

`--startup` uses a fresh profile and no keys. It requires at least 12 s
of both viewer and browser samples. After the usual `frame` rows it prints
`callback elapsed_ms presentedFrames totalVideoFrames droppedVideoFrames`
from Helium's video frame callback and `getVideoPlaybackQuality()`.
Logging and pixel reads add overhead. Drops include playback losses and
cannot isolate decoder failures.

Compare [startup and settled playback](https://github.com/hugoocoto/n2t/blob/main/docs/paper/bench-results/gpu-startup.json)
in [0, 4) and [8, 12) seconds. Zero each stream at its own first sample.
This excludes launch to first pixel and does not synchronize clocks.
Keep consecutive gaps with both ends in the window. Report maximum and
nearest-rank p95 in ms, and gap count divided by summed gap seconds for Hz.
Subtract quality counters at the first callbacks at or after each boundary.
Cold here means a new process and profile. System caches may be warm.

To repeat the [traced trials](https://github.com/hugoocoto/n2t/blob/main/docs/paper/bench-results/gpu-startup-trace.json),
apply `git apply tools/bench/startup-trace.patch` in a separate checkout.
Repeat the startup loop with `N2T_GPU_TRACE=1` and a fresh results directory.
The harness compiles the patched probe and includes its records in stderr.

Find the largest changed-marker gap wholly inside [0, 4) seconds. Match
each endpoint to `SYNC lo_ns sdl_ns hi_ns blue` by SDL ticks and blue.
Use the midpoint of that sample's CLOCK_MONOTONIC bracket for its time
on the GPU timeline. For intervening repeats use `PIX mono_ns r g b`.
Require one viewer copy and one pixel per presentation and check that
the pixel falls inside the recorded presentation interval. Join consecutive
copies to bridge records as above. Compare browser callbacks by marker ID
before the blue byte wraps. Browser timestamps have a separate origin.

## Local browser animation and video

The same private Xvfb probe runs a 960×640 animated canvas or a 1920×1080
viewport with `--hd`. Build the desired bridge. The canvas needs LuaSocket
to serve [animation.lua](animation.lua) on loopback. Use `--browser web`
for the [sandboxed CEF plugin](../../plugins/web/README.md) or `wl` and
`x11` for Chromium. The latter accept an absolute `--chromium` executable
path and an optional local WebM clip. Each launch uses a temporary profile.

```sh
make -j4 bench-visible build/n2t-wl GHOSTTY="$PWD/build/ghostty-vt"
build/bench/visible local --browser wl --samples 20
clip=$(mktemp --suffix=.webm)
ffmpeg -y -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 4 -c:v libvpx-vp9 \
  -b:v 6M -deadline realtime -cpu-used 8 -row-mt 1 -threads 3 -an "$clip"
build/bench/visible local --browser wl --hd --samples 16 \
  --chromium "$(command -v helium)" --video "$clip"
rm -- "$clip"
```

The center marker alternates red and green in response to XTEST keys.
Its blue byte advances with the canvas frame or the [video callback](https://github.com/hugoocoto/n2t/blob/main/tools/bench/playback.html)
counter. The player runs muted and loops. After six warmups, the probe checks
each expected response and polls during 50–70 ms pauses. `visible_fps` counts
observed counter transitions over elapsed time. `gap_p95_ms` measures the
long gaps between those observations. Sampling can miss frames. A video
callback marker measures the page update accompanying playback and cannot
count decoded video frames or measure panel scanout. Compare the same clip,
viewport and renderer in alternating order. Browser trials extend the timeout
by 20 seconds plus 400 ms per key.

### Simultaneous SSH spectator

Add `--spectator` to a local browser run to start a second private Xvfb
and a read-only viewer of the same session through the benchmark's SSH
pipe. The command needs the [terminal probe's SSH prerequisites](#terminal-key-to-visible-pixel).

```sh
build/bench/visible local --browser wl --hd --samples 12 --spectator
```

The probe waits for the green marker on both displays. It times the
response on the local one, sampling the other at intervals of at least
4 ms. `spectator_fps` and `spectator_gap_p95_ms` describe changes in that
viewer's blue frame counter. A stalled spectator fails the run. The two
X servers, encryption and both viewers share the test CPU. There is no WAN
delay. Compare alternating builds using the same polling settings.

### GPU transfer experiment

```sh
make bench-gpu
EGL_PLATFORM=surfaceless build/bench/gpu
```

This optional Linux test requires SDL3 offscreen GLES, jsoncpp, EGL,
single-plane DMA-BUF export via EGL_MESA_image_dma_buf_export and import
with modifiers. A missing extension fails the probe without affecting
normal builds. On a hybrid Mesa/GLVND host the test can select Mesa for
one command by setting `__EGL_VENDOR_LIBRARY_FILENAMES` to its vendor JSON.

Two processes on the same GPU use a 1920 × 1080 test pattern. The producer
either reads pixels into shared CPU memory for SDL upload or copies to a
reusable GPU texture. It exports the texture once through an n2t Unix
socketpair. The receiver imports it once, wraps it with SDL and rebinds
the image after each GPU write. Timing includes capture, the ready message,
SDL drawing and GPU completion. The viewer checks asymmetric corner colors
and releases the slot before reuse, outside the timer. Eight warmups precede
64 samples per path in ABBA order. The JSON reports microseconds.

The forked pair trusts each other and uses one slot with synchronous
completion. The test excludes app rendering, server replay, remote capture
and display scanout. The private exchange is confined to this benchmark.
