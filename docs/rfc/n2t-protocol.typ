#import "rfc.typ": *

#show: rfc.with(
  draft: "draft-n2t-protocol-01",
  workgroup: "n2t project",
  front-left: ("n2t project", "Project Draft 01"),
  header-left: "Draft 01",
  footer-center: "Work in progress",
  authors-front: (("n2t contributors",),),
  authors: "n2t contributors",
  date: datetime(year: 2026, month: 12, day: 16),
  title: [The n2t Binary Wire Protocol],
  short-title: [n2t Binary Wire Protocol],
)

#unnumbered(outlined: false)[Abstract]

A plugin draws into a canvas called a surface. A session server
keeps the latest committed drawing commands and pixels for each
surface. Viewers can join later, see that state and receive updates
at different rates. Authorized viewers can send input back through
the server. This draft defines the messages on both connections.

#unnumbered(outlined: false)[Status of This Memo]

Draft 01 documents the version 1.2 wire format and the reference
implementation's transport bindings. The direct TCP encryption
mode is project-specific. This document has no IETF standing.

The schema in `protocol/n2t.json` defines wire layouts, opcodes and
capability values @Schema. This RFC specifies the behavior and
interoperability requirements implemented by `server/n2t_server.c`
@Server. For wire changes, update the schema, regenerate bindings,
revise this RFC and update the checks in `protocol/tests/check.sh`.

#unnumbered(outlined: false)[Versions and Scope]

Version 1.0 covers surfaces, input, composition within a session
and retained delivery. Version 1.1 adds optional destination-scoped
catalog, lease, session and continuation operations. Version 1.2
adds per-viewer desktops, source-specific input, visibility reports,
GPU links and terminal automation. It supports H.264 for remote
viewers and opaque RGB8 tiles for remote viewers and spectators.
Peers can negotiate draw prefixes and SHM_REPLAY even below minor 2.

Use only negotiated operations within the connection’s grant.
Plugin installation, shortcut registration and the bundled SDL
viewer’s private tab coordination are outside this specification.
Future extensions require separate specification and interoperability
tests.

#toc()

= Overview

A session groups surfaces. The plugin that creates a surface is
its owner. Each peer connects to the server and negotiates a
version, capabilities and payload limit (see @setup). The example
below uses the basic session operations after both handshakes.

#artwork(caption: [A viewer joins after the first commit])[ ```
 Owner                    Server                    Viewer
   |-- SESSION_CREATE ----->|                          |
   |<- SESSION_CREATE (id) -|                          |
   |-- SURFACE_CREATE ----->|                          |
   |<- SURFACE_CREATE (id) -|                          |
   |-- RASTER_TILE -------->| stage pixels             |
   |-- FRAME_COMMIT 1 ----->| retain pixels            |
   |                        |<-- SESSION_ATTACH -------|
   |                        |--- SURFACE_CONFIGURE --->|
   |                        |--- RASTER_TILE --------->|
   |                        |--- FRAME_COMMIT 1 ------>|
   |                        |<-- FRAME_ACK 1 ----------|
   |<---- KEY_EVENT --------|<-- KEY_EVENT ------------|
``` ]

Each arrow represents one message (a wire frame). A display
update can span several messages. RASTER_TILE stages pixels and
FRAME_COMMIT publishes the staged changes to one surface.
The example omits titles and assumes the viewer can send input.

An attachment selects a surface for display. Its delivery window
limits how many commits can await acknowledgment (FRAME_ACK).
A slow viewer can catch up with a snapshot of the latest state
without asking the owner to redraw (see @updates).

For message layouts, see @opcodes. For connection setup, start
with the transport binding in @transports, then follow @setup.

== Conventions and lifetime

MUST and MUST NOT express requirements. SHOULD expresses a
recommendation and MAY permits an option. On a fatal error, close
the connection and release its resources. On disconnect, the
server drops the peer's attachments and destroys its surfaces,
including pending and committed data. Sessions and other peers' surfaces
can survive. The server keeps session state in memory.

= Frame Format

An n2t frame carries one message. All multibyte fields use
little-endian order and all fields are packed. The offsets in
@frame-layout count octets from the start of the frame.

#artwork(caption: [Frame header and payload])[```
 Offset    0               4        6        8          12
           +---------------+--------+--------+----------+---------
           | payload_len   | opcode | flags  | target_id| payload
           | u32           | u16    | u16    | u32      | ...
           +---------------+--------+--------+----------+---------
```] <frame-layout>

The payload length excludes the 12-octet header and ranges from
0 through 16,777,216 inclusive. Check the header and applicable
limit before accepting the body. Byte-stream reads can return
partial frames. Global targets use zero. Session and surface
targets use nonzero IDs in the indicated namespace.

Unsigned types u8, u16, u32 and u64 specify widths in bits.
Signed i16 and i32 use two's complement. The f32 type uses IEEE
754 binary32. A bytes field consists of a u32 count followed by
that many octets. A string is a counted UTF-8 byte sequence
without a terminator. Server text validation also rejects
embedded NUL in fields such as names, topics and text input.
Boolean fields use 0 or 1. A fixed message payload ends after
its last field.

== Flags

```
 Mask     Name               Use
 0x0001   COMPRESSED_LZ4     One LZ4 block in RASTER_TILE.pixels
 0x0002   COMPRESSED_ZSTD    RASTER_TILE pixels or DRAW_LIST replay
 0x0004   HAS_FD             Descriptor after SHM_ATTACH or GPU_LINK
 0x0008   END_OF_FRAME       Marks FRAME_COMMIT
 0x0010   ZSTD_PREFIX        Base sequence for Zstd DRAW_LIST
```

Set only flags applicable to the opcode. Set HAS_FD on SHM_ATTACH
and GPU_LINK. Set END_OF_FRAME on FRAME_COMMIT. The server and native SDK
reject a missing END_OF_FRAME on a commit or its presence
on any other opcode. COMPRESSED_LZ4 and COMPRESSED_ZSTD are
mutually exclusive and each requires its matching capability.
ZSTD_PREFIX MUST appear only with COMPRESSED_ZSTD on DRAW_LIST.
With neither codec set, pixels are raw. LZ4 uses a raw block @LZ4
and Zstd uses a single ordinary frame @RFC8878.

== Errors

The server treats unknown opcodes, invalid flags or wire fields,
handshake violations and payload-limit violations as fatal.
It normally sends an ERROR before closing when n2t framing is
available. An ERROR has a signed, negative errno-style code, the
failed opcode when known (zero when unavailable), and an empty
message in the current server. Numeric errno values are platform
dependent. Errors such as denied access, missing objects, conflicts
and exhausted object quotas can leave a connection open. Failure
handling for SHM_ATTACH is fatal. ERROR has no fatality field.
Transport failures can close the connection without an n2t ERROR.

= Message Opcodes <opcodes>

Each entry gives the opcode, message name and target, followed
by fields in wire order. A dash denotes an empty payload.
Unlisted opcodes are reserved.

== Control

```
 0x0001  HELLO  global
    magic:u32 major:u16 minor:u16 caps:u64 role:u8 name:string
 0x0002  HELLO_ACK  global
    magic:u32 major:u16 minor:u16 caps:u64 role:u8 client_id:u32
 0x0003  PING  global
    nonce:u64
 0x0004  PONG  global
    nonce:u64
 0x0005  ERROR  global
    code:i32 failed_opcode:u16 message:string
 0x0006  CAPABILITIES  global
    caps:u64 max_payload_len:u32
```

The server replies to PING with PONG containing the same nonce.
It accepts PONG without a reply and closes on incoming ERROR.

For a desktop output, the reference server queues any deferred
DESKTOP_SCENE before PONG. After sending native focus gain, the
viewer waits for its matching PONG before sending pending clipboard
text with the latest input epoch.

== Lifecycle

```
 0x0101  SESSION_CREATE  global
    session_id:u32 name:string
 0x0102  SESSION_LIST  global
    -
 0x0103  SESSION_LIST_REPLY  global
    sessions:bytes
 0x0104  SESSION_ATTACH  session
    read_only:u8
 0x0105  SESSION_DETACH  session
    -
 0x0110  SURFACE_CREATE  session
    surface_id:u32 width:u32 height:u32 scale:f32
 0x0111  SURFACE_DESTROY  surface
    -
 0x0112  SURFACE_CONFIGURE  surface
    width:u32 height:u32 scale:f32
 0x0113  SURFACE_TITLE  surface
    title:string
 0x0114  SURFACE_ATTACH  surface
    -
 0x0115  SURFACE_DETACH  surface
    -
```

The server assigns nonzero client, session and surface IDs unique
among live objects in each namespace. Use zero for the new ID in
SESSION_CREATE and SURFACE_CREATE requests. The server replies in
request order with the same opcode and the assigned ID. A session
creator joins implicitly. PLUGIN members create surfaces, and
the connection that creates a surface owns its producer operations.

SESSION_ATTACH joins a session. For VIEWER and SPECTATOR, it
also attaches the existing surface trees, and new surfaces
are attached as they appear. SURFACE_ATTACH selects a surface
and its embedded descendants. SURFACE_DETACH deselects one
surface. SESSION_DETACH drops that session's surface attachments.
The server sends SURFACE_DESTROY to attached viewers when a
surface is destroyed. There is no separate reply for a successful
attach or detach.

SESSION_LIST_REPLY.sessions concatenates session_info records
until the bytes field ends. Each record contains session_id (u32),
name (string) and clients (u32), in that order. The server lists
sessions globally and sends the list in one reply. SESSION_ATTACH
uses a Boolean read_only field.

== Rendering <rendering>

```
 0x0201  DRAW_LIST  surface
    commands:bytes
 0x0202  RASTER_TILE  surface
    x:i32 y:i32 w:u32 h:u32 format:u16 stride:u32 pixels:bytes
 0x0203  SHM_ATTACH  surface
    buffer_id:u32 offset:u64 size:u64 width:u32 height:u32
    stride:u32 format:u16
 0x0204  FRAME_COMMIT  surface
    sequence:u64
 0x0205  FRAME_ACK  surface
    sequence:u64 max_in_flight:u32
 0x0206  SHM_DAMAGE  surface
    buffer_id:u32 x:i32 y:i32 w:u32 h:u32 sequence:u64
 0x0207  SHM_RELEASE  surface
    buffer_id:u32
 0x0208  GPU_LINK  surface
    link_id:u32
 0x0209  GPU_READY  surface
    link_id:u32
 0x020a  GPU_RETIRED  surface
    link_id:u32
 0x020b  H264_FRAME   surface
    sequence:u64 base_sequence:u64 width:u32 height:u32 packet:bytes
 0x020c  H264_FAILED  surface
    sequence:u64 width:u32 height:u32
