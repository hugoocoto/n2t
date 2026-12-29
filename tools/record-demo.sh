#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: tools/record-demo.sh [--mode hyprland|xvfb|encode] [INPUT.mp4]
                            [--trim START:END] [--out-dir DIR]

  hyprland   Select a 16:9 region with slurp, then record 25s with wf-recorder
             (default, needs Wayland and GNU timeout).
  encode     Process an existing recording, e.g. --mode encode take.mp4
  xvfb       Run a 28.5s scripted two-terminal demo in a private Xvfb.
             Needs a local n2t build, xauth, mcookie, cc, X11/XTest headers,
             Python 3, IBM Plex Mono and Sans, and FFmpeg with x11grab,
             libx264rgb, libass and librsvg.

All modes use FFmpeg to replace demo.mp4 (1080p60 H.264) and demo.webp
(896x504, 25 fps, looping) in DIR (default: site/assets). Video only.
Trim times are seconds from the start of the take, e.g. --trim 1.5:24.
Use --out-dir /tmp/n2t-preview to review a take before publishing.
EOF
}

die() { echo "record-demo: $*" >&2; exit 1; }
need() {
    for cmd in "$@"; do
        command -v "$cmd" >/dev/null || die "missing prerequisite: $cmd"
    done
}

root=$(cd -- "$(dirname -- "$0")/.." && pwd)
mode=hyprland
out=$root/site/assets
input=
trim=()
while (($#)); do
    case $1 in
        -h|--help) usage; exit 0 ;;
        --mode) mode=${2:?--mode requires hyprland, encode or xvfb}; shift 2 ;;
        --out-dir) out=${2:?--out-dir requires a directory}; shift 2 ;;
        --trim)
            [[ ${2-} =~ ^[0-9]+([.][0-9]+)?:[0-9]+([.][0-9]+)?$ ]] ||
                die "expected --trim START:END in seconds"
            start=${2%:*} end=${2#*:}
            LC_ALL=C awk -v a="$start" -v b="$end" 'BEGIN {exit !(b > a)}' ||
                die "trim end must be after start"
            trim=(-ss "$start" -to "$end")
            shift 2 ;;
        -*) die "unknown option: $1 (see --help)" ;;
        *) [[ -z $input ]] || die "unexpected argument: $1"
           input=$1; shift ;;
    esac
done

need ffmpeg
encoders=$(ffmpeg -hide_banner -encoders)
for codec in libx264 libwebp_anim; do
    [[ $encoders == *" $codec "* ]] || die "FFmpeg needs the $codec encoder"
done
[[ $mode == encode || -z $input ]] || die "INPUT requires --mode encode"
case $mode in
    encode) [[ -f $input && -r $input ]] || die "provide a readable recording after --mode encode" ;;
    hyprland)
        need slurp wf-recorder timeout
        [[ -n ${WAYLAND_DISPLAY-} ]] || die "run in a Wayland session or use --mode xvfb" ;;
    xvfb)
        need Xvfb xauth mcookie cc python3
        [[ -x $root/build/n2t ]] || die "build n2t first (make)"
        [[ $encoders == *" libx264rgb "* ]] || die "FFmpeg needs libx264rgb for Xvfb capture" ;;
    *) die "unknown mode: $mode (see --help)" ;;
esac

mkdir -p -- "$out"
for file in "$out"/demo.{mp4,webp}; do
    [[ ! -d $file && ! $input -ef $file ]] || die "cannot replace $file"
