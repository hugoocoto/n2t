#import "@preview/wired-ieee:1.0.1": ieee

// IEEE's report entry omits editors of authored RFCs.
#show bibliography: it => {
  show "T. Ylonen": "T. Ylonen, C. Lonvick, Ed."
  show "Y. Collet and M. Kucherawy": "Y. Collet, M. Kucherawy, Ed."
  show "CSL-93–2": "CSL-93-2"
  it
}
#let fixed(value, places) = {
  let parts = str(calc.round(value, digits: places)).split(".")
  let fraction = parts.at(1, default: "")
  parts.first() + "." + fraction + "0" * (places - fraction.len())
}
#let pathbench = json("bench-results/pathbench.json")
#let path-case(build, profile) = pathbench.results.at(build).profiles.at(profile)
#let path-bytes(case, direction) = case.raster.total_bytes.at(direction) / case.raster.samples
#let baseline-shaped = path-case("baseline", "shaped")
#let damage-shaped = path-case("new", "shaped")
#let shaped-p50 = [#fixed(baseline-shaped.raster.p50_ms, 2) to #fixed(damage-shaped.raster.p50_ms, 2) ms]
#let baseline-egress = path-bytes(baseline-shaped, "server_to_viewer")
#let damage-egress = path-bytes(damage-shaped, "server_to_viewer")

#show: ieee.with(
  title: [Persistent, Shared Graphical Sessions in n2t],
  authors: ((name: "n2t project"),),
  abstract: [A user can leave a graphical application running on one machine and return from another. In n2t, the application keeps working while a server holds its latest display in memory. A new viewer receives the whole image. Once the viewer confirms which image it has, the server can send only changed pixels. In a headless test with simulated network delay, this reduced median time from input to a reconstructed frame from #shaped-p50. Every frame matched the reference. The test excluded screen presentation and used one run per configuration.],
  index-terms: ("remote display", "composition", "thin clients", "session sharing"),
  bibliography: bibliography("refs.bib", style: "ieee"),
  lang: "en")
#let node(body, fill: rgb("#edf2f6")) = block(
  width: 100%, height: 25pt, radius: 3pt, fill: fill,
  stroke: 0.6pt + rgb("#526478"), align(center + horizon, body))
#let diagram(body, caption) = figure(
  block(width: 100%, text(size: 8.5pt, font: "TeX Gyre Heros", body)),
  kind: image, caption: caption)
#let repo(path, body) = link("https://github.com/hugoocoto/n2t/blob/main/" + path, body)
#let result-table(columns, alignment, header, cells) = table(
  columns: columns, align: alignment, stroke: none, inset: (x: 2.5pt, y: 3pt),
  fill: (_, y) => if y == 0 { luma(222) } else if calc.odd(y) { luma(245) },
  table.header(..header), ..cells)
= Introduction
Suppose you detach from a shell on a laptop while a build runs on a remote host. When you attach from another computer, the same shell shows the latest output. Other viewers can watch throughout. The host keeps two things alive independently of your window: the application process and a copy of what it last displayed.

A *producer* is the plugin that supplies this display. A terminal sends cells and drawing commands. A PDF reader can send rectangles of pixels. The server combines these surfaces for each viewer and routes authorized input back to the producer (@overview).

#diagram(grid(columns: (1fr, 1fr), gutter: 5pt, align: center,
  grid.cell(colspan: 2, [*Machine A · Destination host*]),
  node([Application + plugin \ Live shell, editor or game]),
  node([Supervisor \ Lifetime and viewer leases]),
  [↑ Input  ·  ↓ Display updates], [↓ Session management],
  grid.cell(colspan: 2, node([*n2t server* · Latest commands and pixels in memory], fill: rgb("#dce8f1"))),
  grid.cell(colspan: 2, [↑ Input and acknowledgments   ·   ↓ Frames via SSH bridge]),
  grid.cell(colspan: 2, node([*Machine B · SDL viewer* \ Keyboard, pointer and screen], fill: rgb("#e0f2ec"))),
  grid.cell(colspan: 2, [Detach B  →  A keeps running  →  Attach from B or C]),
  grid.cell(colspan: 2, node([*New viewer* · Receive a snapshot of the live session])),
), [A managed SSH session. A confirmed detach pins the writable app. Another viewer can join without replaying old input. Local sessions put both roles on one machine.]) <overview>

The key question is when the server can safely send less than a full image. We trace one update and its recovery path, then measure traffic on both sides of the server (@path-evaluation). Later tests follow input through rendering, where presentation can hide transport gains.
= Related Work
X separates applications and display services. LBX optimizes and compresses X traffic on slow links @x @lbx. Pike’s 8½ and Rio expose window services through per-process namespaces @eight @plan @rio. n2t requires application integration. Producers batch asynchronous updates with explicit commits to embedded surfaces, using typed messages accessible to browsers over WebSocket.

VNC’s RFB coalesces changes between valid framebuffers into individually encoded rectangles on viewer request @vnc @rfb. THINC intercepts driver operations and pushes low-level commands with nonblocking, shortest-remaining-size-first scheduling. It reported up to a 4.8-fold speedup in its WAN web comparison @thinc. In n2t, plugins send terminal cells or report raster changes. Viewer credit controls server push.

Lai and Nieh found latency often dominated bandwidth on Internet2. A 66 ms request wait ruled out 24 fps on their VNC video path @lai-wan. Yang et al. found eager push helped video and forced compression slowed one system on fast links @yang-display. We therefore separate cadence, bytes and CPU by leg. Wayland and Waypipe exchange typed objects and buffers and support proxying existing clients @wayland @waypipe. Mosh synchronizes terminal state with local echo @mosh.
= Architecture and Design
== Server and Wire Protocol
The core and SDK use GNU C11 for direct buffer control and access to SDL3, Ghostty VT and CEF. Plugins run in separate processes and can use other languages or machines. This flexibility costs encoding, transport and process management. The #repo("tests/test_thirdparty.c", [vendor smoke test]) covers bundled `flag.h` (CLI), `conf.h` (Lua), `cum.h` (arrays) and `fstr.h` (fuzzy search). Release validation targets Linux with native libraries and Unix process interfaces.

*Framing.* The #repo("docs/rfc/n2t-protocol.typ", [protocol draft]) adds per-viewer desktop composition, routed input, draw prefixes and local raster replay in 1.2 to 1.1’s catalog and session operations. A packed 12-byte little-endian header carries a 32-bit payload length, 16-bit opcode and flags fields, and 32-bit target ID. The server assigns session and surface IDs. Explicit lengths support validation and command iteration without aligned struct casts. Binary fields allow borrowed slices valid within the receive buffer’s lifetime.

The #repo("protocol/n2t.json", [schema]) defines layouts, opcodes and capabilities. The #repo("tools/n2t-gen", [generator]) produces checked-in C, Lua and Zig codecs. Forgoing a general serializer and its tools leaves compatibility, dispatch and validation to n2t. Wire changes require schema edits, regenerated bindings, behavioral and interoperability updates to the #repo("docs/rfc/n2t-protocol.typ", [RFC]), implementation in #repo("server/n2t_server.c", [the server]) and checks in #repo("protocol/tests/check.sh", [`protocol/tests/check.sh`]). The #repo("libn2t/n2t_frame.c", [framer]) handles partial I/O. The draw iterator checks nested clips. #repo("tests/test_protocol.c", [Codec]) and #repo("tests/test_framing.c", [framing]) tests cover formats, lengths and invalid commands.

*Negotiation.* After transport setup and any authentication, `HELLO` and `HELLO_ACK` require matching major versions and select the lower minor and intersecting capabilities. The server queues its ACK and `CAPABILITIES` together. The #repo("libn2t/n2t_client.c", [Client SDK]) checks the echoed role and granted mask (possibly a subset), then flushes that mask and its payload limit while awaiting server capabilities. It validates these before synchronous return. Both peers enforce the smaller payload limit, capped at 16 MiB. The server gates requests on the echo and times out incomplete setup. Stream order needs no further reply. Pathbench adds a PING/PONG readiness barrier. See #repo("tests/test_client_sdk.c", [SDK tests]) and #repo("tests/test_server.c", [server tests]).

*Atomicity.* On `FRAME_COMMIT`, the #repo("server/n2t_scene.c", [scene]) replaces changed layers on one surface, concatenating that commit’s draw lists. Private staging preserves untouched pixels and hides failed decodes. A full-width first write need only copy rows outside its band. Independent surface sequences let compositions mix commits. The in-memory #repo("server/n2t_session.c", [session store]) keeps the latest state for reattachment without redraw, per-frame requests or unbounded history. Producer disconnection removes its surfaces. #repo("tests/test_scene_session.c", [scene tests]) cover detach, replay, sequences and atomicity.
#diagram(grid(columns: (1fr, 1fr), gutter: 5pt, align: center,
  grid.cell(colspan: 2, node([*1*  Viewer sends key → Server routes it → App updates])),
  grid.cell(colspan: 2, [↓ Producer sends commands or pixels and commits frame 7]),
  grid.cell(colspan: 2, node([*2*  Server saves frame 7 → Viewer applies it], fill: rgb("#dce8f1"))),
  grid.cell(colspan: 2, [↓ Can the server use frame 7 as the base for frame 8?]),
  node([*Yes* · ACK 7 received \ No other frame in flight], fill: rgb("#e0f2ec")),
  node([*No* · Missing ACK, resize \ or viewer reconnect], fill: rgb("#faecd9")),
  [↓ Send changed pixels], [↓ Send full snapshot],
  grid.cell(colspan: 2, node([*3*  Viewer applies frame 8 → Sends ACK 8 to server])),
), [Lossless replay resumes when credit is available. The left branch requires unchanged geometry. For exact replay, the SDL viewer acknowledges the frame before presentation. After a stall the snapshot may skip ahead to a newer commit.]) <commit-path>
*Fan-out.* The #repo("server/n2t_server.c", [server]) multiplexes nonblocking peers in one `poll` loop and tries output after dispatch, including cross-peer replies. Each commit scans clients and serializes per attachment within peer limits. Independent queues share CPU. Per-surface ACKs grant credit within a 64-entry sent window. Ordinary owners get no `FRAME_ACK`. For authorized private desktop UI, the server forwards validated ACKs with the producer’s surface ID replacing the output-local stream ID. The #repo("gui/main.c", [SDL viewer]) ACKs exact commits as it applies them, before presentation. For visible H.264 frames it waits for successful presentation. Minimized or zero-sized windows can ACK after upload without presenting.

The output high-water mark is 1 MiB. Compressed remote spectators yield between tiles at a smaller 256 KiB replay budget. Each output buffer caps at 128 MiB. Stalled viewers can skip commits and recover by snapshot. Paused replays share immutable versions, keeping old pixels alive for coherent tiles and commits. #repo("tests/test_server.c", [Server integration tests]) check replay, credit, ACK validation, recovery after exhaustion and paused pixels across replacement.

*Damage selection.* Sending only changed pixels (“damage”) requires a known base image (@commit-path), as in RFB @rfb. A joining viewer receives composition, commands and a full raster when present. Replay uses RGBA8 by default. With negotiated `RGB8_REPLAY`, opaque full-replay tiles can use RGB8 and the viewer restores alpha 255. The server sends damage only if the viewer acknowledged the preceding commit and no frames remain outstanding. Missing or stale ACKs, skipped updates and invalidation on resize force snapshots. The server remembers up to 64 prior surface extents to identify stale tiles and SHM damage after shrink (B5). This history survives stale-only commits until a commit publishes raster pixels for the current geometry or the server explicitly discards pending updates. Retired SHM buffer metadata expires on every successful commit or explicit discard.

The scene records overall bounds for deferred delivery and up to eight rectangles covering tile and SHM writes. At the eight-region limit it considers merging an earlier pair for a distant write. For eligible viewers it compares regions of 1,024 to 65,536 pixels against the old raster once per commit, sharing trimmed bounds. This avoids overhead on small writes and long scans on large ones. Immediate replay merges nearby rectangles at no extra byte cost and uses multiple regions only if cheaper than one box including raw headers at that viewer’s tile limit.

*Scheduling.* Bulk tiles can precede keys in stream order @thinc @yang-display. To bound hidden decode work the server yields between messages at 4 MiB estimated raster work per client turn, charging at least one full image for the first write over a retained raster. It tries eligible writes before refilling replays. A paused replay saving at least half its budget per call waits for writes through that batch. An extra scan and possible idle time limit encoding ahead of input. Burst tests check key progress on plain, encrypted and WebSocket streams without guaranteeing latency @thinc.

For Overview, #repo("server/n2t_server.c", [the server]) adapts Salsify’s use of delivery feedback @salsify. It estimates each viewer’s drain time by multiplying the last interval per acknowledged frame by the outstanding count. With frames in flight, an estimate or ACK gap above 500 ms defers eligible previews for up to 500 ms. New commits replace pending state without moving the deadline. Each preview has at most one frame outstanding. The delay applies only to that viewer’s previews. Foreground typing, writer and spectator frames and other viewers proceed independently.
== Transports, Compression and Security
The #repo("libn2t/n2t_transport.c", [transport interface]) separates framing from sockets and pipes. Over Unix, producers pass shared memory (SHM) via `SCM_RIGHTS` @unix and hold dirty rectangles until `SHM_RELEASE`. The server copies dirty rows directly into its raster, saving socket bytes. The #repo("server/n2t_server.c", [server]) requires matching effective server UID via `SO_PEERCRED` (Linux, OpenBSD) or `getpeereid()` (macOS, FreeBSD, NetBSD, DragonFly). Lookup failure denies access. Unsupported platforms fail compilation. Tests ran on Linux with mocked compilation elsewhere.

