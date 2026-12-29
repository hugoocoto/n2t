# alt-viewer

Copy the executable `n2t-alt-viewer` to a trusted local plugin directory
or run it directly. It needs Python 3 on Unix and uses only the standard
library. Both `--n2t-describe` and `N2T_DESCRIBE=1` print the discovery v1
descriptor without opening a display or connection.

```sh
./n2t-alt-viewer --connect unix:///run/user/1000/n2t.sock --session 7
./n2t-alt-viewer --connect tcp://127.0.0.1:7420 --session work --read-only
```

- Use one of `--connect URI`, `--socket /absolute/path`, `--stdio` or
  `--fd N` (an inherited duplex descriptor). A bare absolute path and
  `stdio://` also work with `--connect`. TCP is plaintext.
  The default `unix://` uses `$XDG_RUNTIME_DIR/n2t.sock`. If that variable
  is unset or empty, Android and Termux look for `n2t.sock` under an absolute
  `$TMPDIR`, then under an existing absolute `$PREFIX/tmp` directory. macOS
  uses `$TMPDIR/n2t.sock`. The final fallback is `/tmp/n2t-UID.sock`.
- `--session` treats decimal values as IDs. An exact name must match a
  single session. Use the ID for duplicate names. Omit `--session` to use
  the first listed session. `--surface ID` selects a surface in that session.
  The default is the first configured surface.
- Writers send focus and an initial `--width` × `--height` in pixels
  (800 × 480 by default). Fixed-size policy suppresses resize.
  `--read-only` requests SPECTATOR and suppresses all input, focus and
  resize, including scripted events. Both roles ACK every surface commit.
- The interactive mode uses `/dev/tty`. Type printable text or use Enter,
  Escape, Tab or Backspace. Lowercase ASCII letters and Space also send HID
  press and release events. Ctrl-] exits locally. Use scripts for pointer
  events, modifiers and precise key sequences.

The direct examples require a session visible on the chosen listener. For managed access install the viewer locally and use `n2t attach ID --viewer alt-viewer` so the CLI supplies a scoped connection.

## Recording and scripting

`--headless` receives until disconnected. Either `--dump-frames FILE` or
`--script FILE` implies headless mode. The dump is overwritten at startup
and flushed as one JSON object per commit. Use a private regular file
separate from the script and both protocol streams. The `/dev/stdout`
pipe option also requires a separate protocol channel. Each line
contains `connection` (starting at 1), `session`, `surface`, `sequence`,
`text` (text runs), `cells` (grid-local [column, row, grapheme] deltas)
and `tiles` ([x, y, width, height, format, stride]). These are updates,
so an empty array can mean the previous content is unchanged.

Scripts are UTF-8, one command per line. Blank lines and lines beginning
with # are ignored. EOF or `quit` closes the viewer. Use an external
timeout for tests since waits block until the requested update arrives.

| Command | Effect |
| --- | --- |
| `wait-frame` | Read through the next selected surface commit. |
| `wait-text STRING` | Wait for a commit containing STRING in its text runs or concatenated cell deltas. |
| `text STRING` | Send the rest of the line literally as TEXT_INPUT. |
| `key HID [ACTION [MODIFIERS]]` | Decimal USB HID usage. Release 0, press 1 (default), repeat 2. |
| `pointer X Y BUTTON ACTION [MODIFIERS]` | Surface pixels. Move 0, press 1, release 2, enter 3, leave 4. |
| `resize WIDTH HEIGHT` | Request pixel dimensions at scale 1. |
| `sleep SECONDS` | Continue receiving and acknowledging during a delay. |
| `reconnect` | Reopen Unix or TCP, repeat negotiation and attach to the same numeric session ID. Continue at the next line without replaying input. |

Modifiers default to 0. Add Shift 1, Ctrl 2, Alt 4 and Super 8.
A lost connection ends the process. Use explicit reconnect only while
the server and session remain alive. Wire 1.0 cannot verify launch identity.

### Smoke check

With a fresh `n2t-demo` counter in session 7 on the default server, run
the following from this directory. The test expects no other input.

```sh
d=$(mktemp -d)
cat > "$d/actions" <<'EOF'
wait-text Gogh   /   0
key 44
wait-text Gogh   /   1
reconnect
wait-text Gogh   /   1
EOF
timeout 5 ./n2t-alt-viewer --session 7 --script "$d/actions" --dump-frames "$d/frames"
python3 - "$d/frames" <<'PY'
import json, sys
with open(sys.argv[1]) as log:
    frames = [json.loads(line) for line in log]
assert {f["connection"] for f in frames} == {1, 2}
assert "Gogh   /   1" in frames[-1]["text"]
PY
rm -r "$d"
```

The ANSI preview scales text, cells, solid rectangles and sampled raw
raster colors to terminal positions. It omits font metrics, styling,
clipping, other vector primitives and surface composition. It negotiates
DRAW_LIST and RASTER_TILE with optional SHARING. It declines compression
and shared memory. It tracks up to 256 configured surfaces per connection
with a shared 64 MiB budget for pending wire data and decoded metadata.
A width or height change discards pending updates for that surface.
The protocol's FRAME_COMMIT carries a single 64-bit sequence. FRAME_ACK
echoes it on the same surface with two frames allowed in flight.