```

Owners send DRAW_LIST, RASTER_TILE and FRAME_COMMIT to the server.
The server sends these messages to viewers. Only the server sends
H264_FRAME to a viewer. The viewer replies to a video commit with
FRAME_ACK on success or H264_FAILED on decode failure.

For shared memory, the owner sends SHM_ATTACH and SHM_DAMAGE and
the server returns SHM_RELEASE. With SHM_REPLAY the server sends
the same two messages to the viewer, which returns SHM_RELEASE.
Only the server sends GPU_LINK and GPU_READY to the owner and
viewer (@gpu-link). Only the owner returns GPU_RETIRED.

Viewers send FRAME_ACK to the server. Ordinary owners do
not receive it. For an authorized private desktop UI stream,
the server forwards a validated viewer FRAME_ACK to the owning
producer, replacing the output-local stream ID with the producer’s
surface ID. The producer may use the acknowledged sequence to gate
stop confirmation. An ACK does not certify physical display.

== Events

```
 0x0301  KEY_EVENT  surface
    hid_usage:u32 modifiers:u16 action:u8
 0x0302  TEXT_INPUT  surface
    text:string
 0x0303  POINTER_EVENT  surface
    x:f32 y:f32 button:u16 action:u8 modifiers:u16
 0x0304  SCROLL_EVENT  surface
    dx:f32 dy:f32 modifiers:u16
 0x0305  RESIZE_EVENT  surface
    width:u32 height:u32 scale:f32
 0x0306  FOCUS_EVENT  surface
    focused:u8
 0x0307  CLIPBOARD_SET  surface
    mime:string data:bytes
 0x0308  CLIPBOARD_GET  surface
    mime:string
 0x0309  CLIPBOARD_DATA  surface
    mime:string data:bytes
 0x030a  VISIBILITY_EVENT  surface
    visible:u8
 0x030b  KEYMAP  surface
    levels:bytes
```

Viewer input targets a surface attachment. The server routes
eligible input to the surface owner and reports effective
focus and viewport changes with FOCUS_EVENT and RESIZE_EVENT.
With KEYMAP negotiated, a writer MAY send the current layout
on attachment, focus and layout changes. Route as keyboard input
only to an owner negotiating KEYMAP. The 784 bytes contain four
little-endian u32 values per USB keyboard usage in ascending order
for 4 through 39, 44 through 49, 51 through 56 and 100. Levels
are base, Shift, AltGr and Shift+AltGr. Right Alt selects AltGr
when present. Zero denotes an absent symbol. Reject other lengths,
maps without a base symbol, non-scalar values and C0, DEL or C1
controls. An update replaces the previous layout for the display.

KEY_EVENT.hid_usage is a u32 forwarded unchanged. The SDL
viewer sends a bare usage. The reference terminal accepts both
a bare usage and a usage with keyboard page 7 in the upper
16 bits (Enter is 0x28 or 0x00070028). It does not strip
other pages. TEXT_INPUT carries committed text separately.

With N2T_CAP_VISIBILITY negotiated, the server sends VISIBILITY_EVENT
to the surface owner on creation and whenever visibility changes.
Set visible to one if any live view presents the surface, including
a preview, and zero otherwise. Defer an initial zero for a managed
root until its first commit. FOCUS_EVENT remains independent and
focus starts false. Peers without VISIBILITY retain focus reporting.

By default the Wayland and X11 bridges run at full rate with
visible and focused both set. Visible but unfocused surfaces use
bg_fps (default 2). Hidden surfaces pause with no steady-state
DMA-BUF readbacks or X11 captures. Wayland signals suspended to
xdg_toplevel version 6 or later. Returning to visible triggers an
immediate full refresh. Disabling throttling bypasses the pause.

CLIPBOARD_SET replaces the session clipboard. A surface owner with
N2T_CAP_SHARING may publish text/plain;charset=utf-8. The server
forwards SET unchanged only to a sole focused writer authorized to
read when the payload fits. With multiple focused writers, the
value remains available through GET. SET carries no viewer ID,
so focus at delivery determines the recipient even if focus
changed during the copy. This unsolicited SET does not answer
CLIPBOARD_GET. Only an authorized GET matching the stored MIME
receives CLIPBOARD_DATA. A surface owner using N2T_CAP_SHARING
may request text/plain;charset=utf-8 on behalf of the focused
viewer only when the last SET targeted that surface.

== Composition

```
 0x0401  COMPOSE_EMBED  surface
    child_id:u32 x:i32 y:i32 w:u32 h:u32 z:i16
 0x0402  COMPOSE_REMOVE  surface
    child_id:u32
 0x0403  SHARE_POLICY  session
    read_only:u8 resize_policy:u8
 0x0404  CURSOR_PRESENCE  surface
    client_id:u32 x:f32 y:f32 color:u32 visible:u8 name:string
```

== Managed terminal owner (minor 2) <term-owner>

```
 0x0410  TERM_CAPTURE_REQUEST  surface
    client_id:u32 request_id:u32 lines:u32 scrollback:u8
 0x0411  TERM_CAPTURE_REPLY  surface
    client_id:u32 request_id:u32 text:string
 0x0412  TERM_EXIT  surface
    exit_code:u8 signal:u8
```

These messages require TERM_AUTOMATION, zero flags and the
managed terminal's root surface. Only the bound producer that
owns the root may reply. The server forwards an authorized
capture request (@capture) with the requester's client_id.
The owner MUST echo both IDs in TERM_CAPTURE_REPLY.

After its final frame, the owner sends TERM_EXIT once if child
status is available and waits for the server to echo it before
disconnecting. A nonzero signal requires exit_code zero. The
server can defer the echo until it publishes a new launch.

== Publish and Subscribe

```
 0x0501  EVENT_SUBSCRIBE  session
    topic:string
 0x0502  EVENT_UNSUBSCRIBE  session
    topic:string
 0x0503  EVENT_PUBLISH  session
    topic:string payload:bytes
```

Pub/sub is session-scoped and available to members. Topics are
case-sensitive UTF-8 names of 1 through 256 octets. A subscription
such as `cwd.*` matches one nonempty component after the prefix,
for example `cwd.changed`. The server allows 128 subscriptions
per client per session. The ordinary broker forwards each publication
once to each matching subscriber, excluding the publisher. It keeps
no publication history and sends no delivery acknowledgment.

Managed terminal producers with PUBSUB bypass the broker. The
server discards `cwd.changed` and accepts only `term.activity`
with one state octet (0 IDLE, 1 WORKING, 2 ATTENTION, 3 DONE,
4 ERROR). It retains the current state per launch.

For each visible launch, active SESSION_WATCH clients with
DESKTOP_LAYOUT and PUBSUB receive changes without subscribing
to the topic. After a session snapshot they also receive current
non-IDLE states. The server targets each `term.activity` update
to the session and sends the 16 launch UUID octets followed by
the state octet.

Only the current writable desktop manager watching this way may
publish `term.activity.ack` with zero flags. Echo the session
target and all 17 payload octets. The session and UUID MUST match
the visible launch of the focused writer. The echoed state MUST
match the current state and be ATTENTION, DONE or ERROR. The
server ignores stale acknowledgments. On a match it sets IDLE
and forwards the acknowledgment to the focused surface owner.

== Catalog and session management (minor 1 and later)

These operations use global targets and zero flags. Managed
listing and attachment are separate from SESSION_LIST and
SESSION_ATTACH.

```
 0x0600  MGMT_ERROR  global
    request_id:u32 failed_opcode:u16 code:u16 message:string
 0x0601  CATALOG_LIST  global
    request_id:u32 generation:u64 offset:u32
    priority_id:string
 0x0602  CATALOG_REFRESH  global
    request_id:u32
 0x0603  CATALOG_REPLY  global
    request_id:u32 generation:u64 next_offset:u32
    entries:bytes
 0x0610  SESSION_LAUNCH  global
    request_id:u32 generation:u64 plugin_id:string
    name:string argv:bytes cwd:string cols:u16 rows:u16
    persistent:u8 mode:u16 grace_seconds:u32
 0x0611  SESSION_LIST_MANAGED  global
    request_id:u32
 0x0612  SESSION_WATCH  global
    request_id:u32 enable:u8
 0x0613  SESSION_SNAPSHOT  global
    request_id:u32 sessions:bytes
 0x0614  SESSION_EVENT  global
    watch_id:u32 sequence:u64 change:u16 reason:u16 row:bytes
 0x0615  SESSION_ATTACH_MANAGED  global
    request_id:u32 session_id:u32 launch_id:bytes mode:u16
 0x0616  SESSION_RENEW  global
    request_id:u32 session_id:u32 launch_id:bytes lease:bytes
    mode:u16
 0x0617  SESSION_VIEW_REPLY  global
    request_id:u32 row:bytes mode:u16 lease:bytes
    ttl_seconds:u32 prefix:string
 0x0618  SESSION_RELEASE  global
    request_id:u32 session_id:u32 launch_id:bytes lease:bytes
    reason:u16 save_history:u8 prefix:string deferred:u8
 0x0619  SESSION_RELEASED  global
    request_id:u32 persistent:u8 ended:u8 history:u16
 0x061a  SESSION_RENAME  global
    request_id:u32 session_id:u32 launch_id:bytes name:string
 0x061b  SESSION_SET_PERSIST  global
    request_id:u32 session_id:u32 launch_id:bytes action:u16
 0x061c  SESSION_STOP  global
    request_id:u32 session_id:u32 launch_id:bytes
 0x061d  SESSION_RESULT  global
    request_id:u32 row:bytes
 0x061e  SESSION_HISTORY_GET  global
    request_id:u32
 0x061f  SESSION_HISTORY_REPLY  global
    request_id:u32 revision:u64 kind:u16 session_id:u32
    launch_id:bytes mode:u16 prefix:string
 0x0620  SESSION_CONTINUE  global
    request_id:u32 revision:u64 launch_id:bytes
    allow_relaunch:u8
 0x0621  SESSION_CAPTURE  global
    request_id:u32 session_id:u32 launch_id:bytes
    lines:u32 scrollback:u8
 0x0622  SESSION_CAPTURE_REPLY  global
    request_id:u32 text:string