*Local discovery.* The server, SDK, GUI, bridge and CLI share #repo("libn2t/n2t_transport.c", [`n2t_default_socket_path()`]). Use `n2t.sock` under `XDG_RUNTIME_DIR`, then on macOS under `TMPDIR` if needed, falling back to `/tmp/n2t-<uid>.sock`. Paths exceeding `sun_path` capacity fail. LuaSocket cannot verify peer credentials, so Lua skips the shared fallback. Set `XDG_RUNTIME_DIR` for both endpoints to a private directory owned by the user (mode `0700`) or pass a trusted path to `connect_unix(path)`.

*Local replay.* With `N2T_CAP_SHM_REPLAY` and `SHM`, the server can copy at least 256 KiB of selected updates into a separate sealed `memfd` for a same-UID direct Unix viewer. Only damaged rectangles in the tightly packed RGBA8 image are meaningful. `SHM_RELEASE` retires the snapshot independently of frame credit. Full extents count toward two buffers and 64 MiB per viewer and 256 MiB server-wide. Lossless replay uses inline tiles for smaller updates, exhausted budgets and remote paths (TCP, SSH and WebSocket). Eligible remote viewers can negotiate H.264.

*Remote access.* The SDK opens a non-PTY SSH subprocess to `n2t bridge` @ssh, relaying bytes to Unix sockets under the bridge account and leaving remote admission to SSH login rules. The GUI offers `REMOTE_REPLAY` on nonlocal paths for compression through the bridge. SSH flow control can delay keys behind bulk traffic @ssh. On Linux, during close or failed setup the SDK polls the child process descriptor when available, reaps via `waitpid` and skips extra sleep after SIGKILL @pidfd. Transport tests mock close and escalation.

Alongside plain TCP, optional encrypted TCP authenticates a fixed-size reply before sending ChaCha20-Poly1305 records. Its custom libsodium handshake uses static and ephemeral keys, a pinned server key and configured pre-shared key. The native GUI omits SDK crypto options. The WASM #repo("gui/wasm/README.md", [WebSocket adapter and loader]) carry binary n2t messages @ws with documented HTTPS proxy TLS termination. The server accepts requested roles and checks ownership and read-only restrictions. Admission requires a trusted boundary. See #repo("tests/test_crypto_ws.c", [Crypto and WebSocket tests]). Independent QUIC streams would need explicit cross-stream commit ordering @quic.

*Connection setup.* Both TCP ends disable Nagle with `TCP_NODELAY` @tcp. After synchronous resolution the native SDK allows ten seconds for dialing, separate from protocol setup. Refusal advances immediately. After 250 ms of silence another socket can try the other family or another same-family address. With both slots busy, the oldest eligible attempt can yield after two seconds if its family has a successor and replacement leaves at least 250 ms. This preserves each family’s last chance but risks losing slow successes. Only the winner continues. Lower-level asynchronous connect retains its descriptor on deferred failure. #repo("tests/test_client_sdk.c", [Wrapped socket tests]) simulate refusals, stalls and deadlines, establishing order under controlled readiness. Resolution and selection can still delay Internet setup.

The C SDK peeks at bounded HTTP upgrade chunks (`recv`, `MSG_PEEK`), polls on would-block, finds split terminators, consumes only HTTP and verifies WebSocket acceptance @ws. Coalesced fragments remain readable (`POLLIN` on `n2t_client_fd`). Reassembly requires exactly one n2t frame per binary message. The #repo("tests/test_client_sdk.c", [SDK regression test]) splits the terminator, appends a fragment and checks external readability before continuation.

*Duplex I/O.* Draining output delays keys, while prioritizing input can starve replies. SDK `step` offers up to 16 KiB per write during input and 128 KiB after a would-block read, probing again on progress. It may group eight short reads before bulk writes and offers writes on complete frames even under continuous input. Explicit flush and final half-close writes differ. Tests inject input after empty probes, fragment pipe reads, block writes and check descriptor order. Limits bound attempts only. Callers drive I/O.

*Pixels.* Raw tiles save codec work. The SDK falls back to raw unless the requested lossless codec (LZ4 blocks or Zstd frames) is negotiated and shrinks the tile @lz4 @zstd. The server bounds decoding, checks size against layout and selects a codec per viewer tile after damage selection and row packing, independently of ingress codec or SHM. See #repo("libn2t/n2t_compress.c", [Codec helpers]), #repo("tests/test_framing.c", [codec tests]) and #repo("tests/test_transport.c", [transport tests]) for codecs and descriptor passing.

*Commands.* Older readers reject compressed draw flags. Viewers and spectators need `DRAW_LIST`, `ZSTD` and `DRAW_ZSTD` plus nonlocal transport or remote replay via a local bridge. To cover compact terminal and UI updates, we lowered #repo("server/n2t_server.c", [the server's]) level-1 Zstd threshold from 4,096 to 512 bytes per unsplit payload. Output including a four-byte size prefix must fit seven eighths of input (12.5% saving). The native SDK checks negotiated limits, single frame, decoded size and inner length before delivering ordinary commands, preserving app and producer interfaces. Immediate broadcasts share one temporary encoding attempt across independent queues, limits and credits. Late joins and deferred replays start from raw commands.

*Draw prefixes.* The remote GUI can offer `N2T_CAP_ZSTD_PREFIX` with `N2T_ZSTD_PREFIX=1`. Level-1 Zstd uses the connection’s last decoded, unsplit `DRAW_LIST` as a raw prefix only after an exact ACK on the same surface and attachment. The delta must beat standalone delivery including eight extra bytes for the base sequence. Resize, reconnect, snapshots and uncertain state use independent lists. The server retains the full commands.
== Sessions, Tabs and Pickers
*Current desktop.* M5–M6 completed the #repo("docs/product.md", [desktop migration]). Standard SDL viewers default to Protocol 1.2 desktop output. The destination runs replaceable `n2t-commands --route`, `n2t-picker` and `n2t-tabs` plugins. The older CLI coordinator remains available for compatibility.

The #repo("tools/cli/native/command.cpp", [native CLI]) contacts a #repo("tools/cli/native/manager.cpp", [supervisor]) via private Unix socket. Managed destinations negotiate lifecycle and viewer leases. The #repo("tools/cli/native/destination.cpp", [destination]) gives the selected app a scoped connection. With standalone listeners the legacy supervisor tracks processes and viewer tokens. Either way the server owns surfaces, replay and routing.

*Lifetime.* Explicit names pin sessions by default. Remote apps, Neovim and whiteboard default to persistent, other unnamed local bundled apps to temporary. Independent apps set defaults and launch flags override them. Folder-generated names respect `term` defaults (temporary locally, persistent over SSH). Reuse preserves pin state.
#diagram(grid(columns: (1fr, 1fr), gutter: 5pt, align: center,
  grid.cell(colspan: 2, node([*Last viewer leaves* · Read-only viewers count too])),
  [↓ Pinned or detached], [↓ Temporary app],
  node([*Keep running* \ No expiry], fill: rgb("#e0f2ec")),
  node([Normal close → Stop now \ Viewer lost → Start timer], fill: rgb("#faecd9")),
  [↓ Reattach at any time], [↓ During grace only],
  grid.cell(colspan: 2, node([*Resume* · Cancel any timer and replay current state])),
), [A confirmed detach pins a writable app. After unexpected loss the default grace period is 30 seconds. If the timer expires, the temporary app stops and live work is lost.]) <lifetime>

The supervisor applies @lifetime while the server and producer remain alive. Overview previews do not count as viewers. Set the grace period with `--timeout`. The command `n2t list` shows remaining seconds (`expires_in` in JSON). Restoring work after a restart requires application-specific checkpoints.

*SSH.* With `--host`, JSON requests reach the remote CLI and local supervisor over SSH for destination-side launch. Managed viewers open a separate channel via `n2t _view KEY` to select a scoped bridge endpoint. Direct viewers use `n2t bridge`. Both use `BatchMode=yes` and can share one authenticated OpenSSH transport. Losing it affects both channels. Automatic fallback needs fresh noninteractive credentials.

The #repo("tools/cli/native/connect.cpp", [`n2t connect` command]) accepts only a validated `user@host` line from a #repo("plugins/connect/main.c", [local SDL dialog]). Both fields require ASCII validation with errors visible for correction. OpenSSH invokes the same executable via `SSH_ASKPASS` for fingerprint inspection and explicit confirmation. Masked passphrases have no such ASCII restriction. Passwords and passphrases go directly by pipe to OpenSSH, bypassing supervisor and display protocol. The command opens a private control socket and starts the remote picker. Batch channels share it only for exact destination matches. Exit closes the master and removes its temporary directory.

*Recovery.* To avoid repeating unseen commands on reported bridge loss, the #repo("gui/main.c", [viewer]) drops client, scene and queued input, keeps the window and retries on a cancellable worker. The #repo("tools/cli/native/tabs.cpp", [coordinator]) holds the lease and checks fresh session ID, wire name, program and launch ID because replacements may reuse names and IDs. Recovery preserves spectator mode and never launches apps.

Retries wait 250, 500, 1,000 and 2,000 ms with five seconds each through first surface configuration. Two stable seconds reset the budget. Close or detach cancels recovery. Failed release RPCs leave token and reason in private #repo("tools/cli/native/manager.cpp", [CLI]) storage for a later command to that host. Cleanup needs surviving client runtime and supervisor.

*Legacy tabs.* Version 0.2’s supervisor and SDL window replaced terminal-specific multiplexing. The #repo("tools/cli/native/tabs.cpp", [CLI coordinator]) manages membership and leases per named app. Background apps run and accept other viewers. Only the active app has a display connection from this window. Switching clears scene and input, reconnects and replays in place, trading setup time for fewer subscriptions.

An inherited Unix packet socket carries GUI actions and switches. Child CLIs transfer sessions via a private window socket. Existing tabs gain selection. Different hosts and read-only attachments open separate windows. The #repo("tools/cli/native/manager.cpp", [local RPC client and supervisor]) share a C++17 binary with one JSON request per connection. The supervisor watches local viewer connections for loss. Transfers pass open descriptors so hidden leases survive launcher exit.

*Origin.* The SDL desktop title tracks tab selection and session renames, showing `<session>` locally or `<session> @ <host>` over SSH. Following Qubes @qubes-gui, the local viewer reserves a 20 px bar outside the scene for connection origin and read-only status. Destination plugins use `N2T_DESKTOP_ORIGIN` for host badges and mark read-only views with `[RO]` in tabs and Overview. Only the local bar provides a trusted origin cue.

The native GUI handles rendering, input and #repo("libn2t/n2t_keys.h", [default leader bindings]). Ctrl+Space gives three seconds to open a terminal or picker, cycle or select tabs, change persistence or detach the group. The prefix leaves title and strip unchanged. Commands precede app input (B1–B2). When space allows, background highlighting keeps labels constant in width without brackets. Close releases leases. Detach can save private runtime tab order for restoration from matching live pinned sessions.

Stop confirmation defaults to Cancel. An in-tab overlay replaces a blocking system dialog so SDL keeps processing events and frames. The #repo("tools/cli/native/tabs.cpp", [coordinator]) rejects stale wire names before stopping the app and can select a remaining tab. This local workflow uses session and surface messages supported by server and browser.

*Legacy picker.* Frozen v0.2 used Tk and optional Pycairo thumbnails. Reusing the SDL3 viewer unifies preview commands, tiles and composition and keeps the window and renderer on selection. The #repo("tools/cli/native/picker.cpp", [coordinator]) calls the #repo("tools/cli/native/command.cpp", [CLI dispatcher]) in process for `list`, launching, attaching, toggling and stopping. All picker tabs share CLI discovery, launch checks, trusted Lua configuration when present, SSH policy and tab management. Remote actions still use SSH.

The coordinator validates IDs, supplies forms for compact All and Running lists, groups Overview sessions and sends NUL-delimited fields over the tab socket. It checks returned actions and keys. F5 refreshes in place.

*Managed picker.* The #repo("plugins/picker/desktop.c", [desktop plugin]) builds rows from the session list and app catalog. The #repo("plugins/picker/picker_ui.inc", [picker UI]) combines labels and aliases into search keys. The #repo("plugins/picker/picker_core.c", [shared core]) uses #repo("thirdparty/fstr.h", [fstr]) to rank fuzzy matches. The plugin sends draw lists to the server for replay by the #repo("gui/n2t_gui_render.c", [SDL viewer]).

*Session Overview.* Leader then `o` opens cards grouped by window, saved tab groups and remaining sessions. `--tree` aliases `n2t picker --overview`. Arrows or `hjkl` navigate rows and cards. Enter selects or adds a tab.

Following Capsicum’s principle of least privilege @capsicum, an external Overview receives a `preview_only` grant for session listing, watching and preview views. A desktop-bound observer must match the output’s session scope exactly, including account-wide zero. Revoking either grant drops queued frames and pending SHM snapshots before any further preview bytes or descriptors can leave the server.

