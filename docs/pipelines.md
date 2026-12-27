# Display pipelines

Choose the app on the host where it runs and the viewer on the machine with the display. **Upload and replay are independent.** For example, a remote Web tab can use shared memory between CEF and the server, Zstd across SSH and a local SDL texture for display. Changing Web's upload flags leaves both viewer choices intact.

Ordinary builds deliver exact draw commands and raster pixels. A compatible local Wayland session can also use a GPU link automatically. Linux H.264 replay is implemented but requires optional helpers at both ends. It trades pixel accuracy for motion and restores exact pixels afterwards.

~~~text
App host                                           Display host
terminal, editor, UI ── draw lists ──┐
image, PDF, CEF ─────── tiles / SHM ─┤
X app → Xvfb → X11 bridge ──────────┤
Wayland app → wl bridge ────────────┴→ server → per-view replay → SDL
                  │                     │       draw / tiles      │
                  │                     │       local SHM         │
                  │                     │       remote H.264      │
                  │                     └← credit, ACK, input ────┘
                  └── optional local DMA-BUF copy → sole local SDL writer
~~~

The server owns the session and committed scene. A producer stages changes to a surface and publishes a sequence with `FRAME_COMMIT`. The server can replay that scene to a later attachment without rerunning the app. During linked GPU updates its saved pixels can lag until the bridge repairs them. Input passes back through the server's focus and permission checks even when pixels bypass the server. Audio is outside these display paths.

## Selection matrix

Read each row for one surface and one view. Different rows can apply in the same window.

| Situation | Expected delivery | What changes the choice |
|---|---|---|
| Terminal text, Neovim, whiteboard, desktop UI | Draw commands rendered by viewer | Large remote lists can use Zstd and optionally a prefix |
| Images, document pages, browser, bridge capture | Exact raster snapshot then damage | Missing base or skipped updates can require a new snapshot |
| Direct Unix native viewer on Linux | Raw tiles or sealed SHM for large updates | Peer identity, capabilities, grants and memory budgets |
| One local writable Wayland view | GPU link after exact bootstrap if compatible | Software, incompatible buffers, obscured content or another visible view restore raster uploads |
| X11, including an accelerated X app | Xvfb capture and raster upload | No bridge GPU link. Remote replay can still use video |
| Native SSH or TCP viewer | Remote draw and raster compression, eligible RGB8 snapshots | Optional Linux helpers allow H.264 for a pressured active writer |
| Spectator or Overview card | Exact replay, previews may skip frames | No video or GPU delivery to that view |
| [WASM viewer](../gui/wasm/README.md) over WebSocket | Draws and inline raster with remote Zstd tile support | No native draw compression offer, RGB8, descriptors or video helper |

### Try it

With the relevant programs installed, replace `dev` with an SSH alias, `work` with a live session name and the sample apps with installed executables. Use separate windows to compare views.

~~~sh
n2t plugins
n2t plugins --viewers
n2t term
n2t web --no-shm example.org
n2t wl -- foot
N2T_GPU_LINK=0 n2t wl -- foot
n2t x11 -- xterm
n2t --host dev plugins
n2t --host dev wl -- foot
n2t --host dev list
n2t --host dev attach work --read-only
N2T_ZSTD_PREFIX=1 n2t --host dev attach work
~~~