```

Record sequences contain no padding or item count. Decode whole
records until the byte field ends. The argv sequence contains
text_item records, entries contains catalog_item records and
sessions contains managed_info records. Each row field starts
with exactly one managed_info. The server MAY append one
two-octet TERM_EXIT payload (@term-owner) inside the row only
for an EXITED or EXPIRED SESSION_EVENT when the watcher negotiated
TERM_AUTOMATION. Require progress and exact consumption.
Reject invalid UTF-8, NUL, trailing bytes, unknown enum values
and Boolean values other than zero or one. Preserve all 64 bits
of revisions, generations and sequences.

```
 text_item
    value:string
 catalog_item
    plugin_id:string tier:string origin:string
    metadata_source:string state:u16 diagnostic:string
    descriptor:string
 managed_info
    session_id:u32 launch_id:bytes name:string
    plugin_id:string persistent:u8 viewers:u32 writers:u32
    expiring:u8 expires_in:u32 managed:u8
```

The following values apply to the corresponding fields. Change
uses session_change. Event reason uses end_reason and release
reason uses release_reason. Error code uses mgmt_code.

```
 mgmt_code
    1=UNSUPPORTED 2=DENIED 3=NOT_FOUND 4=STALE_LAUNCH
    5=CONFLICT 6=INVALID_ARGUMENT 7=CATALOG_CHANGED
    8=INCOMPATIBLE 9=SPAWN_FAILED 10=EARLY_EXIT
    11=START_TIMEOUT 12=LEASE_GONE 13=MODE_MISMATCH
    14=HISTORY_CHANGED 15=NO_HISTORY 16=NOT_RUNNING 17=BUSY
    18=LIMIT 19=INTERNAL
 catalog_state
    0=SELECTED 1=CONFLICT 2=OVERRIDDEN 3=BROKEN 4=INCOMPATIBLE
    5=RESERVED 6=DEFERRED
 view_mode
    0=NONE 1=WRITER 2=SPECTATOR 3=PREVIEW
 persist_action
    0=PIN 1=UNPIN 2=TOGGLE
 release_reason
    0=CLOSE 1=DETACH 2=LOST
 session_change
    0=CREATED 1=UPDATED 2=RENAMED 3=PINNED 4=EXITED 5=EXPIRED
 end_reason
    0=NONE 1=CLOSED 2=STOPPED 3=APP_EXIT 4=TIMEOUT
 history_kind
    0=EMPTY 1=LIVE 2=RELAUNCH
 history_result
    0=UNCHANGED 1=SAVED 2=SUPERSEDED
```

=== Correlation and errors

Start request_id above zero, increase it with each request and
reconnect before it wraps. Each request gets one terminal reply while connected.
Use the request ID and expected type, even with interleaved
events and out-of-order replies. The following table abbreviates
`SESSION_` on both sides.

```
 CATALOG_LIST, CATALOG_REFRESH       CATALOG_REPLY
 LIST_MANAGED, WATCH                 SNAPSHOT
 LAUNCH, ATTACH_MANAGED, RENEW,
 CONTINUE                            VIEW_REPLY
 RELEASE                             RELEASED
 RENAME, SET_PERSIST, STOP           RESULT
 HISTORY_GET                         HISTORY_REPLY
 CAPTURE                             CAPTURE_REPLY
```

MGMT_ERROR replaces the terminal reply on failure. Match both
the ID and failed_opcode. Its portable positive code determines
recovery. The message MUST omit secrets, child output and private
paths. Fit it to the payload limit less 12 octets on UTF-8
boundaries. Return UNSUPPORTED for a missing feature or raw
lifecycle action, DENIED for insufficient rights within a feature,
NOT_FOUND for an invisible or missing object and STALE_LAUNCH
for a visible ID with a different UUID. Return LIMIT before a
change if its reply cannot fit. Zero or reused request IDs,
invalid fields, direction, framing or handshake remain fatal.
Legacy ERROR never completes a management request. On disconnect
discard pending IDs and reconcile against a new snapshot before
acting. Never replay a mutation automatically.

=== Discovery and lifetime

CATALOG authorizes listing. Refresh also requires discovery
authority. Start with generation and offset zero. An optional
priority_id on that page prioritizes a probe after selection.
Use the nonzero generation and next_offset for subsequent pages,
ending at zero offset. A generation identifies immutable results.
Restart after CATALOG_CHANGED. Sort by plugin ID, tier and absolute
origin in UTF-8 byte order. Return complete entries only. Descriptor
is validated JSON matching the ID or empty. Only a selected app
can launch. Pass separate argv tokens and absolute destination cwd.
Grid dimensions are both zero or both positive. The host checks
provider identity, arguments, permissions and generation again.

LAUNCH reserves the label and pair privately. Publish only after
the bound producer commits its configured root within eight
seconds and survives another 80 milliseconds. Detached mode NONE
requires persistence, MANAGE and detach authority. Otherwise
launch as WRITER or SPECTATOR. The launch_id is a public UUIDv4
in 16 canonical octets. Use the exact pair for every subsequent
action. Raw rooms report managed zero and plugin ID raw. They
allow scoped viewing without lifecycle control.

LIST returns all visible ready rows. WATCH atomically replaces a
subscription with a new snapshot. Disabling returns an empty
snapshot. Events carry the enabling ID and a sequence starting
at one. Queue the initiating reply first. A gap requires a fresh
snapshot. Disconnect slow subscribers. EXITED and EXPIRED remove
the pair with its last live row. Only terminal events have a
nonzero reason.

VIEW controls acquisition, renewal and release. A random 24-octet
secret is bound to the verified view, pair and immutable mode.
NONE has empty lease and zero TTL. Local leases have zero TTL
and EOF means LOST. Remote full leases last 45 monotonic seconds.
Renew immediately before input and every ten seconds thereafter.
A rebound channel fences the former one. A preview receives
committed content without input, focus, clipboard, resize, history
or lifetime effects. Only writers and spectators count
as viewers for session lifetime.

MANAGE gates rename, persistence and stop with separate grants.
Labels are printable, nonblank, at most 1800 UTF-8 octets and
cannot consist solely of ASCII digits. Rename preserves identity.
A last CLOSE ends an unpinned app. DETACH requires both VIEW and
MANAGE and atomically pins a writer before release. Last loss or
unpin without full viewers starts grace. Show remaining seconds
rounded up. A pin or full view cancels grace. STOP invalidates
leases and history before termination and reap.

HISTORY scopes a private slot to a destination and caller.
Explicit CLOSE or DETACH can save a live pair, mode and prefix.
Only a last temporary writer close may save a private relaunch
recipe. A deferred release cannot overwrite a newer revision.
CONTINUE requires HISTORY and VIEW and compares both revision
and launch_id. LIVE reattaches only that instance. RELAUNCH
requires explicit consent and LAUNCH, revalidates the provider
and returns a new pair. EMPTY carries zero ID and mode and empty
launch_id and prefix.

=== Terminal capture (minor 2) <capture>

SESSION_CAPTURE requires both TERM_AUTOMATION and SESSION_VIEW.
The server checks that the session ID and launch UUID identify
a visible, live managed terminal whose producer negotiated
TERM_AUTOMATION. Only one capture may be pending per requester.

Set scrollback to zero for the viewport or one for the active
screen's history and live text. Set lines to zero for all text
or to N from 1 through 10,000 for the last N lines. The owner
returns at most 65,536 octets of NUL-free UTF-8 within its
payload limit, keeping the end of the text if necessary.

The server accepts a reply only from the root owner (@term-owner)
and matches the client, session and pending request IDs. It
rechecks visibility before sending SESSION_CAPTURE_REPLY. Return
DENIED if visibility was lost or LIMIT if the reply exceeds the
requester's payload limit.

== Desktop presentation and input (minor 2)

The server assigns one empty desktop to each admitted output.
A trusted host binds a PLUGIN manager to that output on a separate
channel. The channel selects the desktop. A role, desktop ID or
launch UUID alone grants no access. The output and
manager each accept payloads of at least 65,536 octets. Both
advertise the required capabilities before use.

A manager uses separately granted minor 1 operations to discover
and acquire views on behalf of this output. A lease identifies the
output view, launch pair and mode. A manager can hold a preview
and a writer lease for the same launch. Replacing the manager
fences its predecessor and gives the replacement a complete state
snapshot. Existing leases, focus and placements survive replacement.
Output loss ends the binding and applies the ordinary LOST or timed
renewal rules. A new output starts empty.

An external Overview observer uses a separate preview_only grant.
Limit management capabilities to SESSION_LIST, SESSION_WATCH
and SESSION_VIEW. Allow only PREVIEW mode for managed views. The observer has no DESKTOP_LAYOUT authority.
For desktop-bound observers and managers, desktop_view_id MUST
identify the live output and session_id MUST match its grant
exactly, including zero for account-wide scope. On revocation of
the observer or its output, discard queued preview frames and
pending SHM snapshots. Send no further preview bytes or descriptors.

The host can also delegate one private room to a UI producer.
SESSION_CREATE assigns that producer its own session and launch
UUID. Only that desktop has the local display grant. Such rooms
MUST be absent from discovery, history, sharing and direct attach.
A manager receives metadata only. Only a separate producer may
create UI. The host MUST enforce the originating view's scope and
read-only ceiling on every delegated channel and replacement.

All flags are zero. Targets are global except for the last two
messages, which address a producer surface. The following records
expand inline in wire order. Each bytes field holds a byte count
and whole records through its end. Each launch ID contains exactly
16 octets. The zero target T clears focus.

```
 R = x:i32 y:i32 w:u32 h:u32
 S = session_id:u32 launch_id:bytes surface_id:u32
     generation:u64
 T = placement_id:u32 surface_id:u32 generation:u64
 P = id:u32 S dst:R clip:R mode:u16 fit:u8
     overlay:u8 modal:u8
 A = S parent_id:u32
 L = placement_id:u32 root_stream_id:u32
     content:R visible:R
 N = stream_id:u32 generation:u64 parent_stream_id:u32
     rect:R width:u32 height:u32 scale:f32
 Q = request_id:u32 expected_revision:u64
 W = width:u32 height:u32 scale:f32

 0x0701  DESKTOP_OUTPUT_SIZE  output to server
    W
 0x0702  DESKTOP_SET_LAYOUT  manager to server
    Q focus_on_press:u8 focus:T stack:bytes<P>
 0x0703  DESKTOP_PLACE  manager to server
    Q index:u32 P
 0x0704  DESKTOP_SET_FOCUS  manager to server
    Q T
 0x0705  DESKTOP_CLEAR_OVERLAY  manager to server
    Q id:u32 restore:T
 0x0706  DESKTOP_RESULT  server to manager
    request_id:u32 revision:u64
 0x0707  DESKTOP_EVENT  server to manager
    desktop_id:u64 revision:u64 input_epoch:u64 W
    focused:u8 read_only:u8 focus_on_press:u8 focus:T
    stack:bytes<P> sources:bytes<A>
 0x0708  DESKTOP_SCENE  server to output
    revision:u64 input_epoch:u64 W
    layers:bytes<L> nodes:bytes<N>
 0x0709  DESKTOP_INPUT  output to server
    revision:u64 input_epoch:u64 kind:u16 body:bytes
 0x070a  INPUT_SOURCE  server to owner
    viewer_id:u32 epoch:u64 kind:u16
 0x070b  TEXT_EDITING  server to owner
    text:string start:u32 length:u32