The #repo("plugins/picker/desktop.c", [managed picker]) requests a managed preview for each visible card and places each surface within its card in the desktop layout. Previews share the desktop output and receive no input. When a card disappears, the picker removes its placement before releasing its lease. The #repo("tests/native/picker.cpp", [pixel test]) checks half-size output against a scaled viewer capture.
== Rendering, Text Grid and Composition
Producers set geometry via positioned runs, cells, primitives and clips. The #repo("gui/n2t_gui_render.c", [SDL3 renderer]) caches SDL_ttf glyph textures. Fonts and rasterization may vary locally. Hybrid surfaces avoid centralizing all rendering or translating PDF and browser painting into commands. WebRender also separates display lists from painting @wr. Draw, raster and codec paths still allocate and copy.

*Composition.* SDL3 main callbacks share event and rendering structure across native and WASM viewers @sdl. One window composes a selected root and embedded children by parent-relative offsets, clips and stacking order. Separate windows delegate placement to the OS. Shared layout requires the server to reject cycles, hit-test visible surfaces front to back and translate pointer coordinates for owners. Focus follows participants and pointer presence follows surface attachments. Applications resolve concurrent edits.

Viewers can replay session trees or attach to and detach from individual surfaces. Spectators and read-only viewers cannot control input, resize or write the shared clipboard. Active-viewer sizing, componentwise minima across eligible viewers and fixed canvases trade reflow against clipping or wasted space. The GUI centers and fits fixed trees proportionally, maps pointers back and keeps tabs in window coordinates. Shrinking can hurt legibility without changing the grid.

*Input.* The GUI scales for local density, uses a configurable Gogh-derived palette and uploads staged texture changes. Focus gates clipboard sync. Following the EROS model of user gestures @eros-window, the viewer authorizes one paste per Ctrl+Shift+V press. The viewer checks that nonempty, NUL-free UTF-8 fits one input message. A focus, surface, modal or viewer change cancels pending authorization. The #repo("plugins/term/n2t_term.c", [terminal]) checks viewer and input epoch when supplied, keeps IME preedit separate and preserves bracketed paste mode. Physical HID transitions and repeats stay separate from committed UTF-8 for shortcuts. Local echo would need terminal prediction and correction @mosh. See #repo("gui/n2t_gui_input.c", [event mapper]), #repo("gui/main.c", [GUI]), #repo("tests/test_gui.c", [GUI tests]) and #repo("tests/test_pubsub_sharing.c", [sharing tests]).

SDL sends bare scancodes. Terminals also accept page 7 in the upper half of a 32-bit usage. Enter (`0x28` or `0x70028`) shares one #repo("plugins/term/vt_backend.c", [key lookup]). Masking all pages would create false shortcuts. Text cannot recover missing controls. #repo("tests/test_vt_backend.c", [encoder tests]) cover Enter, application cursors and page 9 rejection. The #repo("tests/test_term.c", [PTY test]) checks page-qualified Ctrl+C press, repeat and release. Synthetic encodings leave physical desktop shortcuts open (B1).

*Text replay.* SDL replaces its list on commit. Changed rows alone lost prior output. Terminal and Neovim send full visible grids on change (B3–B4), even for one-line edits, so late viewers need no history. Sparse replay would need retained cells or checkpoints and deltas. Tests cover retained rows, idle updates, reattachment and every fixture cell during live Neovim redraw.

*Grid geometry.* Terminal cells originally measured 10 × 20 pixels versus 8 × 16 for Neovim and immediate-mode controls. Inferring font size from row height fails for 29 px Iosevka NFM, which needs 37 px rows. Per-app faces also changed the strip on switches. The #repo("plugins/imgui/n2t_grid.h", [shared grid]) maps rows and columns to ordinary fills and runs. Zero-sized runs select the viewer font size and fit cached glyphs to terminal cells. Terminal and Neovim keep per-cell styling. Documents, browser pixels and freehand strokes retain independent coordinates.

The #repo("tools/cli/native/command.cpp", [CLI]) reads terminal settings per window including All and Running, adding Lua work before listing. It clears omitted inherited overrides so child windows can restore defaults. The #repo("contrib/foot.lua", [Foot profile]) separates measured dimensions from font files. The manager sends geometry even over SSH for PTY sizing, controls and pointer mapping. Font paths and pointer visibility stay local. When viewer fonts differ, the GUI preserves the shared canvas aspect ratio with nearest-neighbor scaling and maps pointer and scroll positions back to surface coordinates. The terminal enforces history limits and sends selection colors in cell commands.

For explicit regular faces the viewer seeks matching family bold. Synthetic bold widened 29 px Iosevka NFM M from 15 to 17 pixels before fitting it back into a 15-pixel cell. Dedicated bold preserves width. A #repo("tests/test_gui.c", [pixel comparison]) checks direct bold loading. The cursor defaults to foreground unless configured. Opaque blocks change cell background and contrast the character. Movement restores even unchanged rows. Translucent overlay measurements apply only to archived code.
== Plugins and Sandboxing
CLI and headless server share an entry point. The destination discovers and checks app executables before launch. The display host resolves its viewer independently. Negotiated desktops compose across sessions and route authorized input so viewers can share apps with independent navigation. Replaceable commands, picker and tabs use these interfaces. `n2t-commands` and `n2t-picker` require the prompt’s forwarded private `FRAME_ACK` before stop confirmation. The bundled local SDL workflow retains its coordinator, picker, strip and shortcuts.

- *Terminal and editor.* #repo("plugins/term/vt_backend.h", [The VT interface]) wraps the Zig-built Ghostty VT library pinned at `ebb2320` for the release. A PTY connects the plugin to the shell, while the plugin owns scrollback, cursor, selection, and clipboard integration. #repo("plugins/nvim/nvim_ui.c", [Neovim]) uses MessagePack RPC and `ext_linegrid` for a single grid. Session-scoped `cwd.changed` events connect producers through the #repo("server/n2t_pubsub.c", [broker]), avoiding direct coupling while requiring topic and payload agreement. See #repo("tests/test_vt_backend.c", [VT]) and #repo("tests/test_nvim.c", [editor tests]).
- *UI and composition.* #repo("plugins/imgui/n2t_ui.c", [The immediate-mode helper]) rebuilds commands from plugin-owned state and leaves retained visual output to the server. It avoids putting widget objects into the wire protocol. The #repo("examples/layout/layout_tree.c", [layout example]) manages split, tab, and floating placement. The #repo("plugins/picker/picker_core.c", [picker]) supplies fuzzy selection. See #repo("tests/test_ui.c", [UI]), #repo("tests/test_layout.c", [layout]), and #repo("tests/test_picker.c", [picker]).
- *Pixel producers.* #repo("plugins/image/main.c", [Image]) uses tiles or SHM for pan and zoom. #repo("plugins/pdf/pdf_core.c", [PDF]) uses Poppler/Cairo and compares output tiles, with polling-based live reload in the plugin. #repo("plugins/web/web_core.c", [Web]) tracks CEF paint damage in tiles and forwards input to the off-screen browser. This reuses mature source renderers at the cost of extra native dependencies. #repo("plugins/files/main.c", [Files]) reads directories on the plugin host. It sends draw commands for the tree and text previews and raster tiles for image previews. See #repo("tests/test_image.c", [image]), #repo("tests/test_pdf.c", [PDF]), #repo("tests/test_files.c", [files]), and #repo("tests/smoke_web.lua", [CEF smoke coverage]).
- *Wayland bridge.* #repo("plugins/wl/main.c", [`n2t-wl`]) implements a portable headless compositor in C11 without `wlroots`. It uses `wayland-server`, `wayland-protocols` (`xdg-shell` and `viewporter`), `xkbcommon` for keyboard input and `pixman-1` for composition. Each persistent tab has a private display. The bridge sends the bounds of accumulated damage via shared memory or compressed `RASTER_TILE` updates. It accepts `wl_shm` buffers and can read back DMA-BUFs on supported systems.
- *Shared drawing (B6).* #repo("plugins/board/board_core.c", [Whiteboard]) owns vector strokes for command replay. Negotiated `POINTER_SOURCE` separates overlapping pens and cancels each on departure or target loss. Scene, server and #repo("tests/test_board.c", [whiteboard]) tests cover resize races, interleaved drags, disconnect and focus loss. See #repo("tests/smoke_plugins.lua", [live plugin coverage]).

*Synchronized output.* The #repo("plugins/term/main.c", [terminal plugin]) queries Ghostty’s `DEC 2026` mode @dec-2026. Mode 2026 defers `FRAME_COMMIT` for at most 32 ms to avoid freezes, torn TUI redraws and redundant SSH commits. Reset or timeout bypasses input batching. After a normal commit the terminal immediately attempts a nonblocking flush.

*Visibility.* With `N2T_CAP_VISIBILITY`, the server reports whether any view presents a surface via `VISIBILITY_EVENT`. The independent `FOCUS_EVENT` still works with older peers. By default the Wayland and #repo("plugins/x11/main.c", [X11 bridges]) run at full rate while visible and focused, and at `bg_fps` (default 2 fps) when visible without focus, even when only a preview is visible. With no views, capture pauses. Steady-state DMA-BUF readbacks and X11 captures fall to zero. Wayland advertises `suspended` to `xdg_toplevel` clients from version 6. Reattachment triggers an immediate full refresh.

*Interactive pacing.* SDL coalesces adjacent undecorated blanks with matching opaque backgrounds. After input the native viewer can wait once for up to 1 ms for transport readiness when no frame awaits presentation. The focused Wayland bridge can send damage after input before its next scheduled frame. The X11 bridge switches RandR modes within the Xvfb screen bounds as the tab resizes.

*Browser.* After initial full paint, the #repo("plugins/web/web_core.c", [web plugin]) compares affected portions of 64 × 64 tiles against retained pixels, carries damage across paints and merges adjacent dirty tiles. Local comparisons reduce redundant uploads on broad CEF invalidations. The #repo("plugins/web/main.c", [plugin]) requests 60 frames/s from CEF when focused or unthrottled. Visible background pages default to 2 frames/s. Wheel input and focused commits each lower the network polling timeout from 10 ms to 2 ms for 250 ms, potentially increasing wakeups. The #repo("tests/smoke_web.lua", [loopback test]) checks SHM and tile pixels without physical timing.

The #repo("plugins/web/main.c", [web plugin]) takes a launch address or prompts before starting CEF. Image, PDF and Layout share that #repo("plugins/imgui/n2t_prompt.h", [input control]) for empty launches. Reusing the content surface preserves remote routing. Direct and managed launches default bare hosts to HTTPS only at startup and allow explicit HTTP for local development. Navigation checks every top-level CEF URL scheme.

*Isolation.* The #repo("libn2t/n2t_sandbox.h", [Landlock helper]) restricts `n2t-tabs`, `n2t-commands`, server-facing `n2t-picker`, `n2t-image` and `n2t-pdf` after startup connections open @landlock. It sets `PR_SET_NO_NEW_PRIVS` and selects filesystem, TCP, Unix socket and UDP restrictions by Linux Landlock ABI. Unsupported kernels skip confinement. File prompts initially permit reads, then tighten access after selection. Live reload retains read access to the watched PDF.
= Evaluation
P7.2, Pathbench (@path-evaluation), C SDK (@sdk-evaluation) and codec results predate v0.2’s supervisor, picker and tabs. Later tests cover several working revisions. The #repo("tools/bench/README.md", [current native suite]) uses a C++17 runner and generated protocol codecs. Its archive checks validate earlier results without rerunning the historical timing experiments. Matching viewers can share a one-frame lag. The #repo("tools/bench/native/p72.cpp", [P7.2 checks]) therefore compared archived hashes with regenerated rasters and terminal/editor replay using the archived font (`P72_TEXT=1`). #repo("tools/bench/native/pathbench.cpp", [Pathbench checks]) regenerated the seed and 120 measured raster hashes and recomputed summaries. Both audits reuse fixture code and preserve original timings.
== Display Representations (P7.2) <historical>
The historical P7.2 harness ran the real server and SDK viewer on one Linux Intel Core i5-12450H host at 640 × 432. Each case used three runs of 30 actions after setup and six warmups per run. To catch merged or discarded updates @slow, each action awaited a verified visual result. Separate transport invocations checked per-action RGBA hashes across modes and repeats per workload. Compilation checks the #repo("docs/paper/bench-results/p7.2-benchmark.json", [plain]) and #repo("docs/paper/bench-results/p7.2-ssh-benchmark.json", [SSH]) archives, which include raw samples and binary hashes @bench.

- `n2t-term` and Ghostty VT appended four lines to a full PTY viewport. Embedded Neovim replaced the first buffer line. Both compared commands against a near-server adapter rasterizing identical commands to full raw RGBA over n2t with the same SDL software renderer and font.
- One deterministic 64 × 64 patch compared Unix SHM against raw dirty tiles and emulated dirty against full Zstd uploads.

*Accounting.* Latency spans SDK input submission to complete viewer-memory frame. User and system CPU include post-timer hashing, server, viewer, producer, adapter and children. Peak RSS takes the maximum sampled sum, potentially double-counting shared pages. Both exclude harness and relay. Stream counts omit TCP/IP headers and local traffic. Plaintext includes framing and payload.

