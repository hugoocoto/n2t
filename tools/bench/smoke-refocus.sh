#!/usr/bin/env bash
# Linux, Neovim, Xvfb, xauth, mcookie, X11/XTest headers. Run from the checkout with an existing build.
set -euo pipefail
bin=$(realpath -e "${1:-build}")
cycles=${2:-32}
[[ $cycles =~ ^[1-9][0-9]*$ ]] || exit 2
if [[ -n ${TMPDIR:-} && $TMPDIR != /* ]]; then
    export TMPDIR="$PWD/$TMPDIR"
fi
work=$(mktemp -d)
cd "$work"
reader=
cleanup() {
    if [[ -n ${reader-} ]]; then kill -CONT "$reader" 2>/dev/null || true; fi
    for pid in $(jobs -p); do kill "$pid" 2>/dev/null || true; done
    wait || true
    if (( $1 )); then
        tail -n 12 app.log *.err n2t/n2t.log >&2 || true
    fi
    rm -rf "$work"
}
trap 'cleanup $?' EXIT
trap 'exit 130' INT TERM
unset ${!N2T_@} DISPLAY XAUTHORITY WAYLAND_DISPLAY WAYLAND_SOCKET DBUS_SESSION_BUS_ADDRESS
export HOME=$work TMPDIR=$work XDG_RUNTIME_DIR=$work XDG_STATE_HOME=$work
export XDG_CONFIG_HOME=$work XDG_DATA_HOME=$work XDG_CACHE_HOME=$work
export SDL_VIDEO_DRIVER=x11 SDL_RENDER_DRIVER=software LIBGL_ALWAYS_SOFTWARE=1

cat > app <<'APP'
#!/bin/bash
exec nvim --clean -n -i NONE -S "$HOME/test.lua"
APP
cat >test.lua <<'LUA'
vim.opt.termguicolors = true
vim.opt.laststatus = 0
vim.opt.wrap = false
local pid = vim.fn.getpid()
local i = 0
vim.api.nvim_buf_set_lines(0,0,-1,false,{"unsaved"})
local function update()
    assert(vim.fn.getpid() == pid and vim.bo.modified)
    assert(vim.fn.getline(1) == "unsaved" .. string.rep("+",i))
    -- Reserve cyan for the stopped spectator's initial frame.
    vim.cmd("hi Normal guibg=" .. (i == 0 and "#00ffff" or string.format("#%02xff00", i * 7 % 256)))
    vim.fn.writefile({tostring(i)}, vim.env.HOME .. "/app.log","a")
end
vim.keymap.set("n","<CR>",function()
    vim.fn.setline(1,vim.fn.getline(1).."+")
    i=i+1
    update()
end)
update()
LUA
chmod +x app

# Use XTEST like visible.cpp. Observe the actual target independently of SDL.
cc -Wall -x c - -o drive -lXtst -lX11 <<'C'
#define _GNU_SOURCE
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#include <X11/extensions/XTest.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

static Display *d;
static Window root;

static unsigned marker(unsigned i) {
    return i ? ((i * 7 % 256) << 16) | 0xff00 : 0x00ffff;
}

static unsigned pixel(Window w) {
    XImage *im = XGetImage(d, w, 320, 200, 1, 1, AllPlanes, ZPixmap);
    if (!im) exit(1);
    unsigned rgb = XGetPixel(im, 0, 0);
    XDestroyImage(im);
    return rgb;
}

static Window find_viewer(Window skip, unsigned color) {
    for (int i = 0; i < 500; i++) {
        Window r, parent, *children, found = 0;
        unsigned n;
        XQueryTree(d, root, &r, &parent, &children, &n);
        for (unsigned j = 0; j < n; j++) {
            Window w = children[j];
            XWindowAttributes a;
            if (w != skip && XGetWindowAttributes(d, w, &a) && a.map_state == IsViewable &&
                a.width == 640 && a.height == 400 && (skip || pixel(w) == color)) found = w;
        }
        XFree(children);
        if (found) return found;
        usleep(10000);
    }
    fprintf(stderr, "Timed out waiting for viewer (skip=%lu, marker=#%06x)\n", skip, color);
    exit(1);
}

int main(int argc, char **argv) {
    const char *xvfb = getenv("XVFB_PID");
    if (!xvfb || argc != 3) return 1;
    d = XOpenDisplay(NULL);
    if (!d) return 1;
    struct ucred peer;
    socklen_t len = sizeof peer;
    if (getsockopt(ConnectionNumber(d), SOL_SOCKET, SO_PEERCRED, &peer, &len) ||
        peer.uid != getuid() || peer.pid != atoi(xvfb)) return 1;
    root = DefaultRootWindow(d);
    XkbSetDetectableAutoRepeat(d, True, NULL);
    int i = atoi(argv[1]);
    Window reader = strtoul(argv[2], NULL, 10);
    // Inject as soon as the writer maps, before its first frame if possible.
    Window writer = find_viewer(reader, marker(i));
    if (!reader) {
        printf("%lu\n", writer);
        return 0;
    }
    KeyCode key = XKeysymToKeycode(d, XK_Return);
    i++;
    // Root-to-writer setup under the pointer can itself issue FocusOut/FocusIn.
    XSetInputFocus(d, writer, RevertToParent, CurrentTime);
    XSelectInput(d, writer, FocusChangeMask | KeyPressMask | KeyReleaseMask);
    Window focus;
    int revert;
    XGetInputFocus(d, &focus, &revert);
    if (focus != writer) {
        fprintf(stderr, "step %d initial focus=%lu expected writer=%lu\n", i, focus, writer);
        return 1;
    }
    XSetInputFocus(d, reader, RevertToParent, CurrentTime);
    XSync(d, False);
    XSetInputFocus(d, writer, RevertToParent, CurrentTime);
    if (!XTestFakeKeyEvent(d, key, True, 0) || !XTestFakeKeyEvent(d, key, False, 0)) return 1;
    XSync(d, False);
    unsigned expected = marker(i), rgb = 0;
    for (int j = 0; j < 200; j++) {
        if ((rgb = pixel(writer)) == expected) break;
        usleep(10000);
    }
    int in = 0, out = 0, down = 0, up = 0;
    while (XPending(d)) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type == FocusIn || e.type == FocusOut)
            fprintf(stderr, "focus step=%d writer=%lu event=%s serial=%lu mode=%d detail=%d\n",
                    i, writer, e.type == FocusIn ? "in" : "out", e.xany.serial, e.xfocus.mode, e.xfocus.detail);
        in += e.type == FocusIn;
        out += e.type == FocusOut;
        down += e.type == KeyPress && e.xkey.keycode == key;
        up += e.type == KeyRelease && e.xkey.keycode == key;
    }
    FILE *f = fopen("app.log", "r");
    int last = -1, value;
    if (!f) return 1;
    while (fscanf(f, "%d", &value) == 1) last = value;
    fclose(f);
    fprintf(stderr, "step=%d X11 out=%d in=%d down=%d up=%d app=%d rgb=%06x expected=%06x\n",
            i, out, in, down, up, last, rgb, expected);
    if (in != 1 || out != 1 || down != 1 || up != 1 || last != i || rgb != expected) return 1;
}
C

for n in {100..999}; do
    [[ -e /tmp/.X$n-lock || -e /tmp/.X11-unix/X$n ]] && continue
    export DISPLAY=:$n
    break
done
[[ -n ${DISPLAY-} ]] || { echo "No free X display" >&2; exit 1; }
export XAUTHORITY=$work/auth
touch "$XAUTHORITY"
cookie=$(mcookie)
xauth source - <<<"add $DISPLAY . $cookie"
Xvfb "$DISPLAY" -auth "$XAUTHORITY" -displayfd 1 -screen 0 1024x768x24 -nolisten tcp >display 2>x.err &
export XVFB_PID=$!
uri="unix://$work/sock"
"$bin/n2t-server" --socket "$work/sock" 2>server.err &
for i in {1..100}; do [[ -s display && -S sock ]] && break; sleep .03; done
[[ -s display && -S sock && $(cat display) == "$n" ]]
args=(--connect "$uri" --session refocus)
"$bin/n2t-term" "${args[@]}" --shell "$work/app" 2>term.err &
for i in {1..100}; do [[ -s app.log ]] && break; sleep .03; done
[[ -s app.log ]]
gui=("$bin/n2t-gui" "${args[@]}" --width 640 --height 400)
"${gui[@]}" --read-only 2>reader.err & reader=$!
window=$(./drive 0 0)
kill -STOP "$reader"
for ((i=0; i<cycles; ++i)); do
    SDL_EVENT_LOGGING=1 "${gui[@]}" 2>writer.err & writer=$!
    ./drive "$i" "$window"
    kill "$writer"
    wait "$writer" || true
    # Include startup in SDL's independent check, even before XSelectInput.
    awk -v step="$((i+1))" '
        /SDL_EVENT_WINDOW_FOCUS_|SDL_EVENT_KEY_DOWN|SDL_EVENT_KEY_UP/ {print "writer", step, $0}
        /SDL_EVENT_WINDOW_FOCUS_GAINED/ {focus = focus "+"}
        /SDL_EVENT_WINDOW_FOCUS_LOST/ {focus = focus "-"}
        END {
            if (focus != "+-+") {
                print "Unexpected SDL focus sequence for writer", step, focus
                exit 1
            }
        }
    ' writer.err >&2
done
kill -CONT "$reader"
[[ $(./drive "$cycles" 0) == "$window" ]]
echo "PASS $cycles reconnects with immediate Return, unsaved Neovim edits and spectator catch-up"