```

=== Layout transactions

Revision and input epoch start at one. Initial dimensions are zero
and scale is one. Report output dimensions in device pixels and
finite positive pixels per logical pixel. Invalid reports receive
ERROR and preserve geometry. The first valid report produces a
scene even when empty. Reclip on size changes and suspend placements
that become fully clipped. The manager receives complete snapshots
on binding and on changes. List authorized roots with parent zero,
then descendants in paint order, including unplaced trees.

Layout requests share the minor 1 request ID sequence, framing and
error rules. Reply once with DESKTOP_RESULT or MGMT_ERROR before
resulting state events. On a revision conflict send the current
state again. The manager recomputes its request with a fresh ID.
Advance revision for changes to state, sources, topology or geometry.
Pixel commits alone preserve revision.

SET_LAYOUT replaces the entire bottom-first stack, selection and
press policy atomically. PLACE removes a matching ID and inserts
at the zero-based index in the remaining stack. Append at its count.
Clear invalidated focus. SET_FOCUS selects a visible writer root
or descendant. CLEAR_OVERLAY removes one overlay and validates
the supplied selection after removal. Hiding a tab retains its lease.

Validate the live UUID, creation generation, mode, permissions,
root and entire subtree before publishing. Reject duplicate or zero
placement IDs, multiple full placements of a root, empty effective
clips and unknown modes or booleans. Require nonzero dimensions
with at most 16,777,216 pixels. Allow signed origins. Limit the
stack to 256 entries and authorized trees to 512 nodes in total.
Overlays form a suffix. Only the last overlay may be modal and it
MUST be private, writable and hold focus. It blocks every lower
layer, including on a miss.

=== Retained presentation

Each visible layer references a root stream. Nodes appear once per
output in parent-first paint order. Root rectangles use native bounds
and parent zero. Child rectangles retain the parent-relative embed
geometry. Subscriptions use fresh, nonzero output-local stream IDs
for nodes, frame targets, BLIT_SURFACE references and FRAME_ACK.
See @rendering for private UI ACK forwarding.
Discard retired stream data and ignore late ACKs. BLIT_SURFACE
may resolve only within the same authorized source tree. No cross-room
embed is implied.

Install scenes before new frame traffic. Reuse compatible committed
images across placements. Reset staged and cached content on generation
or extent changes. Keep missing images blank until FRAME_COMMIT.
Use the normal independent credit and damage rules for each stream.
Clip drawing, including CLEAR, to each layer and all ancestor bounds.
Project damage through each occurrence, round edges outward and
intersect the clip. Redraw exposed old and new bounds on movement.
The receiver needs read authority for the full delivered image.

Only visible WRITER roots vote for a viewport, using unclipped
destination size and output scale. ACTIVE_CLIENT follows the most
recently focused writer with a vote, including focus in a descendant.
MIN takes component minima. Both retain geometry without votes.
FIXED_SCALED forces contain and applies the fixed dimensions to
roots, including newly promoted roots. Embedded surfaces keep their
own dimensions. SPECTATOR has a full lease without a vote. PREVIEW has
delivery credit only and MUST NOT affect focus, resizing, membership,
viewer counts, grace or lifetime.

Fit zero stretches. Fit one contains the native canvas with the
largest uniform scale that fits, flooring the reduced dimension
to at least one pixel. Center with half the spare space rounded
down. Intersect the fitted content with the destination, clip and
output. Rectangles are half-open. Convert logical input to output
pixels once. Subtract the content origin and multiply each axis
by the corresponding native dimension divided by content extent.

=== Routed input

An output may send control traffic, size, ACKs and DESKTOP_INPUT.
It MUST NOT use direct lifecycle, clipboard, policy or input requests.
Read-only outputs and spectators may report native window focus
but cannot select app focus or inject input. Use the exact payload
of KEY_EVENT, KEYMAP, TEXT_INPUT, POINTER_EVENT, FOCUS_EVENT, TEXT_EDITING
or CLIPBOARD_SET as the body, with its opcode as kind. For
SCROLL_EVENT prefix the payload with x:f32 and y:f32 in output
pixels. Validate finite coordinates and deltas, modifiers, UTF-8
and Unicode scalar selection bounds. Pointer buttons are 1 through
32 on transitions and zero otherwise. For a gesture-capable owner,
position the pointer on pinch begin or finger motion if the target
or local coordinates changed before forwarding the scroll frame.

Route CLIPBOARD_SET to the focused leaf only while the output has
native focus and write permission on both root and leaf. Ignore SET
with a stale input epoch. The same focus and permission checks apply
to pushes from the leaf to the output.

Apply native focus changes even with stale state. Require native
focus and the current epoch for input. New hit tests require the
displayed revision. Discard stale presses and resend the scene.
Walk layers front to back, skipping previews. Spectators block
covered targets. Exclude contain margins and apply nested transforms
in reverse paint order. Check sharing permissions on root and leaf.
The first press may select its leaf if enabled. Otherwise require
the selected placement. Capture the leaf until the last button
release, mapping through current geometry and clamping outside
coordinates. A matching release may use the initiating epoch when
the press itself changed focus. Treat lost native grabs as blur.

Route keys and text to the selected leaf. Repeat and release only
held usages. Preedit goes only to INPUT_CONTEXT owners. Empty preedit
clears composition and TEXT_INPUT commits once. A source tag precedes
each opted-in event and any associated POINTER_SOURCE pair. Kind
zero cancels that viewer's old epoch. On blur, target change,
removal, lost rights or disconnect, cancel held input and composition,
withdraw presence and advance the epoch. Legacy owners receive
balancing releases while authorized. Preserve aggregate first-gain
and last-loss focus notifications. Discard queued repeats and paired
text across epochs and reset native composition. Never replay input
on reconnect.

= Handshake State Machine <setup>

Complete transport setup before HELLO. Both HELLO and HELLO_ACK
start with the ASCII octets N2T0 (4e 32 54 30), interpreted as
a little-endian u32.

#artwork(caption: [Application handshake])[```
 Client                              Server
    |----------- HELLO ------------->|  Validate and assign ID
    |<---------- HELLO_ACK -----------|
    |<---------- CAPABILITIES -------|  Sent after HELLO_ACK
    |----------- CAPABILITIES ------>|  Sent after HELLO_ACK
    |                                |
    |<========= Ready traffic ======>|
```] <handshake>

The client roles are PLUGIN=1, VIEWER=2, SPECTATOR=3 and ADMIN=4.
The server echoes the requested valid role, rejects bad magic or
an incompatible major version, and returns the lower minor
version and the intersection of offered and supported
capabilities. A client MUST validate the HELLO_ACK magic,
version, role, assigned ID and negotiated mask before proceeding.
The generated C decoder checks the magic. Both the native SDK
and browser viewer require the requested role, the same major,
a minor no higher than offered, a nonzero client ID and no
capability bits outside the offer.

The following masks apply to caps in HELLO, HELLO_ACK and
CAPABILITIES.

```
 0x0001  LZ4
 0x0002  ZSTD
 0x0004  SHM
 0x0008  DRAW_LIST
 0x0010  RASTER_TILE
 0x0020  COMPOSE
 0x0040  SHARING
 0x0080  PUBSUB
 0x0100  POINTER_SOURCE
 0x0200  REMOTE_REPLAY
 0x0400  DRAW_ZSTD
 0x0800  CATALOG
 0x1000  SESSION_LIST
 0x2000  SESSION_WATCH   requires SESSION_LIST
 0x4000  SESSION_VIEW
 0x8000  SESSION_LAUNCH  requires SESSION_VIEW