The relay imposed 40 ms RTT and 20 Mbit/s each way. OpenSSH used private pipes, temporary host key, authenticated client and forced `n2t-bridge`. The relay shaped ciphertext with SSH compression off. Counts exclude setup and teardown but channel control can cross boundaries. CPU and RSS include bridge and SSH endpoints. Concurrent suites shared one host. Scheduling and pipe buffers affect rates, preventing isolation of encryption cost.
#let runs = json("bench-results/p7.2-benchmark.json").runs
#let encrypted = json("bench-results/p7.2-ssh-benchmark.json").runs
#let runs = runs + encrypted
#for workload in ("terminal", "nvim", "raster") {
  let trials = runs.filter(r => r.workload == workload)
  let frames(r) = r.samples.map(s => s.rgba_fnv1a64)
  assert(trials.all(r => frames(r) == frames(trials.first())),
         message: "Inconsistent frame hashes for " + workload)
}
#let cases = (
  ("terminal", "local", "draw", "Term. draw"), ("terminal", "local", "framebuffer", "Term. full"),
  ("nvim", "local", "draw", "Nvim draw"), ("nvim", "local", "framebuffer", "Nvim full"),
  ("raster", "local", "dirty-raw", "Raster raw"), ("raster", "local", "shm", "Raster SHM"),
  ("terminal", "wan", "draw", "Term. draw"), ("terminal", "wan", "framebuffer", "Term. full"),
  ("nvim", "wan", "draw", "Nvim draw"), ("nvim", "wan", "framebuffer", "Nvim full"),
  ("raster", "wan", "dirty-zstd", "Raster dirty"), ("raster", "wan", "full-zstd", "Raster full"))
#let cases = cases + cases.filter(c => c.at(1) == "wan").map(
  c => (c.first(), "ssh-wan", c.at(2), c.last()))
#let case-runs(workload, link, mode) = runs.filter(
  r => r.workload == workload and r.link == link and r.mode == mode)
#let metrics = cases.map(((workload, link, mode, label)) => {
  let trials = case-runs(workload, link, mode)
  let times = trials.map(r => r.samples.map(s => s.latency_ns)).flatten().sorted()
  let quantile(p) = fixed(times.at(calc.ceil(p * times.len()) - 1) / 1e6, 3)
  let cpu = trials.map(r => r.usage.cpu_ms / r.samples.len()).sorted()
  let rss = calc.max(..trials.map(r => r.usage.peak_rss_bytes)) / 1024 / 1024
  (label, if link == "local" { "Unix" } else if link == "wan" { "WAN" } else { "SSH" },
   quantile(0.5), quantile(0.95), fixed(cpu.at(calc.floor(cpu.len() / 2)), 2), fixed(rss, 2))
}).flatten()
#figure(result-table(
  (auto, auto, 1fr, 1fr, 1fr, 1fr), (left, left, right, right, right, right),
  ([*Case*], [*Link*], [*p50 ms*], [*p95 ms*], [*CPU ms*], [*RSS MiB*]),
  metrics,
), caption: [Input-to-frame latency (pooled nearest-rank percentiles), median run CPU per action, and peak sampled RSS.]) <performance>
#let wire = cases.filter(c => c.at(1) != "local").map(((workload, link, mode, label)) => {
  let trials = case-runs(workload, link, mode)
  let total(direction) = str(calc.round(
    trials.map(r => r.at(if link == "wan" { "wan_stream_bytes" } else { "ssh_stream_bytes" }).at(direction)).sum() /
    trials.map(r => r.samples.len()).sum(),
  ))
  (label, if link == "wan" { "WAN" } else { "SSH" }, total("toward_server"), total("from_server"))
}).flatten()
#figure(result-table(
  (auto, auto, 1fr, 1fr), (left, left, right, right),
  ([*Case*], [*Link*], [*Toward server*], [*From server*]), wire,
), caption: [Mean plaintext (WAN) or encrypted (SSH) stream bytes per action across the emulated link, rounded to bytes. The viewer is remote for text and the producer is remote for raster.]) <traffic>
*Text egress.* In @performance and @traffic, plaintext WAN terminal and Neovim commands averaged 28,613 and 29,268 downstream bytes/action versus 1,106,016 for either full frame. Even one edited line sent all pixels. At 20 Mbit/s, about 442 ms of serialization explains much of the gap. Rendering, forwarding and scheduling also contribute. Incremental rectangles and RFB compression could alter results @rfb.

Commands also lowered pooled Unix medians. Neovim full-frame run medians spanned 14.742–28.734 ms. Across four Unix and plaintext WAN text pairs, draw peak RSS was about 13 MiB lower. @performance includes the adapter’s rendering, extra local viewer and producer path and input forwarding.

SSH terminal bytes averaged 28,664 versus 1,107,264 and Neovim 29,328 versus 1,107,271. Neovim draw medians varied enough to obscure small transport differences (SSH 78.720, 79.798, 64.771 ms versus plaintext 74.806, 74.621, 74.957 ms).

*Raster ingress.* With the producer remote and Zstd fixed, dirty uploads cut plaintext WAN upstream bytes about 67 times and median latency from 97.027 to 48.477 ms. Downstream stayed at 19 bytes/action because full raw replay was local. SSH averaged 1,041 versus 67,581 upstream bytes. Unix paths both copied into retained rasters and replayed full raw frames. Pooled SHM and raw medians were 4.647 and 4.210 ms. Overlapping run medians (4.372–5.045 and 3.726–4.445 ms) establish no stable advantage. Today’s harness supports acknowledged damage replay (@path-evaluation).
== Two-Leg Raster Replay (Pathbench) <path-evaluation>
Unlike @historical, the archived Pathbench experiment measures raster traffic from server to viewer as well as from producer to server. Both the saved C baseline and damage build sent raw tiles before sparse selection and viewer compression. See the #repo("tools/bench/build-pair.sh", [baseline reconstruction instructions]). In the original runs, headless Python peers on one Linux host reached TCP through separate plaintext proxies. Local forwarding ran unpaced. Shaping independently added #int(pathbench.profiles.shaped.per_leg_rtt_ms / 2) ms propagation and #pathbench.profiles.shaped.per_direction_mbps Mbit/s serialization per direction per leg @lai-wan.

For each build and profile, the plugin negotiated with a fresh server and seeded one #pathbench.width × #pathbench.height RGBA8 surface. Each key committed a deterministic raw #pathbench.patch_xywh.at(2) × #pathbench.patch_xywh.at(3) patch at (#pathbench.patch_xywh.at(0), #pathbench.patch_xywh.at(1)). Before another key @slow, the viewer checked sequence and all pixels and ACKed one credit. After #pathbench.warmup warmups each recorded raster got a SHA-256 hash. Seeds, frames and final UTF-8 draw responses matched throughout. The #repo("docs/paper/bench-results/pathbench.json", [archive]) includes binary hashes, samples and counters @pathbench-data.

Timing covers viewer input encoding through matching commit decode after tile application, before verification, hashing and ACK. Each case gives one run (median and nearest-rank p95) and one timed verified text response without a distribution. Whole-case counters include handshake, setup, warmup, raster and text. Interaction counts include n2t headers and viewer ACK but exclude IP/TCP headers, ACK packets and retransmissions.
#let path-cases = (
  ("baseline", "local", [Baseline], [Local]), ("new", "local", [Damage], [Local]),
  ("baseline", "shaped", [Baseline], [Shaped]), ("new", "shaped", [Damage], [Shaped]))
#let directions = ("viewer_to_server", "server_to_viewer", "plugin_to_server", "server_to_plugin")
#let frame-hashes(case) = (
  case.initial_sha256,
  case.raster.per_interaction.map(row => row.sha256),
  case.text.draw_command_sha256)
#for (build, profile, _, _) in path-cases {
  let case = path-case(build, profile)
  assert(frame-hashes(case) == frame-hashes(baseline-shaped), message: "Pathbench output hashes differ")
  assert(case.raster.samples == case.raster.per_interaction.len(), message: "Pathbench sample count differs")
  for direction in directions {
    assert(case.raster.total_bytes.at(direction) ==
      case.raster.per_interaction.map(row => row.bytes.at(direction)).sum(),
      message: "Pathbench byte count differs")
  }
}
#figure(result-table(
  (auto, auto, 1fr, 1fr, 1fr), (left, left, right, right, right),
  ([*Server*], [*Profile*], [*Raster p50*], [*Raster p95*], [*Text*]),
  path-cases.map(((build, profile, label, link)) => {
    let case = path-case(build, profile)
    (label, link, fixed(case.raster.p50_ms, 2), fixed(case.raster.p95_ms, 2), fixed(case.text.ms, 2))
  }).flatten(),
), caption: [Viewer input-to-commit latency in ms. Each row has #baseline-shaped.raster.samples raster samples and one text observation.]) <path-latency>
#figure(result-table(
  (auto, auto, 1fr, 1fr, 1fr, 1fr), (left, left, right, right, right, right),
  ([*Server*], [*Profile*], [*V→S*], [*S→V*], [*P→S*], [*S→P*]),
  path-cases.map(((build, profile, label, link)) => (
    label, link, ..directions.map(direction => str(path-bytes(path-case(build, profile), direction))),
  )).flatten(),
), caption: [Mean stream bytes per recorded raster interaction. V is viewer, S is server, and P is plugin.]) <path-traffic>
#let latency-bar(value, color) = block(height: 9pt, width: value / baseline-shaped.raster.p50_ms * 100%, fill: color)
#diagram(grid(columns: (auto, 1fr, auto), gutter: 6pt, align: horizon,
  [Full image], latency-bar(baseline-shaped.raster.p50_ms, rgb("#506783")), [#fixed(baseline-shaped.raster.p50_ms, 2) ms],
  [Changes only], latency-bar(damage-shaped.raster.p50_ms, rgb("#14776c")), [#fixed(damage-shaped.raster.p50_ms, 2) ms],
), [Median input-to-commit time with #pathbench.profiles.shaped.per_leg_rtt_ms ms round trip per leg and #pathbench.profiles.shaped.per_direction_mbps Mbit/s per direction. Mean server-to-viewer bytes fell from #baseline-egress to #damage-egress. Both builds sent raw tiles.])
@path-traffic matches predictions for one raw viewer tile plus commit. Producer patches match. Sending only the acknowledged change cuts egress #fixed(baseline-egress / damage-egress, 1)-fold. Serialization falls from about #fixed(baseline-egress * 8 / (pathbench.profiles.shaped.per_direction_mbps * 1000), 1) to #fixed(damage-egress * 8 / (pathbench.profiles.shaped.per_direction_mbps * 1000), 1) ms, explaining most of @path-latency’s shaped gap. All four directions add #int(2 * pathbench.profiles.shaped.per_leg_rtt_ms) ms propagation before serialization, forwarding and processing.
#figure(result-table(
  (auto, auto, auto, 1fr, 1fr, 1fr), (left, left, left, right, right, right),
  ([*Server*], [*Profile*], [*Peer*], [*TCP*], [*Confirm*], [*Total*]),
  path-cases.map(((build, profile, label, link)) => {
    let case = path-case(build, profile)
    ("viewer", "plugin").map(role => {
      let ready = case.readiness.at(role)
      (label, link, role, fixed(ready.connect_ms, 2),
       fixed(ready.connected_to_confirmed_ready_ms, 2), fixed(ready.connect_to_confirmed_ready_ms, 2))
    }).flatten()
  }).flatten(),
), caption: [Connection setup in ms, one observation per peer for each server build and profile.]) <path-setup>
*Setup.* @path-setup separates client-to-proxy TCP from confirmation (HELLO, capabilities and PING/PONG, potentially including upstream TCP setup). Shaping covers two sequential round trips per peer including the probe. Each Python peer sends #damage-shaped.readiness.viewer.bytes.client_to_server and receives #damage-shaped.readiness.viewer.bytes.server_to_client stream bytes through readiness in every plain TCP case, before session, surface and seed.

*Delayed ACKs.* Credit can expire while the base remains valid. To check scheduling and correctness together @thinc @slow, the #repo("tools/bench/README.md#path-fanout-and-replay", [experiment]) withheld one ACK until a producer ping confirmed the next commit. With identical patch size and links, retained damage bounds cut viewer-bound bytes/update from 196,706 to 3,170. Viewer and producer ingress stayed at 43 and 3,150 bytes, server-to-producer at 39, including 20 each for ping and pong.
#figure(table(columns: (auto, auto, auto, auto, auto),
  table.header([Link and replay], [p50], [p95], [CPU], [RSS]),
  [Local full], [3.51], [4.77], [681], [4480],
  [Local bounds], [3.11], [3.55], [618], [4436],
  [Shaped full], [194.98], [195.81], [997], [4408],
  [Shaped bounds], [39.88], [40.61], [725], [4412],
), caption: [Delayed ACK trials. Input to viewer commit in ms, mean server CPU in µs per action and maximum server peak RSS in KiB.])
The #repo("docs/paper/bench-results/deferred-ack.json", [four comparisons]) alternated build order, pooling 120 actions/row with byte-identical frames. Median viewer/producer readiness (ms) changed locally from 2.21/2.57 to 2.22/2.46 and on shaped TCP from 23.07/23.76 to 23.05/23.72. Local times varied. The headless barrier cannot predict real credit exhaustion.

After multiple skips, sending only the latest damage would lose earlier writes. A three-viewer test retained 196,706-byte recovery for a missing base even with blocked output. Prompt ACKs used 3,130 bytes/update on both builds.