done
if [[ -n ${TMPDIR:-} && $TMPDIR != /* ]]; then
    export TMPDIR="$PWD/$TMPDIR"
fi
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

record_hyprland() {
    cat <<'EOF'
Select a 1920x1080 region. Recording starts on release and stops after 25s.
  0-7s    Show a live log in a large-font terminal. Switch to a Wayland tab.
  7-14s   Ctrl+Space o  Overview — move between live previews, Enter on log.
 14-25s   Ctrl+Space d  Detach & Reconnect — run n2t attach NAME in another
          terminal inside the region. Show the still-running log.
EOF
    local region
    region=$(slurp -d -a 16:9)
    [[ -n $region ]] || die "no region selected"
    timeout --foreground --preserve-status -s INT 25s wf-recorder -D -r 60 \
        -g "$region" -F scale=1920:1080:flags=lanczos -c libx264 \
        -p preset=ultrafast -p crf=12 -f "$input"
}

record_xvfb() (
    cd "$work"
    unset ${!N2T_@} WAYLAND_DISPLAY WAYLAND_SOCKET DBUS_SESSION_BUS_ADDRESS
    export HOME=$PWD XDG_RUNTIME_DIR=$PWD XDG_CONFIG_HOME=$PWD/.config
    export XDG_STATE_HOME=$PWD XDG_DATA_HOME=$PWD XDG_CACHE_HOME=$PWD
    export SDL_VIDEO_DRIVER=x11 SDL_RENDER_DRIVER=software LIBGL_ALWAYS_SOFTWARE=1
    export SHELL=$PWD/stream XAUTHORITY=$PWD/auth
    cli=$root/build/n2t

    # Drive real shortcuts on the private display, as in the native tab tests.
    cc -x c - -o key -lXtst -lX11 <<'C'
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
static Display *d;
static void key(const char *name, int down) {
    KeyCode code = XKeysymToKeycode(d, XStringToKeysym(name));
    if (!code || !XTestFakeKeyEvent(d, code, down, 35)) exit(1);
}
int main(int argc, char **argv) {
    const char *xvfb = getenv("XVFB_PID");
    d = XOpenDisplay(NULL);
    if (!d || !xvfb) return 1;
    struct ucred peer;
    socklen_t len = sizeof peer;
    if (getsockopt(ConnectionNumber(d), SOL_SOCKET, SO_PEERCRED, &peer, &len) ||
        peer.uid != getuid() || peer.pid != atoi(xvfb)) return 1;
    if (argc == 1) return 0;
    if (argc == 3) {
        key("Control_L", 1); key("space", 1);
        key("space", 0); key("Control_L", 0);
    }
    key(argv[argc-1], 1); key(argv[argc-1], 0);
    XSync(d, False);
    XCloseDisplay(d);
}
C
    # Start above desktop displays so Xvfb never probes a live Xwayland socket.
    unset DISPLAY
    for n in {100..999}; do
        [[ -e /tmp/.X$n-lock || -e /tmp/.X11-unix/X$n ]] && continue
        export DISPLAY=:$n
        break
    done
    [[ -n ${DISPLAY-} ]] || die "no free X display"
    touch "$XAUTHORITY"
    cookie=$(mcookie)
    xauth source - <<<"add $DISPLAY . $cookie"
    Xvfb "$DISPLAY" -auth "$XAUTHORITY" -nolisten tcp -screen 0 1920x1080x24 -displayfd 3 3>ready &
    server=$!
    export XVFB_PID=$server
    viewer= grab=
    cleanup() {
        if [[ -n $viewer ]]; then
            "$cli" shutdown || true
            wait "$viewer" || true
        fi
        if [[ -n $grab ]]; then kill "$grab" 2>/dev/null || true; fi
        kill "$server" 2>/dev/null || true
        wait || true
    }
    trap cleanup EXIT
    trap 'exit 130' INT TERM
    for _ in {1..100}; do
        [[ -s ready ]] && break
        kill -0 "$server" 2>/dev/null || die "Xvfb failed to start"
        sleep .05
    done
    [[ -s ready ]] || die "Xvfb timed out"
    [[ $(<ready) == "$n" ]] || die "unexpected Xvfb display"

    mkdir -p "$XDG_CONFIG_HOME/n2t"
    cat >.config/n2t/cli.lua <<'LUA'
return {
    window = {width=1920, height=1080},
    tabs = {position="top", height=78, padding=40, indicator_height=5,
            colors={active_bg="#203447", indicator="#64e3c2", pin="#64e3c2"}},
    term = {font_path="IBM Plex Mono", font_size=36, padding=22},
    theme = {
        base00="#101722", base01="#1b2737", base02="#26394e", base03="#93a8c1",
        base04="#adc0d6", base05="#e1eaf5", base06="#f3f8ff", base07="#ffffff",
        base08="#fc8297", base09="#ffa880", base0a="#ffcb82", base0b="#64e3c2",
        base0c="#70d7f0", base0d="#87baff", base0e="#c2a4ff", base0f="#8297b2",
    },
}
LUA
    # Both tabs are live terminals. Use synthetic data for repeatable timing.
    cat >stream <<'PY'
#!/usr/bin/env python3
import math, os, select, sys, time, tty
from pathlib import Path

os.chdir(Path.home())
tty.setcbreak(0)
chart = Path("live").exists()
Path("second" if chart else "live").touch()
print("\033[?25l", end="")
modules = "core server bridge desktop picker tabs term viewer".split()
units = "config events input buffer surface layout render session transport".split()
metrics = ["CPU", "Memory", "Disk"]
metric = 0
screen = {}

def put(row, col, color, text):
    if screen.get((row, col)) != (color, text):
        screen[row, col] = color, text
        print(f"\033[{row};{col}H\033[0;{color}m{text}", end="")

while not Path("start").exists():
    time.sleep(.02)
start = Path("start").stat().st_mtime
while True:
    if select.select([sys.stdin], [], [], .015)[0]:
        key = sys.stdin.read(1)
        if chart and key in ("1", "2", "3"):
            metric = int(key) - 1
            Path("selected-" + key).touch()
    t = time.time() - start
    if chart:
        accent = [36, 35, 33][metric]
        put(2, 5, "1;37", "Worker load")
        for i, label in enumerate(metrics):
            put(2, 40 + i * 14, accent if i == metric else 90, f"[{i+1}] {label}")
        for x in range(32):
            phase = (x + 4*t) * 0.32 + metric * 2
            load = 41 + 12*metric + 19*math.sin(phase) + 10*math.sin(phase*2.7)
            for y in range(10):
                height = max(0, min(8, round((load/10-y)*8)))
                put(14-y, 14+x*2, accent, " ▁▂▃▄▅▆▇█"[height])
        for y in (0, 5, 10):
            put(15-y, 5, 90, f"{y*10:3}%")
        put(16, 14, 90, "8s ago")
        put(16, 74, 90, "now")
    else:
        progress = min(1, (t+4)/29.6)
        count = int(progress*72)
        put(2, 5, "1;37", "Release build" if count < 72 else "Build complete")
        put(2, 27, 90, "linux / x86_64")
        put(2, 60, 32, f"{count:02} / 72     {progress:4.0%}")
        filled, part = divmod(int(progress*72*8), 8)
        bar = "█"*filled + " ▏▎▍▌▋▊▉"[part]
        put(4, 5, "32;48;2;38;57;78", bar[:72].ljust(72))
        for row, i in enumerate(range(count-8, count), 7):
            put(row, 5, 90, f"[{i+1:02}/72]")
            put(row, 17, 34, "Compile")
            put(row, 30, 37, f"{modules[i//9]}/{units[i%9]}.c".ljust(28))
            put(row, 61, 33, f"{240+i*73%300} ms")
            put(row, 74, 32, "OK")
        Path("detached").unlink(missing_ok=True)
    sys.stdout.flush()
PY
    chmod +x stream
    "$cli" term --name build &
    viewer=$!
    for _ in {1..100}; do [[ -f live ]] && break; sleep .1; done
    [[ -f live ]] || die "terminal failed to start"
    sleep .5
    ./key leader c
    for _ in {1..50}; do [[ -f second ]] && break; sleep .1; done
    [[ -f second ]] || die "second tab failed to open"
    second=$("$cli" list --json | python3 -c 'import json,sys
print(next(s["id"] for s in json.load(sys.stdin)["sessions"] if s["name"] != "build"))')
    "$cli" pin "$second" --name metrics
    ./key leader 1
    touch start
    sleep .4
    kill -0 "$server" && ./key || die "lost private Xvfb display"
    ffmpeg -nostdin -loglevel error -f x11grab -framerate 60 -video_size 1920x1080 \
        -draw_mouse 0 -i "$DISPLAY" -t 28.5 -c:v libx264rgb -preset ultrafast -crf 0 "$input" &
    grab=$!
    sleep 6.9
    kill -0 "$grab" || die "X11 capture failed"
    ./key leader 2
    sleep 1.8
    for metric in 2 3; do
        ./key "$metric"
        sleep .3
        [[ -f selected-$metric ]] || ./key "$metric"
        sleep 1.6
        [[ -f selected-$metric ]] || die "chart control $metric failed"
    done
    ./key leader o
    sleep 1.5
    ./key Left
    sleep 1.25
    ./key Return
    sleep 3.2
    ./key leader d
    for _ in {1..50}; do kill -0 "$viewer" 2>/dev/null || break; sleep .1; done
    if kill -0 "$viewer" 2>/dev/null; then die "detach timed out"; fi
    wait "$viewer"
    touch detached
    sleep 1.9
    [[ ! -e detached ]] || die "log stopped after detach"
    "$cli" attach build &
    viewer=$!
    wait "$grab"
    grab=
    kill -0 "$viewer" || die "reconnect failed"
    # Keep the private X desktop out of the cut while the viewer is detached.
    cat >showcase.ass <<'ASS'
[Script Info]
ScriptType: v4.00+
PlayResX: 1920
PlayResY: 1080
YCbCr Matrix: TV.601

[V4+ Styles]
Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding
Style: Caption,IBM Plex Sans,61,&H00F5EAE1,&HFFFFFFFF,&H00221710,&H00221710,0,0,0,0,100,100,0,0,1,0,0,2,40,40,106,1

[Events]
Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text
Dialogue: 1,0:00:00.15,0:00:06.60,Caption,,0,0,0,,{\fad(250,220)\b600\c&HC2E364&}n2t{\r}   /   Start a build in a persistent terminal
Dialogue: 1,0:00:06.75,0:00:12.60,Caption,,0,0,0,,{\fad(180,200)\b600\c&HC2E364&}Ctrl+Space  2{\r}    Switch to live metrics
Dialogue: 1,0:00:12.75,0:00:15.90,Caption,,0,0,0,,{\fad(180,180)\an5\pos(960,870)\b600\c&HC2E364&}Ctrl+Space  o{\b0\c&HF5EAE1&}    Open Overview
Dialogue: 1,0:00:16.05,0:00:17.65,Caption,,0,0,0,,{\fad(180,180)}The build kept running
Dialogue: 1,0:00:17.75,0:00:20.20,Caption,,0,0,0,,{\fad(180,180)\b600\c&HC2E364&}Ctrl+Space  d{\r}    Detach both tabs
Dialogue: 0,0:00:19.00,0:00:22.60,Caption,,0,0,0,,{\fad(200,250)\an7\pos(0,0)\p1\c&H221710&}m 0 0 l 1920 0 1920 1080 0 1080
Dialogue: 1,0:00:19.20,0:00:22.60,Caption,,0,0,0,,{\fad(140,250)\an5\pos(960,430)\c&HC1A893&}Reconnect from a shell
Dialogue: 1,0:00:19.35,0:00:22.60,Caption,,0,0,0,,{\fad(100,250)\an5\pos(960,550)\fnIBM Plex Mono\fs90\2a&HFF&\c&HC2E364&\k27}$ {\c&HF5EAE1&\k8}n{\k8}2{\k8}t {\k10}a{\k8}t{\k8}t{\k8}a{\k8}c{\k8}h {\k10}b{\k8}u{\k8}i{\k8}l{\k8}d{\c&HC2E364&\k8}▏
Dialogue: 1,0:00:22.50,0:00:25.85,Caption,,0,0,0,,{\fad(180,200)}Both tabs return with the build in progress
Dialogue: 0,0:00:25.90,0:00:28.60,Caption,,0,0,0,,{\fad(250,0)\an7\pos(0,0)\p1\c&H221710&}m 0 0 l 1920 0 1920 1080 0 1080
Dialogue: 1,0:00:26.15,0:00:28.60,Caption,,0,0,0,,{\fad(250,0)\an5\pos(960,653)\fnIBM Plex Mono\fs60}hugoocoto.github.io/n2t
ASS
)

if [[ $mode != encode ]]; then
    input=$work/take.mkv
    "record_$mode"
fi

echo "Encoding demo.mp4 and demo.webp..."
fit='flags=lanczos:force_original_aspect_ratio=decrease:force_divisible_by=2'
(
    logo=()
    graph='[0:v:0]'
    if [[ $mode == xvfb ]]; then
        cd "$work"
        logo=(-width 480 -height 176 -i "$root/site/assets/logo.svg")
        graph+="format=yuv420p,ass=showcase.ass[demo];[demo][1:v]overlay=(W-w)/2+10:370:enable='gte(t,26.10)',"
        if ((${#trim[@]})); then
            graph+="trim=start=$start:end=$end,setpts=PTS-STARTPTS,"
            trim=()
        fi
    fi
    ffmpeg -nostdin -hide_banner -loglevel error -xerror -abort_on empty_output_stream \
        "${trim[@]}" -i "$input" "${logo[@]}" -filter_complex_threads 4 -filter_complex "${graph}split[mp4][webp];
        [mp4]fps=60,scale=1920:1080:$fit,pad=1920:1080:(ow-iw)/2:(oh-ih)/2,setsar=1[video];
        [webp]fps=25,scale=896:504:$fit,pad=896:504:(ow-iw)/2:(oh-ih)/2,setsar=1[preview]" \
        -map '[video]' -c:v libx264 -pix_fmt yuv420p -crf 18 -movflags +faststart "$work/demo.mp4" \
        -map '[preview]' -c:v libwebp_anim -quality 80 -loop 0 "$work/demo.webp"
)
mv -- "$work"/demo.{mp4,webp} "$out/"
echo "Wrote $out/demo.mp4 and $out/demo.webp"