0x10000  SESSION_MANAGE
0x20000  SESSION_HISTORY
0x40000  DESKTOP_OUTPUT  requires DRAW_LIST, RASTER_TILE, COMPOSE
0x80000  DESKTOP_LAYOUT
0x100000 INPUT_CONTEXT
0x200000 ZSTD_PREFIX     requires DRAW_LIST, ZSTD, DRAW_ZSTD
0x400000 SHM_REPLAY      requires SHM, excludes REMOTE_REPLAY
0x800000 VISIBILITY      PLUGIN only
0x1000000 GPU_LINK       trusted local PLUGIN or VIEWER
0x2000000 GPU_REPAIR     trusted local PLUGIN with GPU_LINK
0x4000000 SCROLL_GESTURES VIEWER, SPECTATOR or PLUGIN
0x8000000 H264            VIEWER
0x10000000 RGB8_REPLAY    VIEWER or SPECTATOR
0x20000000 KEYMAP         VIEWER or PLUGIN
0x40000000 TERM_AUTOMATION admitted ADMIN or bound term PLUGIN
```

At minor zero both peers MUST omit all eight management bits.
Below minor two omit DESKTOP_OUTPUT, DESKTOP_LAYOUT, INPUT_CONTEXT,
VISIBILITY, GPU_LINK, GPU_REPAIR and TERM_AUTOMATION.
H264 and RGB8_REPLAY require minor two, REMOTE_REPLAY and
RASTER_TILE.

On the management channel TERM_AUTOMATION requires a verified
ADMIN grant that includes both TERM_AUTOMATION and SESSION_VIEW
and is not preview-only. Negotiating SESSION_VIEW is required
for capture, but a watcher may receive exit status without it.
On the producer channel only a PLUGIN bound to a managed `term`
launch can negotiate TERM_AUTOMATION.

GPU_LINK requires SHM and excludes REMOTE_REPLAY. It also requires
VISIBILITY and GPU_REPAIR for a PLUGIN or SHM_REPLAY for a VIEWER.
INPUT_CONTEXT requires a PLUGIN and at least 14 payload octets. DESKTOP_OUTPUT
requires an admitted VIEWER or SPECTATOR. DESKTOP_LAYOUT requires
a bound PLUGIN.

For minor one and later, intersect the offer with the implementation
and the verified grant. Omit dependent bits without prerequisites.
If any management bit is set, both advertised limits MUST be at
least 256 octets. Never probe a peer with a missing bit. Poll the
managed list if only watch is missing.

The server negotiates REMOTE_REPLAY only for VIEWER and
SPECTATOR roles. This optional hint indicates that the path
may extend beyond the server's local connection. With ZSTD
it enables remote compression policy. It excludes SHM_REPLAY
and conveys no peer identity.

Each endpoint sends one CAPABILITIES after HELLO_ACK with the
same negotiated mask and its receive limit. The arrows in
@handshake show the server's send order. The server queues both
replies on HELLO. The two advertisements can cross. The native
SDK flushes its advertisement after validating HELLO_ACK and
before waiting for the server's advertisement. Start normal
traffic after sending and receiving the advertisements. The
server also accepts ERROR while waiting for the client's limit.

During setup the framing ceiling is 16,777,216 octets. After
setup the effective limit in both directions is the smaller of
the two advertised limits and the framing ceiling. Advertised
limits MUST be at least 10 octets, the size of an empty ERROR
payload. With POINTER_SOURCE the minimum is 21 octets for an
empty-name CURSOR_PRESENCE. The server omits this bit if its
configured limit is smaller. Both server and native SDK reject
a mismatched mask or a limit below the applicable minimum.
The native and browser SDKs advertise the framing
ceiling. A small limit can complete the handshake and still be
insufficient for later messages. The server reports and closes
on an invalid advertisement, oversized frame or excessive
decoded tile size. The SDK can reject invalid input locally.

The server enforces capability negotiation for incoming
compressed tiles and SHM and for compressed draw replay.
For uncompressed messages, DRAW_LIST, RASTER_TILE, COMPOSE,
SHARING and PUBSUB describe support. The server can process
and send messages from these groups without the corresponding
feature bit. See @SDK for the client and framing code.

When a surface owner negotiates POINTER_SOURCE, the server
MUST send CURSOR_PRESENCE immediately before each forwarded
POINTER_EVENT on the same destination surface. The marker
carries the originating client ID and color, an empty name,
and the pointer coordinates after hit testing and translation.
Visibility is zero for LEAVE and one otherwise. The source
applies only to the next event. A standalone invisible marker
cancels the indicated client's interaction on that surface,
for example on disconnect, detach, focus loss or a change of
target. Viewers need no additional capability. Owners without
this extension receive the original pointer stream.

Example HELLO for version 1.0 with no capabilities and the
VIEWER role, named "A" (22 payload octets, 34 total, in hex).

```
 16 00 00 00  01 00 00 00  00 00 00 00
 4e 32 54 30  01 00 00 00
 00 00 00 00  00 00 00 00
 02  01 00 00 00  41
```

= Surface Updates and Composition <updates>

Rectangles use surface pixels measured from the top left. Scale
is device pixels per logical pixel. Colors use 0xRRGGBBAA.
Pixel formats specify byte order in memory.

An incoming RASTER_TILE must fit inside the surface. Its stride
must cover a row of pixels. The server checks that stride times h
is positive and within the effective limit, and that decoding
produces exactly that many octets. Row padding counts toward the
limit. The server retains RGBA8, with alpha 255 for RGB8 input,
and sends RGBA8 tiles by default. The viewer connection
negotiates compression independently of the owner connection.

The owner stages DRAW_LIST, RASTER_TILE and SHM_DAMAGE and
publishes them with FRAME_COMMIT. Sequences start above zero
and increase strictly per surface. All staged shared-memory
damage must name the sequence being committed.

Concatenate the command bytes of all DRAW_LIST messages for
the surface in arrival order. At commit the result replaces
the previous list. A single empty list clears it. With no
DRAW_LIST the previous list survives. Raster writes overwrite
their rectangles in order, starting from the previous raster
or transparent black if none exists. A width or height change
discards pending updates and clears the retained raster,
preserving the committed draw list.

The GUI stages both layers per surface. Redraws before
FRAME_COMMIT use the previously published layers. The GUI
applies both together and queues FRAME_ACK with a window of
two before presentation. An ACK does not certify display.
Titles, configuration and composition can be sent outside the
commit stream. There is no atomic commit across surfaces.

COMPOSE_EMBED places a child of the same session on its parent.
The sender must own the parent. The server rejects cycles and
requires removal from the current parent before reparenting.
Siblings are ordered by increasing z, then by increasing surface
ID. COMPOSE_REMOVE removes the placement. BLIT_SURFACE also
requires a source ID in the same session. The renderer applies
its own bounds to draw execution and recursive rendering.

== Optional H.264 Raster Replay

With H264 negotiated, the server may replace an opaque full
raster on the focused writer’s stream with H264_FRAME. See
@rendering for the layout of both video messages. Both use zero
flags and the same surface or desktop stream ID as the commit.

=== Video references and ordering

The width and height MUST match the configured surface, be positive,
even and at most 4096, with at most 4096 × 2160 pixels. The
nonempty packet plus 28 bytes MUST fit the negotiated payload
limit. It contains one Annex B H.264 access unit without B frames.
A zero base_sequence requires SPS and PPS followed by an IDR
(an independently decodable picture).

At most 59 P frames may follow an IDR. Each P frame MUST reference
only the preceding successfully decoded and acknowledged video frame
on this stream in the same surface generation. Its base_sequence MUST
equal the last acknowledged sequence and its sequence MUST be strictly
greater. The server may coalesce intervening unencoded source commits
(for example, 10 to 13 with base 10). Entry, stream switch, resize,
failure and lossless replay invalidate the reference and require a new
IDR.

A missing or mismatched reference is a decode failure, even if
the codec can conceal errors. Validate decoded geometry before applying opaque
pixels.

The very next message after H264_FRAME on the connection MUST be a
FRAME_COMMIT on the same stream with matching sequence and only
END_OF_FRAME set. Control messages may precede or follow the pair,
including while the viewer is decoding and the ACK is outstanding.

While a video commit is outstanding, no other commit may be
outstanding on that stream, even with a larger window.
The reference server can encode the next picture while waiting
for an ACK. It waits for the ACK and checks credit and the
reference again before sending that picture.

=== Feedback and exact repair

After successful decode and commit, send FRAME_ACK. On decode
failure discard the picture and send H264_FAILED instead. On a
live stream the sequence, width and height MUST match the sole
outstanding video. Failure frees its slot without advancing the
acknowledged base or changing the window.

The reference server tolerates late feedback after retirement.
When no live stream matches the ID, it accepts a late H264_FAILED
that matches a saved stream ID, sequence and dimensions, then
clears that record. Without a saved match it ignores the report
only on a desktop connection with a stream ID no greater than
the last assigned stream ID. Neither case changes credit on a
replacement stream.

On failure, inactivity or return to lossless replay, the server
sends a complete exact raster before any deltas, even if the
owner has stopped committing. Zero credit delays this repair.
The viewer MUST apply and acknowledge the repair even if its
sequence repeats the last acknowledged sequence.

#artwork(caption: [Two paths to exact repair with a window of one])[ ```
 Server                                        Viewer
   |--- H264_FRAME + FRAME_COMMIT 10 ----------->|
   |<-- FRAME_ACK 10, window 1 ------------------|
   |    idle, no new owner commit                |
   |--- exact raster + FRAME_COMMIT 10 --------->|
   |<-- FRAME_ACK 10, window 1 ------------------| repair done
   |                                             |
   |--- H264_FRAME (IDR) + FRAME_COMMIT 11 ----->|
   |<-- H264_FAILED 11 --------------------------| slot free
   |--- exact raster + FRAME_COMMIT 11 --------->|
   |<-- FRAME_ACK 11, window 1 ------------------| repair done
``` ]

=== Reference implementation (informative)

The reference server allows one fresh IDR retry per view after
H264_FAILED. It counts only new qualifying pressure after repair
acknowledgment and three seconds from failure. A second failure
keeps the view lossless.

The reference decoder in `video/main.c` uses BT.709 coefficients
for BT.709 and BT.601 for BT.470BG, SMPTE 170M or an unspecified
matrix. JPEG range is full and MPEG range is limited. For an
unspecified range it assumes limited except for full-range
YUVJ420P. The helper passes the matrix and range to the GUI for
YUV upload or uses them for RGB conversion. It rejects unsupported
matrix and range values. These choices impose no wire requirements.

== Viewer Flow Control

Credit is per viewer and surface attachment. The initial window
is one. A frame consumes one slot across its render messages and
commit, including a raster replay still being written. Geometry
and title can precede the first commit. A surface with no commit
can be attached without consuming credit.

The server matches FRAME_ACK.sequence to the first outstanding
commit with that sequence and releases credit through that commit.
If none matches, repeating the last acknowledged sequence changes
only the window.

A window update sent before a repair arrives can reach the server
after it queues the same sequence again. FRAME_ACK has no field
to distinguish that update from an ACK of the repair. A match
alone cannot confirm receipt of the repair.

To avoid releasing credit early, set the window in the video ACK.
If that window is zero, repeat the sequence once to resume with
positive credit. Once the video ACK or resume grants credit, the
viewer MUST wait for the next commit on that stream before sending
another ACK. Apply any same-sequence repair before acknowledging it.

Each ACK replaces the absolute window with max_in_flight. The
server tracks at most 64 outstanding commits per attachment.
Zero pauses new frames. A started replay can finish and control
traffic can continue.

See @rendering for private UI ACK forwarding.

#artwork(caption: [Coalescing when a viewer has no credit])[ ```
 Owner              Server                         Viewer
   |-- commit 10 ---->|-- snapshot + commit 10 ----->|
   |-- commit 11 ---->|   mark attachment dirty     |
   |-- commit 12 ---->|   retain latest state       |
   |                  |<--------- ACK 10 -----------|
   |                  |-- snapshot + commit 12 ----->|