*Sparse damage.* In synthetic pipe replay, two distant 64 × 64 RGBA writes changing one pixel each cost 32,844 raw upstream bytes and 84 downstream, then zero on identical repeat (38 bytes/tile plus pixels, excluding the common 20-byte commit that still consumes credit). #repo("tests/test_server.c", [Two-viewer tests]) force full replay without ACK even on repeat.
== SDK Setup and Queued Input <sdk-evaluation>
The archived write counts predate the current SDK limits.

#[#set heading(offset: 1)
#include "sdk-results.typ"
]
== Raster Compression <codec-evaluation>
The archived encoder used a 4 KiB threshold before the server could trim unchanged borders.

#[#set heading(offset: 1)
#include "codec-comparison.typ"
]

*Current policy.* If viewer tiles hold 1,024 pixels and comparison shrinks a region from at least that size below it, its selected group qualifies for level-1 Zstd from 64 bytes. This targets small solid patches without testing every tiny write. Negotiation and one-eighth savings still apply @zstd. #repo("tests/replay_zstd.c", [Replay tests]) verify flags, sizes and pixels. Server tests include a compressed 16 × 16 crop.

*Interaction cost.* Duplicating a one-pixel tile preserved pixels but raised per-commit bytes from 62 to 104 in fault injection. In two synthetic 100 Mbit/s viewer trials (30 rounds each, unpaced producer), compression cut median frame delivery from about 268 to 19–30 ms while median viewer-to-plugin key time rose from about 2.9 to 9.8–14 ms. Raw ran first and viewer decoding shared the relay loop, confounding codec costs and current latency. #repo("tools/bench/native/replay.cpp", [offline checks]) validate archived counts and timing controls without reruns.
== Terminal Throughput and Compression
*Dense grids.* Even forwarding requires builder and iterator checks per cell. The #repo("libn2t/n2t_draw.c", [validator]) skips 14 unrestricted coordinate, color and style bytes, checks four-byte little-endian length against payload and remaining bytes, then validates UTF-8. Full snapshots and wire bytes remain intact. The 18-byte prefix must match the #repo("protocol/n2t_proto.c", [generated decoder]). #repo("tests/test_framing.c", [Framing tests]) check malformed cells, unrestricted fields, length offset and decoded slice. A sanitizer run compared 100,000 mutations against decode plus text validation.

A temporary C++ harness encoded one row-major 120 × 40 `CELL_GRID_DELTA` with 8 × 16 pixel cells. Each trial initialized and read it 5,000 times (mixed case U+754C among ASCII A). The #repo("tools/bench/native/wire.hpp", [native fixture]) sent 91,200 ASCII cell bytes/commit over unshaped pipes. After 20 warmups each viewer verified sequences and commands, ACKed one credit and synchronized by ping for 500 commits.
#figure(table(columns: (1fr, auto, auto), align: (left, right, right),
  table.header([Work per grid], [Before (µs)], [After (µs)]),
  [Iterator, all A], [34.17], [28.30],
  [Iterator, all é], [42.70], [31.33],
  [Iterator, every tenth cell CJK], [58.29], [28.66],
  [Server, one viewer], [118.80], [108.90],
  [Server, three viewers], [222.30], [218.65],
), caption: [Median process CPU time per grid across nine paired runs per case on one pinned Linux x86-64 CPU (GCC 16.2, `-O2 -g`). Run order alternated. Only the draw object differed.])
Server CPU improved in eight of nine one-viewer pairs (median 8.3%) and six three-viewer pairs (1.6%, inconclusive). An independent rebuild repeated the #repo("tools/bench/README.md", [paired workload]) nine times. Iterator medians (µs) fell from 37.53 to 30.22 for ASCII, 42.88 to 33.20 for é and 53.67 to 30.42 for mixed cells. Server medians fell from 123.55 to 112.49 with one viewer and 232.19 to 222.71 with three. All nine three-viewer repeats improved but magnitude remains uncertain. Dense grids tell little about sparse updates.

*Snapshot redundancy.* A populated 64 × 24 ASCII echo added one 19-byte cell while repeating 11,276.5 bytes on average at unchanged coordinates. Independent compression preserves replay after skips. Across 30 captured echoes, mean offline bytes were 11,357.5 raw, 3,038.3 length-prefixed LZ4 and 1,031.3 level-1 Zstd frame alone. No payload fell between 822 and 11,082 bytes, so the optimal threshold remains unknown.

With preallocated buffers on an i5-12450H (41 batches of 600 operations after warmup), mean encode/decode thread CPU was 62.2/38.3 µs for Zstd wrappers and 18.7/8.1 µs for LZ4. Zstd repeated at 45.8/28.4 µs.

*Prefix replay.* In the #repo("tools/bench/README.md#draw-prefix-replay", [offline replay benchmark]), prefix compression reduced payload bytes by 96.9% for typing and 76.7% for four-line scrolling against the smaller of raw and standalone Zstd per draw. Each 100 × 32 terminal trace includes the first complete frame and excludes wire framing. The probe measures payload size and excludes live SSH latency.

*Context reuse.* #repo("libn2t/n2t_compress.c", [The compression helper]) replaced per-packet `ZSTD_compress` and `ZSTD_decompress` allocation and release with lazy per-thread `ZSTD_CCtx` and `ZSTD_DCtx` plus `pthread` destructors. Across ten alternating batches of 10,000 frames, median DrawList compression CPU (µs) fell from 12.436 to 10.453 at 1 KiB (1.19×), 24.744 to 22.908 at 4 KiB (1.08×) and 68.722 to 63.847 at 16 KiB (1.08×). Decoding stayed byte-identical.

*Live replay.* A native raw PTY probe over unshaped loopback TCP used two credits/viewer, three alternating pairs and 30 serial actions/case after warmup. It verified text and sequences. Downstream counts include four-byte original lengths on Zstd frames, headers and commits. Synchronization probes count toward server process CPU only.
#figure(table(columns: (auto, auto, auto), align: (left, right, right),
  table.header([Action], [Mean bytes], [Median CPU (µs)]),
  [Prompt echo], [579 → 579], [126 → 114],
  [Populated echo], [11,390 → 1,067], [135 → 237],
  [Scroll four lines], [15,363 → 1,449], [122 → 260],
), caption: [One viewer before and after draw compression, 90 actions per row and setting.])
Populated echo and scroll saved about 91% each. Identical rows generated no display traffic in either build. Legacy viewers retained raw counts. With two opted-in viewers both saved equally but separate encodes raised median server CPU/echo from 180 to 396 µs.

Varying only encoding sharing with compression on (three alternating pairs of 30 actions after warmup) preserved viewer bytes. Median populated echo CPU fell from 476 to 339 µs for two TCP viewers and 1,490 to 819 µs for eight. With eight, scrolling fell from 1,636 to 861 µs while prompt echoes rose from 490 to 533 µs. Shared-host timings show no consistent single-viewer benefit.

*Compatibility.* The private OpenSSH #repo("tests/native/ssh_cli.cpp", [CLI fixture]) used software Xvfb with live Tree preview, writer and read-only viewer. Frozen beta lacks `DRAW_ZSTD`. Beta server stack or beta GUI and picker yielded 13,837/13,932 raw bytes initially/updated. Current endpoints sent 1,073/1,092 even with beta terminal alone. All 24 decoded lists matched raw state. Shared encoding reproduced flags, sizes and decoding across four combinations. These tests cover fresh connections and retained replay. Live server rollback remains untested.
== Latency from Keypress to Display
*Decoded echo.* Before sharing, one native SDK viewer sent serial printable keys to a populated 64 × 24 terminal connected by Unix to the server. Private Linux netem imposed 20 ms delay and 10 Mbit/s each way on viewer plaintext TCP versus unshaped loopback. Only draw capability varied within pairs. SDK keypress through commit includes decoding, cell and sequence checks, excluding subsequent ACK, SSH, rendering, display and added loss.
#figure(table(columns: (auto, auto, auto), align: (left, right, right),
  table.header([Viewer path], [Median (ms)], [p95 (ms)]),
  [Loopback], [0.497 → 0.632], [0.705 → 0.805],
  [Shaped], [50.451 → 42.007], [51.070 → 43.699],
), caption: [Raw → Zstd. Nearest ranks over five pairs of 30 keys per setting after three warmups per trial.])
Downstream draw and commit bytes/key including headers fell from 11,408.5 to 1,110.8. Decoded streams matched. Shaped medians improved and loopback medians rose in every pair, raw always first.

Two integrated #repo("tools/bench/README.md", [native echo benchmark]) repeats reproduced digest and traffic. Median/p95 in ms changed as follows.
- Shaped 50.752/51.798 → 43.169/43.901 and 50.471/51.645 → 42.097/43.464.
- Loopback 1.436/1.977 → 1.838/2.422 and 0.857/1.871 → 0.714/2.341.

Raw controls and loopback median direction varied. One-viewer comparisons isolate enabling compression within runs only, leaving sharing costs unresolved.

*Visible pixels.* On private 1024 × 768 Xvfb the #repo("tools/bench/native/visible.cpp", [native probe]) checks prior color, injects XTEST press/release and times the first correct center pixel via `XGetImage`, sleeping 100 µs per miss. Xlib paints a 4 × 4 square. For 800 × 480 SDL software, a server-side raw PTY checks alternating `r` and `g`, erasing the terminal red or green. Only viewer transport changes (Unix or pipe-connected local OpenSSH bridge).
#figure(table(columns: (1fr, auto, auto), align: (left, right, right),
  table.header([Path], [Median (ms)], [p95 (ms)]),
  [Direct Xlib], [0.30–0.76], [0.34–0.97],
  [Unix socket], [11.81–28.11], [16.27–31.65],
  [Local SSH], [15.23–30.13], [20.44–32.85],
), caption: [Ranges of per-run statistics for three runs per path on a fixed development build (Linux x86-64, SDL 3.4.22). Each retained 100 keys after six warmups with 10–30 ms pauses. The 95th percentile uses nearest rank.])
Path order varied, direct controls shifted and Unix and SSH exchanged rank. The #repo("tools/bench/README.md", [experiment]) includes polling and scheduling, excludes startup, WAN, physical input and scanout and cannot isolate transport or grid validation by subtraction.

*Editing versus erase.* Local software Xvfb alternated 16 Bash insertions and 16 deletions, checking cursor and cell. With 90–110 ms pauses after responses, 256 edits gave median/p95 18.93/30.88 ms versus 14.35/31.35 ms for 256 matched erases. At 10–30 ms pauses erase median reached 26.35 ms. Separate traces showed median 2.40 ms to swap and 15.89 ms inside through presentation. Probes sample different areas. Pacing and presentation constrain predictions from byte savings.

Two Unix traces gave median terminal read-to-send 0.45 and 1.31 ms versus 10.66 and 23.34 ms in `SDL_RenderPresent`. Pixels may appear before return. Scheduling contributes and percentiles do not add. Disabling X11 software framebuffer acceleration lowered p95 in four of four pairs and median in two. Pooled median/p95 over 400 keys/setting fell from 14.50/33.36 to 8.68/20.25 ms. The viewer now defaults to this hint only for explicitly selected X11 software rendering.

*Active polling.* Eight runs crossed Unix/local SSH and 16/29 pixel fonts, reversing start order and alternating two keys per mode. Replacing one-millisecond sleep with equal socket polling cut median paired callback-to-first-list time by 0.434 ms and injection-to-pixel by 0.311 ms across 1,600 same-color pairs. Visible p95 rose in six runs including all four SSH runs (default SSH font pooled 33.88 to 35.52 ms). Idle CPU effects reversed across fonts. Sleep remains.

*OpenSSH compression.* We filled 23 rows of a 64 × 24 terminal above a Bash prompt, typed `echo hello world` and erased with 16 backspaces. Each fresh local OpenSSH connection carried one warmup and one measured cycle. The native GUI on software Xvfb used 15 × 37 pixel cells. After 90–110 ms pauses we timed XTEST through cursor movement readback, verified cells and hashed windows. All 1,024 captures including warmups matched by edit state.
#figure(table(columns: (auto, auto, auto), align: (left, right, right),
  table.header([SSH path], [Median (ms)], [p95 (ms)]),
  [Shaped], [86.65 → 70.42], [116.40 → 104.63],
  [Unshaped], [23.93 → 62.49], [69.84 → 66.70],
), caption: [Raw → Zstd draw replay. Pooled nearest ranks over 128 edits per setting and path. Each setting ran first in two of four pairs. SSH compression was off.])
Changing only GUI `DRAW_ZSTD` reduced mean payload from 11,157 to 1,083 bytes excluding headers, commits and transport. At 10 Mbit/s and 20 ms each way, paired median savings were 7.56, 46.58, 7.58 and 7.45 ms, three near the 8.06 ms serialization difference. Both unshaped modes clustered near 23 and 63 ms. Compression saved 39 ms once and cost 39–41 ms three times. Four shared-host pairs cannot separate scheduling, transport and rendering or predict physical latency.

Across four local SSH connections, splitting 128 unshaped edits at 43 ms gave 61 fast and 67 slow (median key-to-pixel 23.10 and 63.70 ms). All decoded within 6.63 ms (medians 3.03 and 5.68 ms). SDL flush and presentation dominated the gap at 19.85 and 56.77 ms on software Xvfb. Unix controls also slowed. Low sampled CPU frequency correlated with slow frames. GUI thread pinning raised both paths’ p95. With shaping and normal affinity (64 edits/mode), Zstd cut median bridge-output to last pre-dispatch SSH read from 29.60 to 21.13 ms.