For a dual-view test open a Wayland app on the host, then attach from another machine to that same session. Watch **Ctrl+Shift+F** locally as the second view becomes visible, then close the remote view. For video use a writable remote attachment and a moving opaque app. A static terminal is useful for draw testing. See the [guide](guide.md#ssh-connections-and-recovery) for SSH setup and session lifetime.

## Negotiation and authority

Follow [wire definitions](../protocol/n2t_proto.h), [client handshake](../libn2t/n2t_client.c) and [server dispatch](../server/n2t_server.c). Each connection sends its own `HELLO` with magic N2T0, version, name, role and requested bits. The server requires major 1, returns the lower minor (currently at most 2), client ID, role and accepted intersection in `HELLO_ACK`. Both sides exchange `CAPABILITIES` with that mask and use the smaller payload limit, bounded by 16 MiB. An inconsistent mask, invalid role or malformed message can terminate the connection. Missing optional features normally select simpler encodings.

* A PLUGIN produces surfaces. A managed producer socket requires that role. A VIEWER can request writer access. A SPECTATOR receives read-only content. ADMIN is a separate control role. A writable connection can still contain preview or read-only streams.
* A scoped connection must match its grant. Session, surface, read-only, desktop and input restrictions still apply after negotiation. A codec bit confers no right to view another app or inject input. Management capabilities require an authenticated scope and minor 1 or later. Watch depends on list and launch on view.
* Minor 2 adds gates for desktop layout/output, plugin visibility and input context, GPU links, RGB8 replay and H.264. Desktop peers need at least 64 KiB payloads. The layout manager selects streams and geometry. The output receives the composed scene and routes input with the current epoch. The server removes management bits from desktop outputs. Ordinary draws, tiles and negotiated draw compression have separate capability checks.
* `REMOTE_REPLAY` is a viewer hint. An SSH bridge may terminate on a Unix socket at the server. The hint keeps remote compression eligible there and rules out local descriptor replay. It provides no authentication or encryption. Use SSH for remote access.
* [Native SDL](../gui/n2t_gui_config.h) offers SHM replay for Unix and remote replay for other URIs. The [standalone picker preview](../plugins/picker/preview.c) attaches as a spectator, requests remote replay for SSH and draw compression off Unix. Desktop previews share their output's negotiation. Preview scheduling uses ACK feedback, defers work behind queued output and can coalesce to the latest scene.

## Producer paths

| Producer | What reaches the server |
|---|---|
| Terminal and Neovim | Terminal cells and editor grids use draws. Kitty images can add a raster viewport to the terminal |
| Board, picker, tabs, commands and other UI | Draw lists for text, shapes and controls. Composition can reference other surfaces |
| Files, Image and PDF | UI draws where needed, raster tiles for previews or rendered pixels. Image also supports SHM |
| [Web](../plugins/web/README.md) | CEF off-screen BGRA8, dirty regions through SHM or tiles with LZ4 and raw fallback |
| [X11](../plugins/x11/main.c) and [Wayland](../plugins/wl/main.c) | RGBA8 capture via SHM or inline tiles, plus the separate Wayland link described below |

`RASTER_TILE` carries a rectangle, format, stride and pixels. The client can request LZ4 or Zstd per tile and sends raw if the codec is absent or does not shrink the data. Bridge `--compress auto` chooses LZ4 if negotiated, otherwise Zstd. If the selected codec is unavailable or fails to shrink the tile, the bridge sends raw without trying another codec. Explicit choices are `raw`, `lz4` and `zstd`. They affect inline uploads. With raw FD-passing transport and negotiated `SHM`, a producer can send `SHM_ATTACH` and `SHM_DAMAGE`, commit and wait for release before reusing storage. The server retains its own RGBA8 state. Viewer ACK and producer buffer release are separate events.

### Capture and pacing

X11 runs a private Xvfb display. XDamage and XFixes give a bounding rectangle on the root window. The bridge clips it, reads it with MIT-SHM when possible, falls back to XGetImage, swaps red and blue and makes alpha opaque. X11 `--no-shm` disables **both** MIT-SHM capture and n2t SHM upload. Inline updates split into rows to fit the payload. RandR resize stays within the virtual screen.

Wayland acts as a compositor. It tracks surface and subsurface commits, transforms, damage and frame callbacks. It can accept wl_shm buffers or, with the optional EGL/GLES2, GBM, libdrm and linux-dmabuf protocol build, import compatible DMA-BUFs. Normal composition can read GPU pixels back and composite with Pixman. DMA-BUF input alone does not establish a viewer link. `--software` skips DMA-BUF initialization. `--no-shm` disables n2t SHM and link negotiation while leaving app buffer selection separate.

Both bridges normally pace foreground work at 16 ms intervals, subject to damage, buffer release and socket availability. Wayland counts composition time toward regular SHM intervals and can advance an input-related damaged frame. Frame callbacks indicate bridge progress. Remote presentation can occur later. Visible unfocused content defaults to 2 fps. `--background-fps 0` pauses after initialization and `--no-throttle` removes background throttling. With `VISIBILITY`, hidden surfaces suspend steady capture independently of focus. A visible preview counts. Reappearance forces refresh. Older peers may only signal focus.

### Local GPU link and two viewers

On Linux the managed desktop can enable the standard bridge and compatible SDL renderer automatically. Standalone peers opt in with `N2T_GPU_LINK=1`. Set `N2T_GPU_LINK=0` before a fresh viewer launch to compare raster, and before server startup to disable grants. Existing processes retain their environment. Respect explicit renderer selection and use only trusted local peers.

1. Both sides need same-user FD transport, SHM, `GPU_LINK`, applicable grants and no remote hint. The managed producer must be allowed GPU access and offer `VISIBILITY` and `GPU_REPAIR`. The viewer needs SHM replay, a visible writable stream outside private UI and an acknowledged raster bootstrap.
2. The server checks for other visible streams of the surface and brokers a revocable Unix sequenced-packet socket pair. The bridge exports a writable **copy** of an eligible unobstructed in-bounds layer. SDL imports with GLES2. The bridge waits for release. A 250 ms release timeout closes the link. Import failures back off before another offer.
3. A second visible client, even a spectator, prevents exclusive delivery. On revocation the bridge restores current raster content and retires the link with `GPU_RETIRED`. The server holds dependent snapshots while repair is pending. A stalled producer can delay the joining viewer. Once only one eligible view remains the server can offer a new link.
4. Two X11 viewers always share ordinary capture. For either bridge, local exact replay and a remote active writer's optional video can coexist after raster state is current. No DMA-BUF crosses SSH. Viewers have separate credits and navigation but share the app's canvas and input focus policy.

## Exact viewer replay

The server schedules each attachment against its frame credit and queued output. The internal window caps outstanding commits at 64. Normal SDL frame ACKs advertise two. Exact ACK follows processing the commit, so several updates can share one presentation. A busy view can finish a retained frame and then catch up from the newest committed state. Intermediate commits need not all reach the display. The normal replay budget is 1 MiB, reduced to 256 KiB for remote Zstd spectators to yield sooner. Individual tiles also respect the payload limit.

### Draw lists and prefix reuse

The server retains draw commands and can translate surface references for desktop composition. A current server can compress draws from an older producer. The receiving peer needs `DRAW_LIST`, `ZSTD` and `DRAW_ZSTD`. Remote Zstd policy requires a nonlocal server transport or the remote hint. Direct Unix SDL stays raw.

For a list fitting one payload, `replay_draw` tries level-1 Zstd at 512 bytes or more. The packed result including a four-byte length must fit seven eighths of the original. If neither standalone nor eligible prefix compression succeeds, send raw. Oversized retained lists split at command boundaries.

Set `N2T_ZSTD_PREFIX=1` on the native remote viewer to offer `ZSTD_PREFIX`. The previous uncompressed list can seed Zstd only for the last eligible stream on that connection, with its exact sequence acknowledged and no outstanding commit. Including the extra eight-byte base sequence, the prefix variant must be strictly smaller than the standalone encoding when available. Otherwise it must fit within seven eighths of the original. A snapshot, stream change, split, translation or invalidated base removes that dependency. Reattach starts independently. A mismatched encoded base is a protocol error.

### Raster damage and wire format

1. Attach, resize without a valid base, resync and video repair need complete pixels. Damage requires no commits outstanding and the last ACK matching the surface's raster base sequence. Returning to the original dimensions after a resize does not revive that sequence.
2. Start with the damage bounding box. On immediate updates `select_damage` can compare against previous pixels, drop unchanged regions, crop borders and merge rectangles when the gap costs no more than extra tile headers. Use the resulting plan only if cheaper for this viewer's tile size. An unchanged image can still advance by commit.
3. For eligible Linux Unix peers, `replay_shm` tries a sealed memfd when selected RGBA damage totals at least 256 KiB. It requires raw FD passing, same UID, `SHM` and `SHM_REPLAY`, applicable grants and no remote hint. Budgets charge the full canvas even for small rectangles. Up to two snapshots and 64 MiB per viewer, 256 MiB server-wide, plus a work limit. Release retires storage. If unavailable, send inline tiles.
4. Inline replay starts with raw RGBA8. Under remote Zstd policy try level 1 at 4,096 pixel bytes and keep at least 12.5% savings. A region cropped from at least 1,024 pixels to fewer than 1,024 with room for a 1,024-pixel tile can use a 64-byte minimum. This rule belongs to replay, independent of upload compression.
5. Minor 2 VIEWER and SPECTATOR peers can negotiate `RGB8_REPLAY` with `REMOTE_REPLAY` and `RASTER_TILE`. When there is no acknowledged base or outstanding commit, and every alpha is 255, raw RGB8 wins only if strictly smaller than the best RGBA representation. The server reuses Zstd scratch or allocates RGB8 scratch separately, keeping RGBA if allocation fails. The viewer restores opaque alpha. This can help initial images and exact repairs. Ordinary damage retains RGBA.

## Optional remote H.264

H.264 travels on the existing connection alongside draw commands, control and input. Only the chosen raster stream becomes lossy. The server keeps exact RGBA for other attachments and recovery. No FFmpeg process captures a desktop or opens a separate network port.

### Entry, presentation and recovery

Trace `inspect_video_frame`, `video_pressure_motion`, `begin_video`, `video_deadline` and the ACK handlers in the [server](../server/n2t_server.c), then the [SDL event loop](../gui/main.c).

1. **Start exact.** Linux native writable remote SDL offers `H264` when its sibling helper is available. The Linux server checks its own helper, minor 2, VIEWER role, `REMOTE_REPLAY` and `RASTER_TILE`. Availability checks the executable. Codec initialization happens later. Only the visible active writer with input rights on a non-private surface qualifies. Spectators, previews and inactive writers stay exact.
2. **Detect sustained motion.** Require a previous pixel image, raster without retained draws, even dimensions at most 4,096 per side and area between 128 × 96 and 4,096 × 2,160 pixels inclusive. Compare RGB at the centers of a 16 × 16 grid. Broad motion requires at least 96 changed samples on three consecutive qualifying updates less than 350 ms apart. Partial motion requires at least 24 changed samples on four consecutive qualifying updates less than 350 ms apart, admitting sustained regional animation while keeping single row text or cursor edits exact. A full repaint alone proves nothing.
3. **Check pressure.** The last two qualifying producer updates must each encounter unfinished exact replay, a full credit or server window, or at least 256 KiB queued with a commit outstanding. Refills do not count. Credit must be enabled. Pending desktop work and GPU repair gate entry. The server allows four simultaneous encoders and checks full opacity. Fast exact replay stays exact.
4. **Encode and queue.** The first independent frame can encode while exact output drains. The helper takes a copy of the committed image. The server waits for prior replay and ACKs before taking the result. It checks freshness, credit, payload including 28 bytes of frame fields, and a 1 MiB queue allowance including 4 KiB headroom. It sends `H264_FRAME` and a matching commit. Base zero identifies an independent IDR with parameter sets. Predictions require the same stream and acknowledged reference at send time. Production bounds a prediction chain with a 60-frame GOP limit.
5. **Decode and present.** SDL validates the target, geometry and sequence, starts asynchronous decode on receipt and waits for both pixels and matching commit. It uploads and presents before sending `FRAME_ACK`. This measures completion of the presentation call. Physical scanout can occur later. One video commit per view can await ACK. Later changes coalesce. Normally the next prediction starts after ACK. A stream or generation change invalidates decoder history.
6. **Return to exact.** Loss of eligibility, narrow changes below 24 samples, idle motion, invalid references, timeout or codec trouble stop video. Prediction stages have a 350 ms deadline. Independent encode and ACK stages each allow up to one second while motion continues, bounded by 350 ms since the latest qualifying update. A timeout cannot manufacture viewer credit. Outstanding output can still delay repair. The server invalidates the lossy base and schedules a full exact snapshot even when the producer has stopped changing. Only a valid exact ACK can seed later damage.
7. **Handle failure.** On decode or presentation failure SDL discards the candidate and reports `H264_FAILED` with stream, sequence and dimensions instead of ACK. The server checks the outstanding frame, frees its credit and backs off. A retry requires repair ACK, at least three seconds from failure and fresh qualifying motion and pressure. A second such failure disables video for that view. Encoder completion errors or packets exceeding the payload limit can disable it immediately. Other resource failures can back off for three seconds. A broken SSH connection uses [session recovery](guide.md#ssh-connections-and-recovery) and fresh negotiation.

### Helper boundary and format selection

[libn2t](../libn2t/n2t_video.c) resolves a regular executable named `n2t-video` beside the running executable via /proc. It checks the containing directory and file for root or effective-user ownership and rejects group or world write access and helper symlinks. It needs default SIGCHLD handling. The child runs the pinned executable with standard streams redirected to /dev/null, a private sequenced-packet socket and a size-sealed writable memfd. Other descriptors are closed. Only the explicit packed-input opt-in passes through the otherwise empty environment. The parent enforces a three-second job deadline independently of server replay deadlines. Process separation contains codec failures but provides no separate user identity. Keep binaries and libraries trusted.

The [helper](../video/main.c) tries NVIDIA, VA-API and software independently at each end. A fresh decoder needs an independent frame. A missing prediction reference cannot be recreated by switching devices. Default NVIDIA and software encoding use CPU-converted YUV420P, VA-API uses NV12. Hardware decode still downloads to host memory.

SDL advertises supported NV12 and IYUV textures to its local helper through a tagged request in shared memory. The helper can return a tagged matching 4:2:0 buffer with BT.601 or BT.709 limited or full range metadata, defaulting an unspecified matrix to BT.601 and unspecified range to limited (full for YUVJ420P). The parent validates requested format, colorspace and byte count. Other supported formats and legacy replies use RGBA. Unsupported matrix or range metadata fails decoding and triggers exact repair. This private exchange does not change the H.264 wire format. Exact repair restores RGBA.

## Build, deployment and diagnostics

* Ordinary programs and source fallback require no video libraries. For optional video on native glibc Linux, install shared libavcodec, libavutil and libswscale development files with H.264 decoding and libx264 encoding, then run `make programs n2t-video` on both hosts. Keep regular helper copies alongside server and GUI, including the staged SDL plugin. Use a fresh build tree for plain comparisons. A previously staged sibling can still be discovered.
* For private binary archives set `N2T_VIDEO=1` during packaging and rebuild both archives and launcher together. The measured glibc floor can rise. Source fallback omits video. Host drivers, kernel support for helper process and memory operations, and a compatible runtime still matter. Review codec licensing and source obligations before distribution. See [helper packaging](../video/README.md) and [guide prerequisites](guide.md#packaging-a-precompiled-app).
* **Ctrl+Shift+F** reports the displayed path for the selected large surface, source size, renderer, presentation rate and ping. H.264 includes upload format and decoder. Local SHM describes viewer delivery. To identify producer capture, check the [logs on the app host](guide.md#logs-and-crash-reports). Look for `GPU transfer` and `GPU link active` or enable `N2T_GPU_TRACE=1` for link timing.
* Set `N2T_VIDEO_TRACE=1` on the relevant server and viewer processes before launch to follow stream, sequence, IDR/P base, exact repair and backend. `N2T_VIDEO_STAGES=1` adds monotonic timestamps for encode, encoded, queued, decode, decoded, upload, uploaded, presented, ack and acked events and encoder input format. Wayland also logs input dispatch, flush, damage and render timing. Match stream and sequence across hosts. Subtract timestamps only within the same clock domain. SSH client settings do not automatically configure a running destination server.
* If motion remains exact, check visibility, writer focus, dimensions, opacity and pressure before blaming a driver. Check both helper locations and permissions. `make test-video` exercises helper paths on a prepared build. Successful fallback alone does not establish hardware acceleration.

### Trace a remote X11 window

Use the updated native CLI and SDL viewer. On the app host, use a fresh manager and server. Check `n2t server status` first. Starting an already running service keeps its old environment. Avoid stopping active sessions.

```sh
N2T_VIDEO_TRACE=1 n2t server start
tail -n 0 -F "${XDG_STATE_HOME:-$HOME/.local/state}/n2t/n2t.log" | grep --line-buffered -E 'n2t-(select|video) '
```

From a local terminal, replace `dev` and the player command as needed. Play a moving scene in the focused window.

```sh
N2T_VIDEO_TRACE=1 n2t --host dev x11 -- vlc movie.mp4 2>viewer.trace
# In another local terminal
tail -F viewer.trace
```

The foreground viewer inherits CLI stderr. The destination manager captures server stderr as `daemon STDERR` in its own log, sometimes combining records with escaped newlines. Search anywhere on the line. Keep logs private.

Look for `n2t-select` on both hosts. `offered=1 accepted=1` confirms H.264 negotiation. On the server, `writer=1` marks a focused raster update for an active writer, while `eligible` and `reason` separate ineligible frames (`not_writer`, `no_rgba`, `draw`, `odd_size`, `too_small`, `too_large`, `no_base`) from eligible motion classes (`narrow`, `partial`, `broad`) alongside `changed`, `size`, `queue` and `age`. The `age` field in `n2t-select` reports milliseconds since the oldest outstanding commit or unfinished replay began. It is diagnostic only. Broad motion needs `motion` of 3, partial motion needs 4, and both require `blocked` of 2. With no active encoder, check `pressure` and `prepare` for the start decision. Exact replay can keep up even during sustained motion. Confirm actual delivery with `n2t-video encode` and matching `present` records.

### Experiments and historical results

Leave tuning variables unset for default behavior. `N2T_VIDEO_DECODER=vaapi` or `software` changes the first decoder tried only at 1920 × 1080. `N2T_NVENC_RGB=1` experiments with packed input and can fall back to conventional conversion. Server `N2T_VIDEO_OVERLAP=1` tries starting a warm prediction after half a previous ACK interval. `adaptive` estimates ACK time minus encode time and `early` subtracts another 2 ms, floored at zero. The [timed experiment](remote-game-benchmark.md#timed-adaptive-wake) wakes at the adaptive deadline without waiting for another commit. These modes can overlap computation with an outstanding prediction under favorable queue and timing conditions. They do not authorize a second unacknowledged video commit.

The [remote game decision record](remote-game-streaming.md) includes older baselines, prototypes and proposals. Read the [benchmark notes](remote-game-benchmark.md) for what each experiment measures. Synthetic transport windows, alternative transports and prototype frame rates do not describe production defaults or guarantee end-to-end performance.