``` ] <coalescing>

The server also defers new replays when queued output reaches a
1 MiB high-water mark or when a raster replay is in progress.
As @coalescing shows, deferred revisions coalesce immediately.
On available credit and output space, a dirty attachment resumes
with geometry, title and the latest committed layers. A replay
already started keeps a stable revision. If the surface changes
size and returns to the replay dimensions during raster delivery,
the server can send an intermediate SURFACE_CONFIGURE after the
commit before restoring the final geometry. Apply both in order
so the intermediate size change clears stale pixels. The server caps each
output buffer at 128 MiB and closes the connection if it cannot
queue more data.

The reference server allows one outstanding frame per preview.
It estimates drain time per viewer from the last ACK interval per
acknowledged frame times the number still in flight. If this
estimate or time without ACK progress exceeds 500 ms with frames
outstanding, defer eligible previews for at most another 500 ms.
New commits coalesce into the latest state without extending the
deadline. Credit and queue limits still apply. This delay does
not gate input, writer or spectator frames, or other viewers.

== Delivery of Committed Layers

On attachment the server sends every retained layer, including the
entire raster if present. Deferred delivery resends geometry, title
and the retained draw list. It sends a full raster unless the viewer
has acknowledged the exact base described below.
For immediate delivery it sends only layers written in that
commit, in draw then raster order, followed by FRAME_COMMIT
even if neither layer changed.

A partial raster update (damage) covers tile and shared-memory
writes. It needs an exact base. The previous surface commit must
have a raster valid at the current size. The attachment must have
acknowledged that commit with no sent commits outstanding. The
previous commit can be draw-only and sequence numbers can have
gaps. Without this base the server sends the entire raster,
including on the first raster update after a size change.

For eligible deferred delivery the server uses the overall bounds
of the latest commit's writes. Skipping a commit breaks the base
match and requires a full raster.

The reference server tracks up to eight rectangles. For eligible
immediate delivery it compares regions of
1024 through 65536 pixels with the base image, dropping identical
regions and trimming unchanged edges. It shares the comparison
across viewers. For each viewer it then merges regions
when doing so does not increase estimated raw stream bytes,
including headers after tile splitting. It uses the resulting
cover only if cheaper than the overall bounds. Rectangles can
include unchanged pixels. An empty cover sends no raster tiles.
FRAME_COMMIT still consumes one credit even if no layers arrive.

The server sends the selected rectangles via negotiated SHM_REPLAY
or inline RASTER_TILE messages at absolute surface coordinates.
Neither raster encoding carries a delta flag or base field.
Viewers MUST retain pixels outside the delivered rectangles.
For inline delivery the server splits each region into tightly
packed RGBA8 tiles with stride four times tile width before any
optional RGB8 conversion. The raw payload, including
26 octets of tile metadata, fits the smaller of the peer limit
and the replay budget. The reference server uses 256 KiB for
SPECTATOR connections with both REMOTE_REPLAY and ZSTD and
1 MiB otherwise. One pixel requires at least 30 octets. The server
can split a retained draw list only at command boundaries where
the clip stack is empty. If it cannot fit a tile or a balanced
command group, it sends ERROR and closes that viewer connection.

== Viewer Tile Encoding

Viewers MUST accept raw tiles even with ZSTD negotiated and MUST
decode flagged pixels to exactly stride times h octets. Compression
affects only the pixels field.

With RGB8_REPLAY negotiated, a server may send a full replay tile
as RGB8 with stride three times its width and both compression
flags clear. Every source pixel in that tile MUST have alpha 255.
Receivers restore alpha 255. A replay may mix tile formats.
Damage against an acknowledged base stays RGBA8.

=== Reference sender policy

#artwork(caption: [Choosing the pixels field of one inline tile])[ ```
 Start with packed RGBA8
   |
   +-- Zstd eligible and saves at least 1/8?
   |     yes: keep compressed RGBA8 as candidate
   |      no: keep raw RGBA8 as candidate
   |
   v
 RGB8 eligible and smaller than candidate?
   | no ----------------------------------> send candidate
   v yes
 All pixels opaque and buffer available?
   | no ----------------------------------> send candidate
   v yes
 Send packed RGB8 with compression flags clear
``` ]

For snapshots and damage, the server tries level 1 Zstd only
with ZSTD negotiated. Non-local transports (including plain TCP,
encrypted TCP and WebSocket over TCP) need no further hint.
Unix sockets also require REMOTE_REPLAY, even for an SSH bridge.
LZ4 alone does not enable compressed replay.

The usual Zstd minimum is 4096 packed pixel octets. It falls to
64 for tiles in a selected cover group if a raw tile can hold
at least 1024 pixels and comparison cropped a region in that
group from at least 1024 pixels to fewer than 1024. Snapshots
and the overall bounds fallback keep the usual minimum.

The server sets COMPRESSED_ZSTD only for a single frame no larger
than seven eighths of the raw pixel length. If allocation or
compression fails, raw RGBA8 remains the candidate.

The RGB8 test is independent of ZSTD and has no minimum tile
size. It applies to negotiated initial full replays and exact
video repairs with no valid acknowledged base or outstanding
frame. The server checks opacity only when packed RGB8 is strictly
smaller than the candidate. It reuses compression storage when
available and charges the original RGBA8 size to the work budget.

Tile choice leaves credit, ACKs and commit order unchanged.
Between tiles the server adds the pixel bytes saved during this replay call to
queued output when testing the replay budget. This limits
work per call even for highly compressible rasters. The general
1 MiB output high-water mark remains unchanged.
If a paused replay saved at least half its budget in that call, it waits
until the transport accepts output through the end of that batch
before resuming. This requires no additional viewer ACK.

== Field Values

The format field uses pixel_format. The action field uses
key_action for KEY_EVENT and pointer_action for POINTER_EVENT.
The modifiers and style fields are bitmasks.

```
 pixel_format   RGBA8=1  BGRA8=2  RGB8=3
 resize_policy  ACTIVE_CLIENT=0  MIN=1  FIXED_SCALED=2
 key_action     RELEASE=0  PRESS=1  REPEAT=2
 pointer_action MOVE=0  PRESS=1  RELEASE=2  ENTER=3  LEAVE=4
 modifier       SHIFT=1  CTRL=2  ALT=4  SUPER=8
 scroll         FINGER=16  STOP_X=32  STOP_Y=64
                PINCH_BEGIN=128  PINCH_UPDATE=256  PINCH_END=512
 cell_style     BOLD=1  ITALIC=2  UNDERLINE=4  STRIKETHROUGH=8
```

Only SCROLL_EVENT (including its DESKTOP_INPUT form) may add scroll
flags to modifiers. Negotiate SCROLL_GESTURES independently on each
connection. Reject unnegotiated or unknown flags and nonfinite deltas.
FINGER identifies touchpad scrolling. STOP_X and STOP_Y require FINGER
and mark the axes that stopped. A finger frame with both deltas zero
requires at least one stop.

Pinch frames require CTRL, exactly one pinch phase, zero dx and no
finger or stop flags. Begin and end require zero dy. For updates, set
dy to `log(current_scale / previous_scale) / log(1.15)`, starting
from scale one. When forwarding to a peer without SCROLL_GESTURES,
strip scroll flags, omit pinch boundaries and stop-only frames, and
retain updates as ordinary Ctrl+scroll. Apply this conversion before
sending any corresponding INPUT_SOURCE.

SHARE_POLICY.read_only, CURSOR_PRESENCE.visible,
FOCUS_EVENT.focused and VISIBILITY_EVENT.visible use Boolean
values. ACTIVE_CLIENT prefers
an eligible active viewer's reported viewport. MIN uses the
componentwise minimum of eligible viewports. FIXED_SCALED
keeps the fixed session dimensions for viewer-side scaling.

== Draw Commands

Only the server MAY set COMPRESSED_ZSTD on DRAW_LIST, and
only toward a VIEWER or SPECTATOR that negotiated DRAW_LIST,
ZSTD and DRAW_ZSTD. The path MUST be nonlocal or have negotiated
REMOTE_REPLAY. Neither ZSTD alone nor a relay hint authorizes
this encoding. Producers MUST always send raw lists.

The payload starts with a little-endian u32 giving the entire
original payload size. With ZSTD_PREFIX set, a little-endian u64
base FRAME_COMMIT sequence follows. Exactly one level 1 Zstd
frame follows these fields. Compress the original four-octet
commands length together with the command bytes. Exclude the
n2t header. Both original and transmitted payloads MUST fit the
negotiated limit.

The modifier requires N2T_CAP_ZSTD_PREFIX. Use the last decoded
DRAW_LIST payload on this connection as the raw Zstd dictionary
prefix, including its commands length. It MUST be an unsplit draw
on the same surface and attachment, acknowledged at exactly the
specified sequence with no outstanding commits. An intervening
draw on another stream invalidates that base. Send a standalone
list on configure or resize, reconnect, attachment change, snapshot
or any uncertainty about the base.

Compress only unsplit lists of at least 512 original octets.
The transmitted payload including all size and sequence fields
MUST be at most seven eighths of the original. A prefix encoding
MUST also beat standalone delivery (raw or ordinary Zstd). On
failure or insufficient savings fall back to standalone delivery.
Receivers MUST accept raw lists and reject an unauthorized encoding,
missing or mismatched base, malformed or trailing frame, decoded
size mismatch or inconsistent commands length. The native SDK
restores the original payload and length and clears both encoding
flags before delivery.

The server tries each encoding at most once per immediate
broadcast of an eligible list. It can reuse the result across receivers
after checking each connection's capabilities, path, credit
and original payload limit. Prefix reuse also requires
the same eligible base. Deferred delivery and later attachments
make independent decisions from the retained raw list.

DRAW_LIST.commands concatenates commands. Each draw_header
contains opcode (u16) followed by body_len (u32). The latter
counts only the following body, excluding the six header octets.
Balance CLIP_PUSH and CLIP_POP within each list.

```
 0x01  FILL_RECT
    x:i32 y:i32 w:u32 h:u32 color:u32
 0x02  ROUNDED_RECT
    x:i32 y:i32 w:u32 h:u32 radius:f32 color:u32
 0x03  LINE
    x1:f32 y1:f32 x2:f32 y2:f32 width:f32 color:u32
 0x04  CELL_GRID_DELTA
    x:i32 y:i32 cell_w:u16 cell_h:u16 cells:bytes
 0x05  TEXT_RUN
    x:f32 y:f32 font_id:u32 size:f32 color:u32 text:string
 0x06  BLIT_SURFACE
    source_id:u32 src_x:i32 src_y:i32 x:i32 y:i32 w:u32 h:u32
 0x07  CLIP_PUSH
    x:i32 y:i32 w:u32 h:u32
 0x08  CLIP_POP
    -
 0x09  CLEAR
    color:u32