*Input and presentation.* NVIDIA reports GeForce NOW click-to-pixel times as low as 30 ms with Reflex @gfn. LoopTailor traced delays across multiple Android synchronization points @looptailor. Both motivate timing the entire interaction. Neither the vendor figure nor Android VSync counts provide a baseline for n2t. Our SDL stats overlay times the latest eligible input event through return from the next app-frame presentation, falling back to submission time if the timestamp is absent. This estimate can include unrelated commits and excludes any remaining display delay. We used the color-checked Xvfb probe above for causal comparisons.

*Opaque fills.* In source-over composition @porter-duff, an opaque source gives the destination zero weight. For SDL software rendering we temporarily disable standard blending for opaque rectangles and restore it immediately. This preserves translucent drawing and leaves other renderers unchanged.
#let visible = json("bench-results/visible-fills.json")
#let comparison(case, metric) = {
  for arm in (case.A, case.B) {
    assert(arm.samples_ms.len() == 4 and arm.samples_ms.all(run => run.len() == 80))
  }
  [#fixed(case.A.at(metric), 2) → #fixed(case.B.at(metric), 2)]
}
#figure(table(columns: (1fr, auto, auto), align: (left, right, right),
  table.header([Software path], [Median (ms)], [p95 (ms)]),
  ..(("Unix", visible.software.local), ("Local SSH", visible.software.ssh)).map(pair =>
    (pair.first(), comparison(pair.last(), "median_ms"), comparison(pair.last(), "p95_ms"))).flatten()
), caption: [Standard blending → opaque shortcut. Four pairs per path, alternating which build ran first. Each arm retained 320 keys after six warmups per run. Pooled median and nearest-rank p95.])

Median and p95 fell in all eight pairs. The exploratory version also reduced both measures in all eight pairs, with lower Unix medians (7.29 → 3.26 ms). Absolute timings varied across runs on this shared host. Part of the confirmation overlapped a scheduling experiment. The #repo("docs/paper/bench-results/visible-fills.json", [samples]) cover full-screen terminal erases on SDL 3.4.22 with stats off. Small edits, GPUs, WAN links and physical displays may behave differently.

*Bounded socket waits.* Independently, for up to 10 ms after input or until presentation, we replaced idle sleeps with one-millisecond socket waits. With the same paired design and original renderer, Unix median/p95 changed from 16.74/20.02 to 16.42/19.98 ms and local SSH from 18.48/21.58 to 18.36/21.68 ms. One Xvfb startup collision required a retry before input. Tail latency rose in four of eight pairs. We retained the existing scheduler.

== Remote games over SSH
*Earlier lossless baseline.* In three #repo("docs/paper/bench-results/remote-game-lan.json", [two-host raster trials]), the viewer sampled 3.2–4.4 distinct frames/s and matched 13–19 of 20 inputs per trial within one second. The lowest response p95 came from the trial with the most misses. Two additional traced trials located all four misses after game surface updates. Sampling stopped before presentation. These runs were unpaired with later video tests.

*Experimental video path.* The #repo("docs/paper/bench-results/game-video-lan.json", [standalone probe]) sends synthetic input directly to a moving 1080p60 scene. The #repo("tools/bench/game-source.c", [n2t adapter]) instead sends normal key events through the server and Wayland bridge to the SDL game and consumes local shared-memory replay. Both use a private SSH stream with up to three outstanding pictures. Only the probe understands its records and credit returns, so this experiment needs no n2t wire change.

#figure(table(columns: (1fr, auto, auto, auto), align: (left, right, right, right),
  table.header([Source], [Hits], [fps], [p50 / p95 ms]),
  [Standalone], [59/60], [53.8–59.4], [42.5 / 70.5],
  [n2t], [60/60], [44.8–49.2], [112.5 / 141.8],
  [n2t (pacing)], [60/60], [45.8–49.2], [111.0 / 136.6],
), caption: [Three runs per row. Distinct frame rates span runs. Matched input to rendered marker times pool responses within one second.])

CPU libx264 encoded H.264 and VA-API hardware decoded it. These trials did not verify hardware encoding. A separate standalone software decode run reached 13.2 fps with a different rendering path. Compressed downstream records averaged 9.97–10.79 Mbit/s across standalone hardware decode trials and 8.52–9.44 across the #repo("docs/paper/bench-results/game-video-n2t-ssh.json", [two integrated batches]), before SSH overhead. Worst holds were 365.8, 228.5 and 46.8 ms in table order.

Standalone results use bounded1–3. Earlier builds varied buffering and marker processing. The archived source hashes do not identify the later integrated builds. Of the three standalone source hashes, only `game-scene.h` matches this checkout. Both `game-video.c` and `remote-game.py` have changed. The pacing label alone establishes no causal effect. These short, unpaired probes end at offscreen readback before presentation and omit the production GUI and physical display. They cannot establish production latency or isolate server overhead.

== Optional Linux H.264 replay

The base build needs no video libraries. With sibling helpers, the server and SDL viewer can negotiate H.264 alongside remote replay and raster tiles. Peers without the negotiated capability retain exact replay. Pre-alpha compatibility covers nightly builds only. Each endpoint selects NVIDIA, VA-API or software independently. Private packages use the highest glibc requirement across staged executables and libraries.

For an active writer with an opaque raster, the server samples RGB at 256 points. Motion qualifies when at least 96 samples change on each of three consecutive updates or at least 24 change on each of four consecutive updates. A gap of 350 ms or more resets the count. Frame credit must be enabled. The last two producer updates must each encounter unfinished exact replay, exhausted credit, a full server window or at least 256 KiB queued with a commit outstanding. Retries do not count. The server can then send an IDR followed by up to 59 P frames. One video commit may await acknowledgment while updates coalesce. P frames reference acknowledged video. Driver startup can take up to one second each for encoding and acknowledging an independent frame while motion continues. Predicted frames and idle motion retain a 350 ms timeout. Exit triggers full exact repair before deltas, subject to credit. After a decode failure, only pressure observed after repair acknowledgment and a three-second backoff can trigger one fresh IDR retry per view. A second failure ends video for that view.

*Local evidence.* In three #repo("docs/remote-game-benchmark.md", [matched socketpair pairs]) at 1080p with inputs every 250 ms, automatic selection used software at both ends. Input p95 was 206–225 ms versus 378–477 ms for lossless replay. All six runs presented all 20 responses within one second and matched final pixels. Each video repair added 6,991,248 bytes and took 355–366 ms. Video reached first presentation sooner in only one pair. These trials exclude physical display delay.

*Interoperability.* On one laptop, all nine combinations of NVIDIA, Intel VA-API and software passed a 1080p capture and replay check with 120 measured frames per pair. Initial Intel rate control produced stale pixels with every decoder. Constant QP 32 restored motion at a projected 16.38 Mbit/s for 60 frames per second on this scene. Capture and replay measure codec interoperability independently of transport and display timing.

The corresponding nine forced server–GUI pairs presented 777 video frames and all 180 inputs. All final repairs matched the source. Shown rates ranged from 8.31 to 11.58 fps.

In three further matched pairs the server and viewer selected NVIDIA on the same laptop. They presented 271 H.264 frames with zero failed commits. Input p95 was 207–219 ms versus 453–500 ms for lossless. The GUI showed 10.1–10.3 frames per second with automatic video. The first video frame took 739–814 ms.

*SSH loopback.* On the same laptop, ten trials through Wayland, an SSH bridge and the production GUI matched 200 of 200 inputs and verified 756 NVIDIA video presentations. Distinct rates were 12.4–14.2 fps with input p95 of 277–382 ms. An injected codec failure at each hardware backend moved the stream through Intel to software. One visible response was skipped during the switch. In another trial, an injected P-frame decode failure restored exact replay with all 20 responses and 285 Mbit/s downstream traffic.

*Debian capture and laptop replay.* On 22 December 2026, Debian encoded a 1080p pan with NVIDIA at 70.26 fps (p95 15.503 ms). After file transfer the laptop replayed the same capture with automatic NVIDIA, forced VA-API and forced software decoding. Each replay passed the pan check over 120 measured jobs with sampled RGB PSNR of 18.41–18.42 dB. Replay p95 was 31.035, 35.680 and 31.815 ms respectively. All exceeded the 16.67 ms frame budget before live transport and presentation.

*Lossless replay and composition.* On two opaque 1080p images, negotiated RGB8 reduced compressed tile bytes by about 10% with byte-exact reconstruction. In a separate Wayland fixture, replacing a clear and blend with a single source copy for one covering surface reduced median composition CPU time by 23% for XRGB and 67% for premultiplied ARGB. Both checks measured individual stages and excluded transport and presentation.

*Live playback on two hosts.* On 22 December 2026, #repo("docs/remote-game-benchmark.md#debian-nvidia-lan-run-live-rk7tqyt9", [one production GUI run]) over SSH used NVIDIA on both machines. The synthetic Wayland game matched all 20 inputs. Time from injection to matching pixels was 89.472 ms at the median and 107.376 ms at p95. The five-second window showed 169 distinct frames (33.8 fps) at 6.704 Mbit/s downstream. Across the whole session, all 199 video presentations verified, with one exact repair and no fallback. This single LAN observation excludes X11 and physical display delay.

*Exploratory overlap.* In a #repo("docs/remote-game-benchmark.md#ack-timed-overlap-experiment", [separate pair of five-second windows]), only the second run allowed encoding to begin before the previous ACK. Distinct fps rose from 27.6 to 37.4 and downstream traffic from 4.897 to 7.254 Mbit/s. Input p95 fell from 276.760 to 101.818 ms. Each run matched 20/20 inputs. One pair cannot isolate the effect of overlap.

*Longer windows.* In #repo("docs/remote-game-benchmark.md#host-source-timing-and-four-rgb-minute-runs", [four exploratory RGB runs]) of one minute each, the viewer matched 80/80 inputs and recorded 43.33–44.23 distinct fps after SDL presentation. The slowest second ranged from 11 to 37 frames. Median source gaps already exceeded the 16.67 ms budget in every run. These traces establish neither sustained 60 fps nor a preferred overlap policy.

*Open questions.* Test recovery from a physical driver reset. Compare negotiated replay with lossless delivery over two-host SSH at matched quality. Measure response tails, frame age, repair traffic, CPU and GPU load and optical delay. Check stalled viewers, resize, reconnect and ordinary workloads before tuning selection for network and compute budgets.

== Local games and video

*Finding the bottleneck.* A focused 1920 × 1080 Wayland session spent time clearing a canvas and blending a surface that covered the entire update. Measuring the 16 ms period from render start alone moved Chromium's key median only from 245 to 244 ms. Skipping those two passes in a separate paced comparison brought 259 ms down to 214 ms. Requiring a window without child surfaces missed Balatro because of its title bar.

The bridge now checks the damaged bounds. If exactly one untransformed RGBA layer intersects and covers them at native size, it copies the corresponding rows straight into the outgoing shared buffer. This still pays for capture, copying and server validation. Overlays, scaling, other formats and tile transport retain Pixman composition. Shared memory failure also falls back to composition. GPU import is optional. Ordinary focused shared-memory frames count render time toward the interval. Early input frames keep their cooldown.

#figure(table(columns: (1fr, auto, auto, auto), align: (left, right, right, right),
  table.header([Workload], [Median ms], [p95 ms], [Marker Hz]),
  [Balatro], [136.4 → 122.6], [164.6 → 143.3], [27.5 → 34.1],
  [Helium], [174.8 → 120.6], [245.8 → 177.4], [32.6 → 45.2],
), caption: [Original → pacing plus single-layer copy. Four alternating pairs per workload. Each arm pools 64 keys, 16 per run after six warmups.])

*Endpoint.* We injected XTEST keys into a private Xvfb desktop and sampled the center pixel of the software SDL viewer over local Unix transport. The Wayland clients used Intel Mesa on a shared laptop. In Balatro a temporary SDL event watch selected red or green and a GL scissor clear drew a marker just before LÖVE 11.5 swapped buffers. In Helium a video frame callback painted the requested color over a looping four-second 1080p60 VP9 test pattern. The tests measure the path to a matching pixel. Game logic, YouTube delivery and physical scanout require separate measurements.

The blue byte identified successive swaps or video callbacks. Marker Hz divides observed transitions by time between the first and last observations within runs. Sampling may miss transitions. The p95 gap fell from 45.7 to 39.0 ms for Balatro and 48.7 to 42.9 ms for Helium. These short trials do not establish sustained 60 Hz. See the #repo("docs/paper/bench-results/browser-motion.json", [input and gap samples]) and #repo("tools/bench/README.md", [playback procedure]).

*Other renderers.* Counting X11 capture toward the interval raised Chromium's marker rate in all eight 960 × 640 pairs (50.7 → 59.7 Hz). Median input fell from 52.5 to 47.1 ms while p95 rose from 73.0 to 73.9 ms. A diagnostic readback overlapped the first block. The separate embedded CEF viewer now renews its 2 ms polling cap for 250 ms on focused commits. In four 800 × 480 pairs each, p95 frame gaps fell from 26.1 to 21.0 ms on canvas and 26.7 to 21.5 ms on VP9 at about 60 Hz. Main-process CPU rose by 2.5 and 1.7 percentage points of one core respectively (#repo("docs/paper/bench-results/web-pacing.json", [measurements])).

