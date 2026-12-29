#!/usr/bin/env bash
set -euo pipefail
umask 077
export CUDA_CACHE_DISABLE=1
ulimit -c 0
ulimit -f 131072 # 128 MiB per file, enough for 121 packets below 1 MiB each
cd "$(dirname "$0")/../.."
if (( $# != 1 )) || [[ ! $1 =~ ^[[:alnum:]_][[:alnum:]_.-]*@[^@[:space:]]+$ ]]; then
    echo "Usage: $0 user@host" >&2
    exit 2
fi
host=$1
rgb=${N2T_NVENC_RGB-0}
case $rgb in
    0|1) ;;
    *) echo "N2T_NVENC_RGB must be 0 or 1" >&2; exit 2 ;;
esac
preset=${N2T_BENCH_NVENC_PRESET-p4}
case $preset in
    p1|p4) ;;
    *) echo "N2T_BENCH_NVENC_PRESET must be p1 or p4" >&2; exit 2 ;;
esac
work=$(mktemp -d /tmp/n2t-video.XXXXXXXX)
trap 'rm -rf -- "$work"' EXIT

compile_video() {
    local av
    av=$(pkg-config --cflags --libs libavcodec libavutil libswscale) || return 1
    timeout -k 5 45 cc -O2 -DN2T_VIDEO_PROFILE -Ilibn2t -Iprotocol "$@" video/main.c -o n2t-video $av
}

build() {
    export TMPDIR=$PWD
    local sdl
    compile_video "$@"
    sdl=$(pkg-config --cflags --libs sdl3)
    timeout -k 5 45 cc -O2 -DN2T_VIDEO_PROFILE -Ilibn2t -Iprotocol tools/bench/video-helper.c \
        libn2t/n2t_video.c -pthread -o video-helper $sdl -lm
}

probe() {
    local label=$1
    shift
    echo "Debian FFmpeg $label"
    timeout -k 5 45 ffmpeg -nostdin -hide_banner -loglevel error -xerror \
        -progress pipe:1 "$@" > progress || return 1
    grep -Eq '^frame=[[:space:]]*120[[:space:]]*$' progress && grep -qx 'progress=end' progress || return 1
    echo "$label completed 120 frames at 1080p60 input rate"
}

remote() {
    set -euo pipefail
    export CUDA_CACHE_DISABLE=1
    echo "Debian Secure Boot and NVIDIA driver"
    timeout -k 2 10 mokutil --sb-state || { echo "mokutil check failed"; exit 1; }
    timeout -k 2 10 nvidia-smi || { echo "nvidia-smi check failed"; exit 1; }
    probe NVENC -f lavfi -i testsrc2=size=1920x1080:rate=60 -frames:v 120 \
        -c:v h264_nvenc -preset "$2" -tune ull -bf 0 -pix_fmt yuv420p probe.h264 || { echo "NVENC failed or incomplete"; exit 1; }
    probe NVDEC -hwaccel cuda -hwaccel_output_format cuda -i probe.h264 \
        -vf hwdownload,format=nv12 -vsync 0 -f null - || { echo "NVDEC failed or incomplete"; exit 1; }
    echo "Debian helper build (requires cc, pkg-config and FFmpeg and SDL3 development packages)"
    if [[ $2 == p1 ]]; then
        build -DN2T_BENCH_NVENC_P1
    else
        build
    fi
    export N2T_NVENC_RGB=$1
    echo "Debian helper encode N2T_NVENC_RGB=$1 requested_nvenc_preset=$2"
    timeout -k 5 60 ./video-helper encode capture | tee encode.log || { echo "Debian encode failed or timed out"; exit 1; }
    grep -q '^encode .* jobs NVIDIA 120 VAAPI 0 software 0$' encode.log &&
        grep -qx 'frame=0 encoder=NVIDIA previous=auto' encode.log ||
        { echo "Debian encoder fallback or missing NVIDIA results"; exit 1; }
    grep -qx "encode input rgba $((120 * $1)) planar $((120 * (1 - $1)))" encode.log ||
        { echo "Debian NVENC input mismatch or packed fallback"; exit 1; }
}

sources=(gui/n2t_gui_video.h video/main.c libn2t/n2t_video{.c,.h,_internal.h} libn2t/n2t_fd_internal.h
         protocol/n2t_proto.h
         tools/bench/{video-helper.c,game-scene.h})
cp --parents "${sources[@]}" tools/bench/calibrate-video.py "$work"
cd "$work"
declare -f compile_video build probe remote > run.sh
echo "remote $rgb $preset" >> run.sh
# Reserve SSH stdout exclusively for the completed capture.
tar -cf - run.sh "${sources[@]}" |
    timeout --foreground -k 5 300 ssh -T -o BatchMode=no -o StrictHostKeyChecking=yes \
        -o UpdateHostKeys=no -o ConnectTimeout=10 -o ClearAllForwardings=yes \
        -o ForwardAgent=no -- "$host" 'bash -ec '\''
            umask 077
            ulimit -c 0
            ulimit -f 131072
            work=$(mktemp -d /tmp/n2t-video.XXXXXXXX)
            trap "rm -rf -- $work" EXIT
            cd "$work"
            timeout 20 tar -xf -
            bash run.sh </dev/null >&2
            cat capture
        '\''' > capture || { echo "SSH, Debian checks or capture transfer failed" >&2; exit 1; }
[[ -s capture ]] || { echo "Empty Debian capture" >&2; exit 1; }
echo "Laptop helper build (requires cc, pkg-config and FFmpeg and SDL3 development packages)"
build
mkdir auto
mv n2t-video auto/
cp video-helper auto/
for mode in NVIDIA VAAPI software; do
    mkdir "$mode"
    cp video-helper "$mode/"
    backend=${mode^^}
    [[ $backend != VAAPI ]] || backend=VA
    compile_video -DN2T_VIDEO_TEST_ENCODER=SOFTWARE -DN2T_VIDEO_TEST_DECODER="$backend"
    mv n2t-video "$mode/"
done
python3 tools/bench/calibrate-video.py "$work" capture
