# n2t roadmap

## Immediate priorities

Keep the stabilization gates below in place. Start with diagnosis and tests during the freeze.

### 1. Improve automatic remote H.264 selection

Balatro on X11 negotiated H.264, but repeated `writer=1 broad=0` updates
skipped the [pressure check](server/n2t_server.c). Report ineligible frames
separately from eligible frames with too few changed samples.

- [ ] Measure sustained smaller changes alongside blocked exact updates, queue depth and frame age. Switch to video when motion persists and exact delivery falls behind.
- [ ] Add [selection tests](tests/test_server_pressure.c) for partial and full-screen motion on fast and constrained links. Replay Balatro over SSH and confirm [encode and presentation](docs/pipelines.md#optional-remote-h264). Keep text and static content exact and verify exact recovery after motion stops or the helper fails.

### 2. Make plugins easy to install and build

- [ ] Start with the [video helper](video/README.md). Bundle plugins by default where supported and cleared for distribution.
- [x] Build and install the video helper from bundled source with `n2t install video` without a checkout or manual cache copying.
- [x] Preserve the installed video helper across launcher upgrades. Verify discovery on fresh installs and upgrades with [local viewer and OpenSSH server probes](tests/test_binary_install.sh).
- [x] Add [native CLI tests](tests/native/cli_video.sh) for bundled and user video helper discovery before and after successful and failed installs.
- [ ] Run the full native CLI suite on an unrestricted host.

## Temporary feature freeze

Managed Linux desktops now try GPU delivery for the standard Wayland bridge and a compatible local writer. Keep raster fallback, the `N2T_GPU_LINK=0` override and explicit opt-in for standalone peers. Prioritize recovery over further performance tuning.

The [stabilization checklist](docs/stabilization.md) governs release readiness.
Limit each run to **30 minutes including recovery and cleanup**. Repeat strict
resource and focus checks, then integrated NVIDIA fault tests. Review the
[recovery audit](docs/recovery-audit.md), [endurance history](docs/endurance.md)
and [hardware gaps](docs/gpu-coverage.md) before lifting the freeze.

Use the [desktop checklist](docs/expected-behavior.md) for regressions.
Include results in a [GitHub pull request against `main`](CONTRIBUTING.md#submit-a-change).

### Outstanding validation

- [ ] In a live X11 application, commit multi-character input and check AltGr symbols before and after switching keyboard layouts.
- [ ] Exhaust the finite pool of spare X11 keycodes. Verify the warning, record which symbols are dropped and confirm mapped keys still work.
- [ ] Rerun the full headless suites on a host with unrestricted Unix sockets and peer credentials.
- [ ] On GPU hardware, verify default delivery to the Wayland bridge and local writer, raster fallback during faults and recovery after faults clear.

## Work after stabilization

### Code size and simplification reviews

- [x] Record the [component baseline](docs/code-size.md) at `169ffcb`. Production totaled 43,725 handwritten LOC across 137 files. The picker accounted for 3,623 LOC including `picker_ui.inc`.
- [ ] Review duplicate logic across server, CLI, GUI and plugins. Count net savings across libraries and callers and keep error handling and coverage intact.
- [ ] Compare the picker in refactored C, C++17 and Odin or Zig. Keep the C ABI, run the same [unit](tests/test_picker.c) and [integration](tests/native/picker.cpp) tests and count bindings and shared helpers. Compare maintainability, build time, binary size and runtime.

### Local games and mixed viewers

The [local graphics measurements](docs/research.md#local-games-and-mixed-viewers)
favor scheduled GPU delivery. In 30 fixed-rate pairs median response fell
from 109.1 to 31.8 ms, while idle p99 gaps grew from 71.3 to 83.8 ms.

1. Trace startup stalls separately from settled playback. Match browser submissions, Wayland commits, GPU releases and presents. Measure marker overhead before changing pacing.
2. Check failed imports and raster uploads on real drivers through expose, partial repair and retry. Compare [renderer tests](tests/test_gui.c) and [integrated recovery](docs/recovery-review.md#final-integration).
3. Measure hybrid power use and return to idle, suspend without the discrete card and Kdenlive launch. Verify physical response in Balatro and Helium.
4. Compare independent spectator delivery with shared replay. Check paused joins, stalled readers and CPU versus bandwidth limits. Preserve local input latency and exact recovery.

### Remote video priorities

**Target 60 distinct presentations per second during continuous 1080p motion over two-host SSH.**
The [22 December trials](docs/remote-game-streaming.md#what-the-current-h264-experiments-test)
measured five-second windows before presentation. The [four RGB minute runs](docs/remote-game-benchmark.md#host-source-timing-and-four-rgb-minute-runs)
measured after SDL presentation and reached 43.33–44.23 fps. Keep the timing modes separate.

1. Fix source pacing for the 60 fps target. Compare fixed 60 Hz input with live ticks, surface updates and bridge submissions over matching windows.
2. Trace each frame through encode, credit, SSH, decode and present. Compare adaptive, early and [timed overlap](docs/remote-game-benchmark.md#timed-adaptive-wake). Sweep 1/2/3/4/6 credits on fixed replay and stop when frame age rises.
3. Profile GPU copies and test direct capture and import with color, synchronization and fallback checks.
4. Compare NVENC P1 and P4 at matched quality and traffic. Check encode tails, packet sizes, PSNR and pan fidelity.
5. Repeat [GOP 60 versus on-demand IDRs](docs/remote-game-benchmark.md#software-gop-60-versus-on-demand-idrs) on SSH hardware. Measure repair traffic and delay after reset and verify exact fallback.
6. Apply the [validation gates](docs/remote-game-streaming.md#experiment-order-and-decision-gates) before tuning constrained links or changing transport. Preserve SSH and lossless replay.

Report missed 16.67 ms slots, longest streak, rolling one-second minimum,
p95/p99 gaps, holds, frame age and input tails. Separate startup, idle and
recovery. Verify scanout independently. The [existing probe](docs/remote-game-benchmark.md#ssh-video-probe)
checks 57 distinct fps in each of ten trials and cannot establish sustained 60 fps.

**Optional future research (low priority)**

- Compare concurrent 5 s and 60 s SSH hardware video benchmarks under changing network conditions. Verify overlap and repeat each run in isolation to distinguish shared CPU, GPU and network contention from link changes.
- Extend item 5 on SSH hardware runs by comparing infinite GOP with on-demand IDRs against GOP 60. Measure sustained FPS, bandwidth, frame time spikes and recovery after a decoder reset.

### M7.1 physical and network checks

- [ ] On the original Hyprland desktop load the [Foot profile](contrib/foot.lua). Check the 29 px font and 15 × 37 cells, Gogh colors, selection, block cursor and pointer hiding and restoration. Try each physical Ctrl key with Space then `c`. Check focus, Return to cancel the stop prompt with both sessions intact, then `y` to stop only the selected session.

- [ ] Repeat the red/green full-screen workload with a physical key actuator and display sensor or high-speed camera. Record refresh rate, input and display timestamps, first key after idle and median and p95 over the same six warmups and 20 retained keys. Check camera frame alignment and uncertainty using [Friston and Steed](https://veiv.cs.ucl.ac.uk/people/students/105-publications/publications-2014/408-measuring-latency-in-virtual-environments.html). Xvfb stops at framebuffer readback.

- [ ] On a real WAN SSH host, open a terminal, add a second viewer, interrupt and restore connectivity, then check session identity, tab state, read-only behavior and continued input. Record path, RTT, recovery time and each viewer's traffic. Repeat with a slow peer. Local namespaces do not establish production reachability or recovery.

For shipped desktop behavior and configuration see the [guide](docs/guide.md) and [display pipelines](docs/pipelines.md).

### Desktop features

- [ ] **Terminal activity.** When tools support OSC 7501, show status badges in tabs and let users filter the overview to jobs that need attention.
- [ ] **Terminal automation.** Let authorized scripts read terminal output with `n2t capture`, wait for a condition with `n2t wait`, get a command’s exit status with `n2t run --wait`, and follow session changes with `n2t events --json`. Support a `--json` flag on every command output intended for scripting.
- [ ] **Remote file drop and image paste.** On an explicit drop or paste, confirm the SSH destination, upload the file or screenshot to a private temporary directory and insert its shell-quoted path. Limit transfer size and clean up temporary files.
- [ ] **Cross-host session search.** Show local sessions immediately and search only SSH hosts the user opts into. Label results by host and keep the picker responsive when a host is offline.
- [ ] **Text selection auto-scroll.** Scroll automatically when the user drags at or beyond the top or bottom of the viewport. Keep the original selection anchor and extend the selection through newly revealed text without restarting the drag.
- [x] **Capabilities inspection.** Add `n2t capabilities` to report protocol/wire capabilities (such as `DRAW_ZSTD`, `SHM`, `COMPOSE` and `DESKTOP_OUTPUT`) and runtime graphics/video support (GPU/EGL/DMA-BUF link and H.264 encode/decode). Add `n2t capabilities check <host>` to compare what is available between client and remote host, and support `--json` output for scripting.
- [ ] **Pop out tab to a new GUI window.** Add a GUI command (complementing `Leader+Shift+d`) that detaches the active tab and opens it in a new GUI window while keeping the remaining tabs in the original window. Support both writable and read-only tabs.

- [ ] **Follow mode.** Decide whether to support it. Define consent,
  privacy, input authority and how either participant can exit.
- [ ] **Animations.** Once core functionality is complete, consider optional
  Lua-controlled transitions for Overview, group switches and dialogs.

## Research priorities

Use the [research proposals and comparison protocol](docs/research.md) for
methods and sources. Start with idle input through SDL, ACK and presentation.
Then test background redraw contention, stalled previews, clipboard focus
races and synchronized terminal updates. Keep speculative echo offline.
Measure loss before evaluating QUIC, and scroll traffic before adding CopyRect.
Compare [Runara](https://github.com/cococry/runara) batching and damage handling
against the existing GUI with paired frame time and CPU/GPU measurements.

## Cross-platform support and packaging

- [x] **Simpler README install.** Shorten the [README quick start](README.md#quick-start) to a one-line `curl`, `chmod` and `./n2t` command without the `sha256sum` step; keep the checksummed verification instructions in the [guide](docs/guide.md#quick-start).
- [ ] Build and run the headless suites on native macOS and BSD. Verify [Unix peer credentials](server/n2t_server.c). Document gaps or add equivalents for Linux terminal cwd, pidfd and subreaper support.
- [ ] Extend [macOS CI](.github/workflows/ci.yml) to the terminal and desktop. Add FreeBSD and native arm64 coverage, run Termux tests and check x86_64 to arm64 SSH interoperability. Audit atomic memory ordering and plain `char` signedness on arm64.
- [ ] Verify both [source packages](docs/guide.md#packaging) and repeat [clean installation tests](tests/test_m7_3_install.sh) before publication. Check library relocation and add signed, notarized macOS app bundles.
- [ ] Automatically select matching prebuilt Ghostty libraries for Linux, Android and macOS. Verify checksums before use and keep source builds available. Compare optional plugins and vendoring for build time and archive size.
- [ ] Defer Windows client work. Before a port, settle host path encoding, shell arguments and OpenSSH behavior. Support Windows builds without GNU Make or pkg-config. Keep the server on POSIX.