*Stopping point.* Flushing Wayland frame callbacks before capture raised Balatro's median from 120 to 154 ms in a two-pair check. A combined packed channel swap and full-overwrite allocation change reduced CEF throughput from 51 to 46 Hz at 1080p. We dropped both prototypes. Before changing buffer ownership or reducing image quality, measure capture and presentation on a physical display with the intended workload.

== Simultaneous local and remote viewing

*Where viewers compete.* In four alternating pairs, adding a separate read-only GUI over pipe SSH raised local Helium median key-to-marker from 119.7 to 150.4 ms and p95 from 175.5 to 191.8 ms. Both Xvfb servers, viewers and SSH ran on one laptop. This measures interference from that complete setup. It cannot attribute all the delay to compression or predict a WAN result.

*Server change.* Per-viewer credit limits outstanding frames. Synchronous compression still occupies the shared loop. The server now checks a 256 KiB budget between tiles for spectators negotiating both `REMOTE_REPLAY` and `ZSTD`. Tile sizing uses the same budget. Saved bytes count toward work. After saving half a budget on a paused replay, the server waits for that batch to drain. Writers and other peers retain 1 MiB. No new opcodes or ACKs are needed.

#figure(table(columns: (1fr, auto, auto), align: (left, right, right),
  table.header([With SSH spectator], [1 MiB], [256 KiB]),
  [Local median (ms)], [160.6], [132.1],
  [Local p95 (ms)], [193.5], [151.7],
  [Local marker Hz], [39.1], [45.9],
  [Spectator marker Hz], [33.6], [36.4],
), caption: [Four new alternating 1080p VP9 pairs. Six warmups and twelve inputs per run. Pooled median and nearest-rank p95 over 48 keys per arm. The second display was sampled at intervals of at least 4 ms.])

Local median and p95 improved in all four confirmation pairs. In a separate two-pair pilot spectator throughput fell from 34.0 to 31.3 Hz. Remote throughput remains workload dependent. In two additional checks we stopped the spectator process after warmup. Local input continued through all twelve keys per run. Its remote counter advanced again after resumption. These comparisons use independent baselines as contention varied. See the #repo("docs/paper/bench-results/mixed-viewers.json", [samples]) and #repo("tools/bench/README.md", [procedures]).

*GPU transfer experiment.* A preliminary test with two EGL contexts in one process showed stale colors on Mesa when the consumer reused a cached texture binding. Rebinding after each producer write fixed the observed failures. We then split the #repo("tools/bench/native/gpu.cpp", [probe]) into two processes using the native SDK Unix socketpair. The producer exports one dedicated texture by DMA-BUF. The receiver imports it once and wraps it as an SDL texture. The comparison path uses a shared CPU mapping for readback and upload. The producer waits for release before reuse. After each frame the viewer checks the frame number and orientation in opposite corners.

#figure(table(columns: (1fr, auto, auto), align: (left, right, right),
  table.header([Same GPU], [CPU path (ms)], [GPU path (ms)]),
  [Intel ADL GT2], [12.42 / 17.26], [3.04 / 3.70],
  [RTX 2050], [7.56 / 8.58], [0.71 / 0.90],
), caption: [Median / p95 for 1080p transfer through completed offscreen drawing. Four runs per GPU with eight warmups and 64 samples per path per run in ABBA order.])

Timing includes the ready message and synchronous GPU completion. The synthetic pattern uses two flat colors. Setup, rendering the source, validation, release, server fan-out and physical scanout are excluded. Both processes trust each other. These results establish a transfer opportunity only. A live path must isolate writable allocations, track consumer completion and recover from failed imports.

*Rejected alternative.* Mapping complete sealed snapshots privately for copy-on-write GUI staging raised local Helium median from 119.4 to 125.4 ms and p95 from 165.4 to 177.6 ms over four alternating pairs. It also kept pages alive beyond release. We retained the existing viewer storage.

== Live local GPU delivery

*Implementation and trust.* The managed desktop now negotiates this path automatically for the standard Linux Wayland bridge and a compatible local viewer. The standalone tests set `N2T_GPU_LINK=1` at both ends. The server can pair the Linux Wayland bridge and a sole visible writer over a private Unix socket after a raster ACK. The #repo("docs/rfc/n2t-protocol.typ", [protocol]) requires direct same-UID connections and permission under any applicable grant. All eligible peers must be trusted because the server cannot inspect mutable DMA-BUFs or revoke delivered descriptors.

The bridge finishes a GPU copy into one dedicated slot and sends its descriptor each frame. The GUI imports it afresh, copies the rectangle into its retained SDL texture and releases the slot after GPU completion. Input, leases and scene state stay on the server. A second visible viewer, including an SSH spectator, closes the link. The bridge restores a full raster before incremental updates resume, as on import failure. The server now waits up to 500 ms for repair before allowing a newcomer to see the previous snapshot. An unused link may produce no repair. The #repo("tools/bench/smoke-gpu.sh", [smoke test]) checks static joins, motion and GPU recovery after spectator departure.

*Endpoint.* Four alternating pairs per workload (AB BA AB BA) compared raster (A) and the initial GPU implementation (B) at 1920 × 1080 on Intel ADL GT2 with Mesa. We timed SDL key injection through the first matching pixel read immediately before `SDL_RenderPresent` in an offscreen GLES viewer. Readback can stall rendering. The earlier software Xvfb tests sampled the window after presentation. Both methods exclude physical input, scanout and panel response.

#figure(table(columns: (1fr, auto, auto, auto),
  align: (left, right, right, right),
  table.header([Workload], [Key p50 / p95 (ms)], [Marker Hz], [Gap p95 (ms)]),
  [SDL A], [96.9 / 129.3], [33.1], [38.6],
  [SDL B], [41.0 / 43.6], [73.1], [20.5],
  [Helium A], [97.7 / 158.3], [46.1], [38.3],
  [Helium B], [56.5 / 89.1], [44.8], [47.2],
), caption: [Pooled #repo("docs/paper/bench-results/live-gpu.json", [samples]) after six warmups per run, with 80 SDL and 64 Helium keys per arm. We use the median and nearest-rank p95. Marker Hz divides observed counter changes by their total gap duration in seconds.])

Median response improved in every pair. During local Helium 1080p60 VP9 playback, p95 gaps grew under input. Exploratory two-second windows before warmup (`idle_gaps`) gave 43.0 Hz and 38.3 ms p95 for A, 42.3 Hz and 34.2 ms for B. Early input redraws can inflate marker rates. Balatro smoke checks established delivery only.

*Early input frames.* If an early frame already carries video queued before input, restarting a full 16 ms interval can delay the visible response. We now preserve the next regular deadline when the early GPU copy finishes before it. In a separate #repo("docs/paper/bench-results/gpu-pacing.json", [four-pair comparison]) with GPU delivery in both arms, median response improved in every pair. Pooled median / p95 went from 55.2 / 87.4 to 33.4 / 65.8 ms. The p95 marker gap fell from 47.1 to 42.1 ms while mean gaps remained near 23 ms.

*Response-dependent comparison.* We repeated the complete comparison with the final bridge on Helium. In #repo("docs/paper/bench-results/gpu-final.json", [four new pairs]) of 16 retained inputs per run, median / p95 fell from 104.9 / 148.0 ms to 32.4 / 65.0 ms. Marker rate moved from 45.7 to 44.4 Hz and p95 gaps grew from 37.8 to 43.2 ms. This result supports faster interactive response. It does not establish smoother video playback.

*Independent arrivals.* The earlier probe waited for each response and a further 50 ms before injecting another key on a changed frame. This coupled input frequency to response time @open-closed. The observed gaps spanned 10.55 s on raster and 6.49 s on GPU. We repeated the Helium comparison with an independent timer and the same 250 ms period on both paths. After three seconds, each launch injected 22 alternating keys. An unmatched key at the next deadline failed the run.

#let paced = json("bench-results/gpu-fixed.json")
#figure(table(columns: (1fr, auto, auto), align: (left, right, right),
  table.header([Offscreen timing (ms)], [Raster], [GPU]),
  ..(("Response median", "response_ms", "median"), ("Response p95", "response_ms", "p95"),
     ("Response p99", "response_ms", "p99"), ("Idle gap p95", "idle_gap_ms", "p95"),
     ("Input gap p95", "input_gap_ms", "p95")).map(row =>
       (row.first(), ..("0", "1").map(arm => fixed(paced.pooled.at(arm).at(row.at(1)).at(row.last()), 1)))).flatten()
), caption: [#repo("docs/paper/bench-results/gpu-fixed.json", [Fixed-rate playback]) on Intel with Mesa. #paced.complete_pairs complete pairs in 30 attempts with alternating launch order. Each arm retains 16 keys per pair. Consecutive marker gaps must start and end within the two seconds before the first key or the four seconds following the six warmups.])

Both response percentiles (median and p95) improved in every pair. Input-period p95 gaps fell in 24 pairs. Idle p99 rose from 71.3 to 83.8 ms, with the largest GPU gaps clustered near startup. The fixed schedule changes both the input rate and the duration. These measurements do not establish physical display latency.

*Where frames waited.* In a separate #repo("docs/paper/bench-results/gpu-trace.json", [547-frame trace]), the median time from buffer retention to copy start was 13.77 ms. The two synchronous waits had p95 durations of 2.17 ms on the bridge and 1.95 ms on the viewer. Only the first frame took longer than 16 ms from copy start through release receipt. Investigate scheduling before allocating another slot.

*Next measurements.* Trace frame age from video callback through release and presentation, comparing fixed and refresh-aligned pacing with and without input. Repeat timing across devices before testing native fences. For mixed viewers, compare raster fallback with independent remote capture gated by spectator credit under stalled and bandwidth-limited SSH.

== Memory and Idle CPU
*Draw buffers.* A private prototype released buffers over 2 MiB after 64 uses of at most 64 KiB leaving them empty. With two raw pipe viewers, one 16,760,836-byte draw and 96 small replacements, allocator usage fell from 49,178 to 38 KiB versus current. Both reused consecutive large draws.

Eight cycles each sent a 4,190,212-byte draw then 72 of 4,095 bytes (six alternating pairs/mode on one CPU). Final glibc usage fell from 12,314 to 38 KiB with identical sampled peaks of 16,406 KiB. Reallocations rose from 603 to 714. Median server CPU across eight cycles rose from 99.7 to 141.2 ms raw and 207.5 to 242.2 ms Zstd. All 12 instrumented pipe pairs increased and verified decoded bytes and sequences. Idle or backlogged peers may never qualify. We omitted routine trimming.

*Retained versions.* Four viewers stalled on successive 1024 × 1024 RGBA versions held five distinct 4 MiB images including current, outside queue budgets. At 30 MiB server address space, staging a one-pixel change on frame six hit `ENOMEM`. The producer disconnected. All three responsive viewers received surface removal and could ping.

Three controls at that limit completed 200 mixed commits and 100 reattachments with four viewers stalled together, drained before withholding credit or disconnected mid-replay. At 48 MiB staggered stalls also completed with five images at commits 50, 100, 150 and 200. Disconnect freed four old images. All 306 compression scratch allocations cleared. Synthetic thresholds depend on allocator, staging and distinct versions.

*Reclaiming memory.* Initially, on pre-write staging `ENOMEM` the #repo("server/n2t_server.c", [server]) freed drained output buffers over 2 MiB and retried once on reclamation. Reader-held tiles preserved partial writes and replay images. This covered raw and scratch-decoded tiles only. Scratch allocation, direct compressed staging and SHM remained exposed. Buffers could regrow.

After a 4,190,212-byte draw four viewers stalled on frames two through five. At 46 MiB reclaiming 12 MiB let the producer complete 200 commits and 100 reattachments instead of disconnecting on frame seven. At 30 MiB nothing qualified and staging failed. Prototype eviction saved the producer but dropped a viewer within 83 ms. At 48 MiB it resumed after that pause, favoring retry first. All 24 draw-only controls kept 603 reallocations each, leaving raster retry cost unknown.

*Pressure candidate.* Estimates now include direct compressed staging, decode scratch and SHM damage. Freeing stale images triggers retry. After 250 ms the server may evict all holders of one stale image if each was write-blocked for 250 ms. Unresolved pressure permits producer disconnect after one second. In the #repo("tests/test_server_pressure.c", [regression]) four viewers survived the grace period, the server then evicted one and three ACKed the next frame. Resize drops deferred pixels but releases SHM.

With four viewers stalled on successive full frames on 30 MiB Linux pipes, the old server lost producers on updates six (832 × 832) and four (1024 × 1024). A responsive spectator verified ten commits in all 12 candidate runs (two sizes, two pause patterns, three repeats). Without resumption one and two viewers respectively were evicted. At both sizes the first viewer returning 83 ms into update six received correct commits 1, 5 and 10.

*Idle shell.* Private software Xvfb ran one managed viewer then added a read-only viewer, settling three seconds before each ten-second sample. Two runs/server followed current, pinned, pinned, current order with identical clients and supervisor. A saved earlier draw validator matched pinned SDK and server sources. The #repo("tools/bench/baseline.patch", [patch]) reconstructs pre-compression from `v0.3.0-rc3` (RC1–RC3), distinct from post-M7 and frozen private beta. Two fresh builds matched the original 35-file manifest digest. Server, pipe server and SDK archive matched bytewise per role on the same toolchain.

Linux thread scheduler time totaled 3.35–4.31% of one core alone and 6.72–7.03% combined for current viewers. Voluntary switches approximating wakeups rose from 885–895 to 1,790–1,808/s. Six seconds separately gave 5,412 one-millisecond SDL delays and 5,411 switches for one viewer. Across eight windows supervisor time was 2.92–5.06 ms/window. Terminal and server recorded no CPU or switches. Successful `sendmsg`, `readv` and `recvmsg` bytes stayed flat. Short samples exclude X server cost and establish neither power nor server-version savings.

The #repo("tools/bench/native/visible.cpp", [native probe]) `visible idle` samples one local viewer’s threads around ten quiet seconds then times keys to pixels after 300–330 ms pauses. It omits supervisor and may miss transient threads.

*Idle waits.* After 250 ms idle (two four-second intervals/setting), managed CPU used 4.40% of one core with original sleep, 1.46% with 4 ms socket polling and 3.75% with 2 ms SDL waits. Poll misses SDL wakeups (local first-key dispatch p95 1.30 to 4.20 ms). SDL misses socket wakeups (median unsolicited local SSH output to draw dispatch 1.94 to 2.36 ms, reversed repeat 1.86 to 2.35 ms). With 100 samples/case/setting after warmup and variable shared-load pixel times neither consistently preserved responsiveness.
== Startup and Session Reliability
*Local startup.* Timing fresh default CLI processes from before fork (12 observations each) gave median exits of 4.74 ms for help and 4.85 ms for empty list. Visible Xvfb content took 98.36 ms for empty picker and 370.67 ms for running terminal attach. Two fresh-manager launches with empty viewer caches took 746 and 910 ms. The probe did not flush host caches.

*Renderer choice.* In the earlier standalone `n2t-picker`, All and Running used the overridable hints `SDL_RENDER_DRIVER=software` and `SDL_FRAMEBUFFER_ACCELERATION=0` only on X11. Before shared grid configuration, five randomized post-warmup Xvfb rounds (X11 software GL, fixed All rows) cut median mapping from 251 to 40 ms with both hints. Median RSS 450 ms later fell from 106 to 14 MiB. Either hint alone stayed near 106 MiB. Noisy spawn-to-`MapNotify` excludes discovery and Python and measures neither first paint nor final CLI latency.

Two alternating attachments per terminal across six sessions favored both hints in all six pairs. Median green marker time fell from 284.89 to 90.12 ms (first default 689 ms with fresh shader cache). X11 readback includes scheduling and polling and establishes neither input readiness nor physical GPU performance.

Six warm-cache attachments/configuration gave Xvfb medians of 466 ms at defaults, 487 ms software only and 172 ms with both. Nested Wayland gave 892 and 926 ms then failed startup without framebuffer acceleration. Both used Mesa llvmpipe. Software rendering alone still presented via OpenGL. All 30 timed attachments repainted after input and detached by shortcut. Managed picker and app tabs keep SDL defaults.

*SSH sharing.* After a warmup pair, ten alternating pairs compared fresh and multiplexed local pipe SSH with running manager and detached terminal. First list took 165.4 versus 188.5 ms including master creation for sharing. Repeat list median fell from 196.4 to 30.4 ms and close through CLI exit from 204.3 to 98.5 ms, both improving every pair. Read-only attach still needed management and bridge. Saving two authentications yielded software Xvfb marker medians of 632.1 versus 634.7 ms. Only six favored sharing, insufficient for WAN first-paint estimates.

In the headless pipe #repo("tests/native/ssh_cli.cpp", [local OpenSSH test]), listing created a persistent master. Removing the only private client key still allowed management and writer/spectator frames. Closing the master broke both listing and viewing authentication independently. Passwords and idle expiry remain untested.

*Reattachment.* Cutting the Xvfb bridge in the #repo("tests/native/ssh_cli.cpp", [pipe-connected OpenSSH fixture]) restored a writer in place with one lease. Only post-recovery input reached the PTY. Spectators stayed read-only. Tests rejected same-name/ID replacement, detached during stalled negotiation and manually restored a survivor after retry exhaustion. Timeouts start at detection so silent stalls may last longer.

Replacing an inactive tab, cutting the active bridge and blocking management while allowing a new bridge exposed cached-name selection by shortcut. Refusing switches on failed refresh reduced replacement green pixels from 675 to zero. Remote refresh and Tree lookup now time out after two seconds even when connected. One stalled Tree detach fell from 15.15 s to 2.11 s without leftover leases. Sequential release can still take two seconds/tab. Management check and attachment remain separate.

*Early exit.* `SURFACE_CONFIGURE` can precede shell startup. Accepting first commit alone misclassified all 36 short launches across three fixtures. The #repo("tools/cli/native/manager.cpp", [supervisor]) initially watched 80 ms after configuration. Linux process descriptors where available allow early wake on exit.

Across 12 alternating pairs/case, fresh detached terminal median CLI time changed from 139.82 to 140.06 ms. With running manager, failure medians fell from 91.06 to 13.74 ms for `/bin/false` and 90.94 to 40.15 ms for a live-marker mimic exiting after 25 ms. Both builds rejected all 48 failures including missing executable and `/bin/true`.

Delaying a missing shell by 300 ms caused four premature successes. For the #repo("plugins/term/main.c", [terminal]), the supervisor now starts its 80 ms watch at the first commit on the configured surface, after the PTY child passes its execution check. Other plugins retain configuration timing. All four repeats rejected the missing shell after attempted execution. Later exits remain possible.

To exclude detached producers’ replayed frames from launch checks, rooms retaining surfaces report at least one client and stay outside the empty pool. Before shell start the terminal sends its surface ID privately for supervisor comparison against the committing producer. Failed launches previously consumed slots. For newly created rooms the supervisor now explicitly detaches its launch spectator. On detach or disconnect the #repo("server/n2t_server.c", [server]) reclaims cancelled rooms without attachments or surfaces. New attachment cancels reclamation. Existing rooms survive failed launches. Cleanup requires detach delivery.
== Desktop Integration and Reproducibility
*Wayland.* Live checks covered Firefox, Chromium, Qt Designer, zathura, foot, mpv and SDL3. All 28 test binaries passed, including #repo("tests/test_wl.c", [the bridge test]), with zero build warnings.

*Migration.* As of 17 December 2026, S1, M0–M6, M7.2 and M7.3 were complete. All stock suites passed post-review including `smoke-ssh-loss`. M0 distinguishes retained measurements from desktop observations lacking traces. M1–M2 verified #repo("tests/test_m1_3_discovery.sh", [executable discovery]) and #repo("tests/test_m2_split.sh", [SSH reconnection]) with destination-only installation. M3–M4 #repo("protocol/tests/check.sh", [tested]) negotiated operations, server desktop layout and routed input. M5–M6 exercised replaceable commands, picker and tabs with #repo("tests/test_m6_2_external.sh", [independent Python peers]).

M7.2 distinguished #repo("docs/guide.md#persistence-and-ssh", [normal close, detach and viewer loss]). The #repo("tests/test_m7_3_install.sh", [M7.3 installation test]) rebuilt a source ZIP on Linux. The relocated core started and stopped without graphics linkage. The desktop selected 14 standard plugins on a host with CEF. After web and PDF removal, all eight external checks passed. Both viewers recovered the same counter surface and value. These functional checks do not measure physical display latency or live WAN performance.
#figure(result-table(
  (1fr, auto, auto, auto), (left, right, right, right),
  ([*Measurement (ms)*], [*M0*], [*Initial M7*], [*17 Dec retest*]),
  (
    [Local decoded echo p50, Zstd off], [0.477], [1.806], [0.472],
    [Running to selection], [726.33], [2,874.43], [794.58],
    [Overview to first preview], [1,465.21], [3,642.74], [1,704.73],
  ),
), caption: [Local echo and delayed SSH timings (one sample per SSH result).]) <m7-results>
Consolidating SSH requests yielded 3.62× faster Running and 2.14× faster Overview relative to initial M7 in the 17 December retest (@m7-results). Each SSH result is one sample. Instrumentation attributed 92% of the fast/slow after-idle Xvfb key gap to presentation scheduling.