```

CELL_GRID_DELTA.cells concatenates cell records until the bytes
field ends. Coordinates are zero-based. Each cell has these
fields in order.

```
    col:u16 row:u16 fg:u32 bg:u32 style:u16 grapheme:string
```

= Transport Bindings <transports>

All bindings carry the same n2t header and payload. See @bindings
for transport setup and outer framing.

#artwork(caption: [Transport setup and framing])[ ```
 Binding       Setup               What follows
 Unix stream   Local connect       Frames, optional FD marker
 SSH exec      SSH, remote bridge  Frames on stdin/stdout
 Plain TCP     TCP connect         Frames on the byte stream
 Encrypted TCP TCP, crypto hello   AEAD records carrying bytes
 WebSocket     HTTP Upgrade        One frame per binary message
``` ] <bindings>

== Unix Socket and Shared Memory

The reference server, SDK, GUI, bridge and CLI use
n2t_default_socket_path(). Use nonempty
XDG_RUNTIME_DIR first. If absent or empty, macOS uses nonempty
TMPDIR. Android and Termux try an absolute TMPDIR, then an
existing absolute PREFIX/tmp directory. Append n2t.sock to the
selected directory. Otherwise use `/tmp/n2t-<uid>.sock`.
Reject paths that cannot fit sun_path including the trailing NUL.

LuaSocket cannot verify peer credentials. The Lua binding uses the
same directory selection but skips the shared `/tmp/n2t-<uid>.sock`
fallback. Automatic discovery requires an absolute directory owned
by the caller with mode `0700`, trusted ancestors and a socket owned
by the caller. Set `XDG_RUNTIME_DIR` for both endpoints or pass a
trusted path explicitly to `connect_unix(path)` to bypass discovery.

The server binds the filesystem socket with a restrictive
umask. Under S1, the server admits a Unix peer only if its UID
matches the server’s effective UID. Linux and OpenBSD use SO_PEERCRED.
macOS, FreeBSD, NetBSD and DragonFly use getpeereid(). Credential
lookup failure rejects admission. Unsupported platforms fail at
compile time. See @Unix and @Server.

SHM requires the SHM capability and an FD-capable Unix stream.
The producer sends the full SHM_ATTACH frame, then one zero
octet carrying exactly one SCM_RIGHTS descriptor in a separate
sendmsg call. The marker shown in @shm-marker is outside payload_len.
Resume normal framing immediately after the marker. The server confines
stream reads to frame boundaries and receives the marker with
recvmsg. Missing, extra or truncated rights, a nonzero marker
and unsolicited rights on regular frame bytes are fatal. The
server times out a pending descriptor after 30 seconds.

#artwork(caption: [Unix stream with a shared-memory attachment])[ ```
     n2t frame                 extra octet     next n2t frame
 +--------------------------+ +-------------+ +------------
 | SHM_ATTACH header + body | | 00          | | SHM_DAMAGE ...
 +--------------------------+ +-------------+ +------------
                                SCM_RIGHTS
                                exactly one FD
``` ] <shm-marker>

The producer assigns a nonzero buffer ID unique among live
buffers on the surface. The server accepts up to 64 per
surface. It requires a regular backing file, validates the
offset and size against the file, and checks that the image
fits the specified span. SHM_DAMAGE names a rectangle fitting
both the buffer and the surface. The server copies that
rectangle from the producer file with pread, as one contiguous
range when the damaged row length equals the buffer stride
and row by row otherwise. It retries short positive reads.
Premature EOF or an unrecoverable I/O failure leaves staging
unchanged for that rectangle. This path does not require
file seals and cannot enforce a stable producer image.
On macOS the SDK uses a temporary regular file to support pread.

Keep the submitted storage unchanged until SHM_RELEASE. The
server closes and retires each used buffer at commit and sends
SHM_RELEASE to the producer, independently of viewer ACKs. A
geometry change that discards pending damage also releases
the affected buffers. Destruction or disconnect closes any
remaining descriptors. The server never forwards producer
descriptors to viewers.

A resize can cross a producer frame already in transit. The
server remembers up to 64 prior surface extents across stale-only
commits. It clears this history when a commit publishes raster
pixels for the current geometry or pending updates are explicitly
discarded. It discards an otherwise valid tile or damage
rectangle outside the new bounds if it fits a remembered
extent. Damage still requires valid buffer bounds and sequence.
The server retains only metadata for retired SHM buffers. This
metadata expires on every successful commit or explicit discard.
Producers SHOULD repaint at the new size on RESIZE_EVENT.

=== Server-to-viewer replay

N2T_CAP_SHM_REPLAY permits server snapshots only with SHM
on a direct same-UID Unix connection to a VIEWER or SPECTATOR
without REMOTE_REPLAY. The server creates a separate immutable
sealed `memfd` for the surface with tightly packed RGBA8 rows
at offset zero. Only the indicated rectangles contain valid updates.

Immediately after SHM_ATTACH and its descriptor marker, send one
or more SHM_DAMAGE messages for that buffer and then FRAME_COMMIT.
Use the same target throughout and the commit sequence in every
damage message. The viewer MUST send SHM_RELEASE when finished
reading the buffer. FRAME_ACK controls delivery credit independently
and does not release storage.

The reference server requires at least 256 KiB of selected pixel
data. It charges the full buffer extent against limits of two
outstanding buffers and 64 MiB total per viewer and 256 MiB
server-wide. Smaller updates, unavailable resources and ineligible
connections use inline tiles. Viewers MUST accept either path
when SHM_REPLAY is negotiated.

=== Local GPU link <gpu-link>

GPU_LINK allows a trusted producer and viewer to exchange mutable
DMA-BUFs directly. Both peers MUST opt in independently on direct
same-UID Unix connections. Any applicable grant must permit GPU_LINK.
The managed Linux desktop requests this capability by default for
the standard Wayland bridge and a compatible local native viewer.
`N2T_GPU_LINK=0` disables it. Standalone peers opt in with `N2T_GPU_LINK=1`.
Enable this only when all eligible peers are trusted. A UID check
alone cannot isolate applications running as the same user. The
server cannot inspect these buffers or revoke descriptors already
delivered over the private socket.

After a viewer acknowledges a raster frame, the server MAY create a
nonblocking Unix SOCK_SEQPACKET pair for that surface. The reference
server requires exactly one visible viewer in writer mode and
excludes read-only attachments and private desktop UI surfaces.
It sends one endpoint to each peer, targeting the owner's surface ID
and the viewer's stream ID respectively.

On each connection, send GPU_LINK with a nonzero connection-local
link_id and HAS_FD. Follow it with the zero marker and exactly one
SCM_RIGHTS socket descriptor as in @shm-marker, then immediately
send GPU_READY with zero flags, the same target and the same link_id.
IDs on opposite ends may differ. An unsolicited GPU_READY, an
intervening frame or a mismatch is a protocol error. Neither message
consumes frame credit or requires SHM_RELEASE.

The private socket uses the native Linux ABI shared by the two peers.
Each producer packet carries one `n2t_gpu_frame` from
`libn2t/n2t_gpu_link.h` and one SCM_RIGHTS DMA-BUF descriptor in
the same sendmsg, without an n2t header or marker.

```
 base_sequence:u64 modifier:u64 sequence:u32
 x:u32 y:u32 width:u32 height:u32 format:u32 stride:u32 offset:u32
```

The bridge finishes a dedicated GPU copy before sending it. Each
packet replaces the same rectangle in surface pixels, preserving
pixels outside it. Use one DRM_FORMAT_ABGR8888 plane with an explicit
supported modifier, byte stride and byte offset. Check the allocation
extent and surface bounds before import. Width and height must each
be in 1 through 32767 with at most 16777216 pixels in total.

The nonzero base_sequence identifies the last ordinary FRAME_COMMIT.
The viewer waits for that commit and MUST discard a packet if a
newer commit has arrived. The independent sequence starts at one
and increases without wrapping. Allow one packet in flight. After
finishing its copy into private storage, the viewer returns just the
matching native u32 sequence in one packet. This releases the slot
for reuse and conveys no presentation timestamp.

The server retains the ordinary raster while GPU updates bypass it.
It shuts down the link on loss of visibility or writer access,
resize, detach or a second visible viewer. On link loss, invalid
packets, incompatible content, import failure or release timeout
(250 ms in the bridge), retire the link and resume ordinary delivery.
After sending GPU updates the producer MUST restore the full current
raster before resuming incremental updates. After the final repair commit on the same
connection, the producer MUST send GPU_RETIRED with its own link ID.
For an unused link send GPU_RETIRED immediately on close. A producer
without GPU_REPAIR must decline the link and continue raster delivery.
After revocation the server defers initial replay and new offers for
that surface until it receives the matching retirement. An unsent
descriptor or an already retired link needs no wait. A retirement for
an older link cannot release a newer wait. A stalled producer can
delay a join indefinitely. Peers MUST continue
to support ordinary raster delivery regardless of link availability.

== SSH Forwarding

The native SDK runs OpenSSH with `-T` and `BatchMode=yes`,
using the remote command `n2t bridge` by default. Frames
travel on stdin and stdout of the exec channel. Diagnostics
use stderr. Host key verification and login policy follow the
SSH installation and its configuration. The bridge opens a
Unix connection to the server and forwards bytes in both
directions. Across the bridge the server sees the bridge's
Unix peer credentials. The bridge carries no remote identity
metadata or file descriptors. Peers on this binding MUST omit
SHM, SHM_REPLAY and GPU_LINK even though the local socket can pass
descriptors. See @RFC4254 and @Relays.

For SSH, TCP, WS and WSS, the native GUI offers REMOTE_REPLAY,
DRAW_ZSTD and RGB8_REPLAY alongside ZSTD, DRAW_LIST and RASTER_TILE.
The picker offers REMOTE_REPLAY and DRAW_ZSTD with ZSTD and DRAW_LIST
for SSH previews. Both omit REMOTE_REPLAY and DRAW_ZSTD on direct
Unix connections. The GUI offers ZSTD_PREFIX on
remote paths only with `N2T_ZSTD_PREFIX=1`. The bridge does not
modify negotiation.

== Direct TCP

A configured TCP listener speaks either plain n2t framing or
the project's encrypted TCP mode. Mode selection is fixed
by server configuration and the client API. Neither endpoint
detects or falls back to the other mode. The server uses plain
TCP when encryption is unconfigured. Plain TCP supplies no
transport authentication, confidentiality or integrity. Both
modes omit SHM, SHM_REPLAY and GPU_LINK.

The encrypted listener requires both a static key file and a
32-octet pre-shared key (PSK), configured with `--crypto-key`
and `--psk-hex`. The file contains either the 32-octet secret
alone or the 32-octet public key followed by the secret. The
server derives and checks the public key. The server listener
uses the shared PSK without a client key allowlist. The native
SDK's encrypted TCP API requires a client static keypair, a
pinned server public key and, for this listener, the same
PSK. Provision these out of band. The desktop GUI's ordinary
TCP URI path does not supply these keys.

=== Encrypted TCP Handshake

The custom handshake uses X25519, keyed BLAKE2b with 32-octet
keys and outputs, and the IETF ChaCha20-Poly1305 AEAD. See
@RFC7748, @RFC7693, @RFC8439 and @TCPCode.

#artwork(caption: [Encrypted TCP handshake and first record])[ ```
 Client                                    Server
    |----- C_static || C_eph || tag_C ------->| 96 octets
    |<---- S_static || S_eph || tag_S --------| 96 octets
    |----- authenticated record(s) --------->|
    |           carrying n2t HELLO           |
    |<---- authenticated record(s) ----------|
    |           carrying n2t HELLO_ACK       |
