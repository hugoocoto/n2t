# Alt Picker

A standalone picker and overview example for a custom Unix host. Run
`n2t-alt-picker` directly on the destination with Python 3.6+ and the
standard library. Its descriptor illustrates discovery. The native CLI's
positional mode and inherited `fd:3,4` provider interface are unsupported.
The descriptor offers protocol 1.2 with a 1.0 minimum for drawing.
Session data, previews and management require a private 1.2 desktop UI
and a separate host-authorized control channel.

```sh
./n2t-alt-picker --n2t-describe
./n2t-alt-picker --socket /path/to/n2t.sock
./n2t-alt-picker --connect unix:///path/to/ui.sock \
    --control-socket /path/to/desktop.sock --read-only
./n2t-alt-picker --socket /path/to/ui.sock \
    --control-socket /path/to/preview.sock --preview
```

- `--socket PATH` and `--connect unix://[PATH]` are alternatives.
  A bare absolute path also works with `--connect`.
  The default is `$XDG_RUNTIME_DIR/n2t.sock`. If that variable is unset or
  empty, Android and Termux look for `n2t.sock` under an absolute `$TMPDIR`,
  then under an existing absolute `$PREFIX/tmp` directory. macOS uses
  `$TMPDIR/n2t.sock`. The final fallback is `/tmp/n2t-UID.sock`.
- The UI connection requests only `DRAW_LIST`. On the ordinary server socket,
  a viewer can discover **Alt Picker** and see the unavailable message.
  `--session ID` joins an existing room for drawing only. Neither case opens
  the control socket.
- For private use, omit `--session`. The host must admit the UI connection
  with `desktop_ui` bound to an authorized desktop output and scope
  `--control-socket PATH` to that same desktop. The picker creates its own
  private room. The layout manager places and focuses its surface, and the
  output acknowledges the first frame. Only after the server forwards that
  acknowledgment does the picker open the control channel and request the
  permitted operations. The picker verifies that both Unix peers have its
  effective UID. The host must still bind the grants to the same desktop,
  scope and read-only ceiling and revoke them together.
- Keep `DESKTOP_LAYOUT` with the host's layout manager. For preview, issue
  a separate `preview_only` grant bound to the output. For writable use,
  provide an independently authorized PLUGIN management channel on a
  distinct private socket. A desktop-bound manager connection requires
  `DESKTOP_LAYOUT`, which this example does not negotiate. The custom host
  must enforce desktop scope on the independent grant, including
  `SESSION_LIST` and `SESSION_MANAGE` for Stop. A forwarded ACK only
  establishes that the output acknowledged the frame. See the
  [integration fixture](../../tests/test_m6_2_external.sh).
- `--read-only` omits launch and management capabilities, blocks mutations
  locally and requests spectator views. The host must enforce its own grants.

With `--preview --control-socket PATH`, Enter requests a PREVIEW lease
for one running session. The status line shows the root dimensions and
a live excerpt of committed text runs. This mode is read-only and sends
no focus or resize to the app. Reopen the picker to preview another session.

## Keys

| Key | Action |
| --- | --- |
| Up / Down or k / j | Move through running sessions and installed applications |
| / | Filter by name, ID or plugin using committed text. Backspace deletes one character. Use arrows while typing. |
| Enter | Request a session view or launch the selected application |
| p | Toggle persistence for a managed session |
| x then y | Wait for the desktop to acknowledge the confirmation prompt, then press y to stop the identified session for everyone. An early y is ignored. Any other key cancels. |
| Esc | Clear search, cancel confirmation or dismiss the surface |

Sessions use a watch when granted and poll every three seconds otherwise.
Launch uses the catalog generation, descriptor persistence default, current
directory, default grid, 30 seconds of grace and no arguments. Apps requiring
arguments may return a validation error. Reopen to refresh the catalog.

This is a list overview with local connection-bound leases. Launch and attach
show the server's reply. The host handles presentation and focus. There are
no live thumbnails, launch forms, remote lease renewals or layout operations.
Closing the connection can start grace expiry for a temporary session.

## Headless smoke check

Run from this directory. Both discovery paths work without a socket or display.
This also checks the little-endian frame header and length-prefixed text.

```sh
python3 - <<'PY'
import json, os, runpy, socket, subprocess
exe = "./n2t-alt-picker"
env = dict(PATH="/usr/bin:/bin", LC_ALL="C")
d = json.loads(subprocess.check_output([exe, "--n2t-describe"], env=env, timeout=.75))
assert d == json.loads(subprocess.check_output([exe], env=dict(env, N2T_DESCRIBE="1"), timeout=.75))
assert (d["schema_version"], d["id"], d["roles"]) == (1, "alt-picker", ["desktop"])
assert (d["protocol_version"], d["min_protocol"]) == ("1.2", "1.0")
assert d["provides"] == ["picker", "overview"] and d["arguments"] == []
assert d["capabilities"]["required"] == ["DRAW_LIST"]
module = runpy.run_path(exe)
a, b = socket.socketpair()
with a, b:
    peer = object.__new__(module["Peer"])
    peer.sock, peer.limit = a, 256
    peer.send(0x113, module["blob"](b"Hi"), 7)
    assert b.recv(18, socket.MSG_WAITALL).hex() == "060000001301000007000000020000004869"
PY
```