*Grid and input.* On software Xvfb a repeated lowercase m shared a cached glyph across terminal, Neovim and tab labels through switching. Host default Adwaita Mono used 16 px and 10 × 20 cells, local Iosevka NFM 29 px and 15 × 37. Picker spacing and faces matched. Both Overview paths reused textures during search. These checks cover rendering and caching only.

The managed picker builds launch forms from the #repo("plugins/picker/catalog.c", [app catalog]). In earlier tests of the standalone picker on Qt Wayland under Xvfb, GTK portal and Zenity returned file and folder paths and preserved editing after cancellation. The #repo("tests/native/tabs.cpp", [tab suite]) checked Foot selection colors and right Ctrl+Space then `c`. Under headless labwc at scale 1 on Hyprland 0.57.2 the #repo("tests/test_hyprland_headless.sh", [focused window test]) measured 15 × 37 pixel cells and opened a tab without keyboard leave. Separate tests covered both Ctrl keys, all 16 palette entries, selection, block cursor and pointer visibility. Physical desktop input remains unverified.

*Sandbox.* On Linux Landlock ABI 11, #repo("tests/test_sandbox.c", [enforcement tests]) verified `EACCES` for `/etc/passwd`, working `getcwd()` and inherited descriptors, and byte-identical `n2t-pdf` rendering of all 18 pages of the paper version tested.

*Loss and reconnect.* In fresh namespaces the #repo("tests/native/network_loss.sh", [Linux loopback test]) applied 1% netem loss to TCP raster replay. Three runs dropped 493, 483 and 552 packets versus zero in controls. Both conditions saw retransmissions. Raw and Zstd viewers each completed three rounds/run of tiny, noisy and full updates with reference pixels, application bytes and tile counts throughout. This covers connected TCP only.

*Source capture.* The #repo("tools/dist.sh", [packager]) collects working sources, generated bindings, native tests and benchmarks. Review the #repo("docs/guide.md#packaging", [manifest]) before capture. `make dist` adds pinned Ghostty sources, the paper and datasets to `build/dist/n2t-snapshot.tar.gz` and writes a SHA-256 sidecar. The archive extracts under `n2t-snapshot/`. Normalized order, timestamps and ownership allow byte comparisons for unchanged inputs. Binaries depend on external libraries and toolchains.

The smaller `make package` outputs omit Ghostty sources and the paper. GitHub Releases distribute the plain `n2t-source.zip`, an executable ZIP (`n2t`) and their checksums. The POSIX shell launcher can use a compatible binary bundle or cache a source build under the user’s cache directory.

*Historical reproducibility.* Both frozen archives initially passed checksum verification. After the build directory disappeared, eight recaptures failed to match the only surviving digest (v0.2.0). Current sources cannot recreate that release. A simulation of the revised #repo("Makefile", [cleanup recipe]) preserved distributions.
== Scope and Limitations
*Comparability.* P7.2 covers one host, viewport, link profile and viewer with one outstanding action. Compare representations within transports. Remote text viewers and remote raster producers make WAN latencies incomparable. Three scripted runs give limited tail and per-process resource evidence. Pooled percentiles cannot establish sustained behavior and periodic RSS can miss peaks. P7.2 excludes optical presentation, GPU, browser, physical WAN, encrypted TCP, loss and congestion. No general raw/LZ4/Zstd break-even follows across content, damage rates and speeds.

*Endpoints.* @path-evaluation uses one host, viewer, small rectangle and outstanding interaction. Prompt ACKs maintain eligibility, excluding join, resize and backpressure snapshot costs. Proxies omit TCP handshake emulation, packet overhead, jitter, loss and congestion. Headless Python bypasses the C SDK and excludes app rendering, monitor presentation, scaling, resource use in the main comparison and live WAN behavior. @sdk-evaluation uses separate local workloads. @codec-evaluation isolates payload trade-offs under its stated conditions.

*Deployment.* Linux evidence spans X11, nested Wayland, separate browser and CEF paths. Durable sessions, per-session user authorization, sustained multi-viewer performance and WAN outage recovery remain open. M7.1 still needs physical Hyprland tests, hardware key-to-display latency and live WAN validation.
= Future Work
*Measurement.* Compare joins and stalls with uninterrupted replay for snapshot frequency and cost. Test concurrent input bursts for skipped commits and queue delays. Isolate viewer decoding from key timing under current scheduling. Trace startup and presentation across layers @xtrace with Wayland `wp_presentation` feedback @wp-presentation and test further picker startup consolidation @nfsv41.

*Protocol and trust.* The #repo("docs/research.md", [remaining research proposals]) include QUIC streams and unreliable datagrams for head-of-line isolation and roaming @quic @quic-datagram, and bounded raster scroll blits (`CopyRect`) @thinc @rfb. Offline evaluation of speculative echo remains open @client-speculation.

Repeat M7 fixtures with 30 alternating baseline/prototype launch pairs per profile on one host. Separate fresh and multiplexed SSH, retaining Unix and unshaped pipe SSH controls. Publish raw samples, median, p95, failures, directional bytes/action and CPU/viewer. Verify on real WANs and use a USB input generator and light sensor @feedback-delay for physical display timing.
= Conclusion
A viewer can rejoin because the producer keeps running and the server retains its latest display. Acknowledgments let the server send less data between snapshots. Structured text reduced viewer traffic, and raster damage saved bytes on both legs in separate trials. For page pixels, Zstd beat gzip on size and CPU while LZ4 used less CPU at the cost of more bytes. Live two-host playback worked, but the longer runs fell short of 60 fps. Physical display measurements remain essential.