``` ] <crypto-handshake>

Each public key and tag is 32 octets. Ephemeral keys are
fresh per connection. In @crypto-handshake, C and S are the
client and server. H(K, label, data) is keyed BLAKE2b of the
ASCII domain `n2t-X25519-BLAKE2b-ChaChaPoly-v1` (without a
terminator), then the one-octet label, then data. The symbol
`||` means concatenation. X denotes X25519, computed using
one side's secret and the other side's public key.

#artwork(caption: [Handshake transcript and traffic keys])[ ```
 C_keys = C_static || C_eph
 S_keys = S_static || S_eph
 ss = X(C_static, S_static)   es = X(C_eph, S_static)
 ee = X(C_eph, S_eph)         se = X(C_static, S_eph)

 chain1 = H(PSK, 2, S_static || ss || es)
 C_hello = C_keys || H(chain1, 4, S_static || C_keys)
 chain2 = H(chain1, 3, S_static || ee || se)
 S_hello = S_keys || H(chain2, 5, C_hello || S_keys)
 C_to_S = H(chain2, 6, C_hello || S_hello)
 S_to_C = H(chain2, 7, C_hello || S_hello)
``` ] <crypto-keys>

In @crypto-keys, the client uses its server pin as S_static
until it receives and verifies the reply. Each endpoint verifies the incoming
tag before using traffic keys. The underlying crypto API also
supports a pinned client and an absent PSK. In the absent-PSK
variant, chain1 uses 32 zero key octets and label 1. This
variant is unavailable through the standard server listener.

Static public keys are visible. A replayed client hello can
elicit a server reply. The server accepts n2t requests only
after authenticating records under the new traffic keys.
The handshake has no wire negotiation or rekey mechanism
and provides no Noise interoperability.

=== Encrypted TCP Records

A record contains a little-endian u32 length followed by
ciphertext and a 16-octet authentication tag. The length
includes the tag and excludes the length field. It ranges
from 16 through 65,552 inclusive. Use the four transmitted
length octets as AEAD associated data. The implicit 12-octet
nonce is four zero octets followed by the little-endian u64
record counter. Each direction starts at zero and advances
only after successful authentication or encryption. The
largest u64 counter value is reserved and never used.

Concatenate authenticated plaintext as an ordered byte
stream. A length of 16 authenticates empty plaintext and does
not signal end of stream. Record boundaries have no significance
to n2t frame parsing. A bad handshake, invalid record length or failed
authentication closes the TCP connection.

== WebSocket

After the HTTP/1.1 upgrade, a binary WebSocket message MUST
carry exactly one complete n2t frame. Client frames are
masked and server frames are unmasked. The server and native
SDK accept binary fragmentation and process interleaved control
frames separately @RFC6455. They reject text, a short message
or extra n2t data within a message. During reassembly each
data fragment's declared length must fit the remaining budget
of 12 octets plus the applicable payload limit, less data
already accumulated. WebSocket endpoints omit SHM, SHM_REPLAY,
GPU_LINK and HAS_FD. The upgrade has an 8 KiB HTTP header limit
and selects no extension or subprotocol.

The native SDK supports `ws://` and preserves bytes read
past the HTTP response for WebSocket decoding. The browser
viewer can use `wss://` through an external TLS terminator.
Its receive adapter rejects text and verifies that each binary
message contains exactly one complete frame before queuing it.

The built-in listener provides plaintext WebSocket and
does not authenticate users or enforce an Origin allowlist.
Deployments relying on browser access controls must enforce
TLS, Origin policy and authentication at the gateway.
Origin alone is insufficient to identify a user.

= Implementation Evidence (Informative)

#link("../../ROADMAP.md")[M7.1] remains open for physical desktop, hardware latency and live
WAN validation. Private SDL coordination remains outside
the normative protocol.

The #link("../../tests/test_m7_3_install.sh")[Linux installation test]
repeated the external examples from a relocated source build. A Python
counter produced a surface shared by the SDL and Python viewers. The
Python picker received live previews without changing the source session’s
client or lease counts. Both viewers reattached to the same surface and
recovered its updated value. The commands plugin rendered a remapped
shortcut and the tabs plugin switched between two sessions.

The test host supplied separate authorized channels for layout, desktop
UI and preview. Installation paths and shortcut mappings are local policy.
Discovery alone grants no session authority.

= Security Considerations

Compressed lengths can reveal patterns when attacker-controlled
and sensitive content share a draw list. With ZSTD_PREFIX this dependence
extends to the previous list. Encryption can still expose sizes.
Viewers can omit DRAW_ZSTD to avoid this compression channel.

Treat admission to the direct surface listener as admission to a shared
trust domain. The HELLO name is supplied by the caller and
the role is self-selected, including ADMIN. The server
checks membership, attachment and ownership for operations.
It permits global session discovery and joining by session
ID. SHARE_POLICY requires membership and either the creator
connection or the ADMIN role. In that domain there is no per-session identity
ACL, and the TCP handshake and SSH account
do not establish distinct n2t authorization profiles.

Management requires a separately verified account, component
grant and originating view. The reference server accepts these
through private host admission. Ordinary listeners grant no
management bits, even to ADMIN. A producer channel is confined
to its assigned room. Managed rooms are excluded from legacy
discovery and ID-only joins. Restrict desktop actions to the
originating view and use separate channels for read-only views.
Read-only access cannot authorize a writer, pin, detach, stop,
launch, rename or access to a writer history slot. Revoke by
disabling delivery, dropping queued data and closing the channel.
A new grant requires a new handshake.

Terminal capture (@capture) can disclose commands and output
outside the visible viewport. Grant TERM_AUTOMATION only to
callers trusted to read that history. A read-only ADMIN grant
can authorize capture without a writer lease.

Spectators and read-only viewer attachments cannot inject
owner input, focus or resize, or access the session clipboard.
The server stores one MIME-tagged clipboard value per session
and grants clipboard read to writable viewers. Read-only
members can still use session pub/sub. Connection and surface
IDs identify live objects only. Reconnects allocate new IDs
and require reattachment.

The native viewer authorizes one paste per Ctrl+Shift+V press.
Validate nonempty, NUL-free UTF-8 before forwarding the press
and one TEXT_INPUT. Reserve 4 octets of the payload limit for
the length or 26 total inside DESKTOP_INPUT. Reject oversized
text without splitting it. Cancel on focus, surface, modal or
viewer changes. With INPUT_CONTEXT the terminal matches viewer
and epoch. Neither repeats nor CLIPBOARD_DATA authorize paste.
TEXT_EDITING preedit remains separate. Apply the terminal’s
bracketed paste mode only to the authorized paste.

The server bounds connections, sessions, surfaces, payloads,
viewer output and pending handshakes. Defaults are 256
connections, 256 sessions and 1,024 surfaces. A single
surface is limited to 16,777,216 pixels. Handshake timeout is
30 seconds. Limits are server-wide or per object and do
not impose per-principal resource budgets. A 16 MiB wire
payload ceiling does not bound total retained scene memory
or the time spent processing valid inputs.

= References

== Wire and Transport Specifications

#reference("LZ4")[LZ4 Block Format Description.
  #link("https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md")[LZ4 project].]

#reference("RFC8878")[Collet and Kucherawy. Zstandard Compression
  and the 'application/zstd' Media Type. February 2021.
  #link("https://www.rfc-editor.org/rfc/rfc8878")[RFC Editor].]

#reference("Unix")[Linux man-pages. unix(7), Unix domain sockets.
  #link("https://man7.org/linux/man-pages/man7/unix.7.html")[Linux manual pages].]

#reference("RFC4254")[Ylonen and Lonvick. The Secure Shell (SSH)
  Connection Protocol. January 2006.
  #link("https://www.rfc-editor.org/rfc/rfc4254")[RFC Editor].]

#reference("RFC6455")[Fette and Melnikov. The WebSocket Protocol.
  December 2011. #link("https://www.rfc-editor.org/rfc/rfc6455")[RFC Editor].]

#reference("RFC7748")[Langley, Hamburg and Turner. Elliptic Curves
  for Security. January 2016.
  #link("https://www.rfc-editor.org/rfc/rfc7748")[RFC Editor].]

#reference("RFC7693")[Saarinen and Aumasson. The BLAKE2
  Cryptographic Hash and Message Authentication Code (MAC).
  November 2015. #link("https://www.rfc-editor.org/rfc/rfc7693")[RFC Editor].]

#reference("RFC8439")[Nir and Langley. ChaCha20 and Poly1305 for
  IETF Protocols. June 2018.
  #link("https://www.rfc-editor.org/rfc/rfc8439")[RFC Editor].]

== Project Sources

#reference("Schema")[Version 1.2 wire schema, `protocol/n2t.json`,
  and generated codecs in `protocol/`.]

#reference("Server")[Reference server in `server/n2t_server.c`,
  `server/n2t_scene.c`, `server/n2t_session.c`,
  `server/n2t_sharing.c` and `server/n2t_pubsub.c`.]

#reference("SDK")[Native framing, transport, WebSocket and
  client code in `libn2t/`. Browser transport adapter in
  `gui/wasm/n2t_wasm_ws.c`.]

#reference("TCPCode")[Encrypted TCP handshake and record code,
  `libn2t/n2t_crypto.c` and `libn2t/n2t_crypto.h`.]

#reference("Relays")[SSH stdio bridge, `tools/n2t_bridge.c`.]
