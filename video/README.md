# Optional Linux H.264 helper

## Install from a release

On each native glibc Linux host, install a C compiler, unzip, pkg-config
and the development packages for libavcodec, libavutil and libswscale.
Use an FFmpeg build with H.264 decoding and libx264 encoding. With the
release launcher on both hosts' PATH, run

```sh
n2t install video
ssh user@host 'n2t install video'
```

The launcher builds from its embedded source offline. Use the same user
and cache settings as the viewer or server. Restart the viewer and server
through the launcher when ready to interrupt active sessions. The server and SDL viewer
first look for a sibling helper, including one bundled in a private
archive. If absent, release binaries and source fallback builds look in
`${XDG_CACHE_HOME:-$HOME/.cache}/n2t/video-v1` across launcher upgrades.
Remove `n2t-video` from that directory to disable the cached helper.
Check the local path and status with `n2t plugins --installable` before
installation and `n2t plugins --installed` afterwards. These commands
report cached helpers only. Launcher upgrades do not update them automatically.
Rerun `n2t install video` to update or reinstall, including after clearing
the cache or changing the FFmpeg ABI. A failed build leaves the previous
helper in place.

## Private precompiled archives

For local testing on the build ABI. The launcher includes n2t sources under
`n2t-source/`, including `video/main.c`. The private runtime may include
[FFmpeg](https://ffmpeg.org/) and [x264](https://www.videolan.org/developers/x264.html)
along with other distribution libraries. See `runtime/licenses/` for collected
package notices. This package does not supply their corresponding sources.
Keep it private until you review the actual builds, including GPL, nonfree
components and codec patent restrictions, and provide all required license
texts, matching sources, patches and build instructions. Use `N2T_LICENSE_DIR`
to supplement package notices. The n2t license covers only n2t's own code.

Follow the [precompiled app prerequisites](../docs/guide.md#packaging-a-precompiled-app).
Use a native glibc Linux build with shared libavcodec, libavutil and libswscale
development packages and an FFmpeg build with H.264 decoding and libx264 encoding.
On hosts where CUDA shadows the distribution OpenCL loader, prefix only the
archive command below with `LD_LIBRARY_PATH=/usr/lib` (Arch Linux layout).
Set `payload` to the absolute pinned Ghostty payload directory with its notices.
From the checkout in a fresh shell, run

```sh
id=linux-$(uname -m)-gnu
export GHOSTTY="$payload/$id"
make -j4 programs n2t-video
getconf GNU_LIBC_VERSION
N2T_VIDEO=1 bash tools/package-binaries.sh "$id" "$PWD/build/video-assets"
N2T_BINARY_DIR="$PWD/build/video-assets" N2T_EMBED_BINARIES=1 make package BUILD_DIR=build/video-single
tar -xOzf "build/video-assets/n2t-$id.tar.gz" min-glibc
grep -am1 "$id) app_sha=" build/video-single/n2t
unset GHOSTTY
build/video-single/n2t --help
build/video-single/n2t
```

Use a fresh output directory for each variant. With GNU binutils, the packager
reads version requirements from every staged executable and shared library.
Both archives carry the highest required glibc version in `min-glibc`.
Rebuild both archives and the launcher together. Older hosts take the normal
source fallback before binary installation. This check cannot guarantee
compatibility with host drivers, system libraries or kernel restrictions.

Only the executable is needed on a matching host with unzip, the usual launcher
tools and system display libraries. Use it at both ends for video negotiation.
The server and SDL viewer start their sibling helper automatically. Each helper
loads its own libraries from `runtime/video`. GPU drivers and libc come from
the host. Software encoding works without a GPU. The helper is internal and
has no standalone CLI.

For development, `make n2t-video` installs regular helper files beside
`build/n2t`, `build/n2t-server`, `build/n2t-gui` and the staged viewer
`build/plugins/n2t-sdl`. Keep the tree private and avoid writable ancestors
such as `/tmp` for plugin discovery. A sandbox that denies Unix socket
options can cause `n2t --help` to fail with `EPERM` during plugin lookup
even in a plain build. Verify on a compatible host before distribution.

Omit `N2T_VIDEO=1` for ordinary archives, even after building the helper.
Source fallback needs no video libraries by default and may
need to fetch Ghostty. To build the helper separately from the source ZIP,
run `make n2t-video` in the extracted source tree.

## Experimental NVENC packed input

Set `N2T_NVENC_RGB=1` on the encoding process before starting the helper.
Only the exact value `1` is forwarded through the helper's otherwise empty
environment. By default NVENC receives CPU-converted YUV420P. The opt-in
passes opaque RGBA8 as FFmpeg `rgba` and BGRA8 as `bgra`, with the private
encoder option `rgb_mode=yuv420` to keep H.264 output at 4:2:0.
Check the matching build with `ffmpeg -hide_banner -h encoder=h264_nvenc`.
See FFmpeg's [H.264 options](https://github.com/FFmpeg/FFmpeg/blob/master/libavcodec/nvenc_h264.c)
and [NVENC format mapping and input upload](https://github.com/FFmpeg/FFmpeg/blob/master/libavcodec/nvenc.c)
(`nvenc_map_buffer_format`, `nvenc_upload_frame`).

This skips libswscale and its YUV frame allocation. The initial shared-memory
copy remains. FFmpeg still copies packed rows into an NVENC input buffer,
with 4 bytes per pixel versus 1.5 for YUV420P before pitch padding. Driver
conversion, bandwidth and color differences can outweigh CPU savings.
The helper borrows the mapping read-only and checks that FFmpeg released
its references before overwriting the pixels with the packet.

A packed format change reopens the encoder. Unsupported options, rejected
formats, retained input or encode failures disable packed input for that
helper and retry the same pixels with conventional NVENC, then VA-API and
software in automatic mode. Each restart requires SPS/PPS and an IDR.
Decoder selection and software encoding are unchanged.

Run `N2T_VIDEO_STAGES=1 N2T_NVENC_RGB=1 make test-video` on an NVIDIA host.
Check stderr for `n2t-encoder nvidia rgba` and `n2t-encoder nvidia bgra` during
the color round trips. The records describe successful submissions.
`nvidia yuv420p`, `vaapi nv12` and `software yuv420p` identify fallback.
A passing test alone allows fallback. Compare with the flag unset.
