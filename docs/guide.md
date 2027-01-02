# n2t guide

**Pick up where you left off.**

n2t keeps terminals, browsers and graphical apps together in tabs on a Linux host. Start a build on your desktop, then press **Ctrl+Space**, release both keys and press **d** to detach and pin your writable tabs. Reconnect over SSH from your laptop or check the same shell from your phone with `n2t --host user@host attach ID --viewer tui` in Termux.

On the desktop, press **Ctrl+Space**, then **o**, to open Live Overview. It shows up to nine live previews and can filter jobs by OSC 7501 activity. Configure individual plugins in Lua or automate terminal checks with `n2t capture` and `n2t wait`.

[Quick start](#quick-start) · [Headless](#termux-and-headless-hosts) · [Source builds](#building-from-source) · [Shortcuts](#tabs-and-picker) · [Persistence and SSH](#persistence-and-ssh) · [Development](#development-and-verification)

See the [product vision](product.md), [roadmap](https://github.com/hugoocoto/n2t/blob/main/ROADMAP.md) and [display pipelines](pipelines.md) for design goals, active work and graphics diagnostics.

## Quick start

Follow the [Linux desktop walkthrough](../README.md#quick-start) for the rolling nightly. For a fixed version, replace `nightly` in the download URL with the exact [release tag](https://github.com/hugoocoto/n2t/releases).

If you downloaded `n2t` and `n2t.sha256` manually from the same release, run this in the directory containing both files. The checksum names `n2t` relative to your working directory.

```sh
sha256sum -c n2t.sha256 && chmod +x n2t && ./n2t
```

After `n2t: OK`, the launcher prepares the app and opens the desktop picker.

Examples below use `n2t` for a CLI on your PATH. Use `./n2t` in the download directory or `build/n2t` from a checkout.

### Install a desktop entry

To add n2t to your Linux application menu, run `./n2t install desktop` from the directory containing the downloaded launcher. The entry keeps the absolute path you used, including any symlink. Run the command again if that path changes. You can point the same symlink at a new version without reinstalling the entry.

For a source build, run `build/n2t install desktop` from the checkout. The CLI records the build directory at compile time and uses it to find standard plugins. Keep the build in place. If you move the checkout, rebuild there before reinstalling the entry. To install a copy elsewhere, see [Private installations](#private-installations).

The command creates or replaces `applications/n2t.desktop` and `icons/hicolor/scalable/apps/n2t.svg` under your user data directory and prints both paths. It uses `$XDG_DATA_HOME` if it is absolute and `$HOME/.local/share` otherwise.

### Linux builds

When the release includes a compatible pair of archives, the launcher needs ordinary shell tools, `sha256sum`, `tar`, `gzip` and `curl` for HTTPS downloads. Downloaded archives need no compiler, `unzip` or sudo. The launcher needs `unzip` to extract embedded app and runtime archives. Check the [release workflow](https://github.com/hugoocoto/n2t/blob/main/.github/workflows/release.yml) for the current app targets. The launcher checks both CPU and libc. A bundled Ghostty library alone does not imply a precompiled app.

| Linux target IDs, when included | Baseline libc |
| --- | --- |
| `linux-x86_64-gnu` | glibc 2.39 or newer in the 2.x series |
| `linux-aarch64-gnu` | glibc 2.41 or newer in the 2.x series |
| `linux-x86_64-musl`, `linux-aarch64-musl` | musl 1.2.6 or newer in the 1.2.x series |

All GNU builds, including plain and [H.264 builds](../video/README.md), use the higher of the baseline and the measured glibc requirement recorded in both archives. Legacy pairs without metadata use the baseline. Check the launcher’s `min_libc` for the target before copying it to an older host.

- **Offline install.** Copy `n2t-<target>.tar.gz` and `n2t-runtime-<target>.tar.gz` beside `n2t` before first use. For example, use `n2t-linux-x86_64-gnu.tar.gz` and `n2t-runtime-linux-x86_64-gnu.tar.gz` on x86-64 glibc Linux. Versioned releases use these filenames. Nightly downloads include a SHA-256 suffix before `.tar.gz`. Run `grep -a 'linux-x86_64-gnu) app_sha=' ./n2t` with your target ID to find the matching app and runtime hashes, then remove the hash suffixes from the downloaded filenames.
- **Verification and updates.** The launcher checks each archive against its embedded SHA-256 before extraction. A mismatch stops installation. If the rolling nightly changed, fetch a matching set of files. To update n2t, replace the launcher. Under `${XDG_CACHE_HOME:-$HOME/.cache}/n2t/bin/`, each app directory is keyed by both hashes and links to a runtime keyed by its own hash. An unchanged runtime needs no new download.
- **System requirements.** The app archive includes the CLI, server, plugins and `n2t-iroh` for [SSH pairing](#ssh-pairing-and-iroh) on all four Linux targets. The runtime supplies Lua, Ghostty, SDL3, SDL3_ttf and supporting libraries. The host supplies libc, fonts, graphics drivers and desktop display and audio libraries. PDF needs system Poppler GLib and Cairo. The X11 bridge uses Xvfb. CEF is separate.
- **Source fallback.** If the target or libc is unsupported or an archive cannot be downloaded, the launcher uses the embedded source. Run `N2T_FROM_SOURCE=1 ./n2t` to force a local build. Setting `GHOSTTY=/path/to/ghostty-vt ./n2t` also selects source and supplies a library prefix.

### Platform Support

**Tier 1 requirements** for merging a PR include a full `make programs` build and all applicable `make test` suites on every platform and architecture below. Use GNU Make (`gmake` on FreeBSD).

| Tier 1 platform | Architectures | Executable ZIP check |
| --- | --- | --- |
| Ubuntu 26.04 LTS | `amd64`, `arm64` | `amd64` only |
| Debian trixie | `amd64`, `arm64` | `amd64` only |
| Alpine 3.24 | `x86_64`, `aarch64` | `x86_64` only |
| Arch Linux | `x86_64` | — |
| Fedora 44 | `x86_64` | — |
| macOS | Native `arm64`, `x86_64` under Rosetta | — |
| FreeBSD | `x86_64` | — |

The ZIP check runs `make package && unzip -tq ./n2t`.

**macOS validation is pending** for both arm64 and Rosetta in the [CI workflow](https://github.com/hugoocoto/n2t/blob/main/.github/workflows/ci.yml). The Darwin launcher creates a protected temporary hard link beside the verified executable and keeps it until the child exits. This preserves the script inode and the location of libraries relative to `@loader_path`. Launch fails if the directory does not allow a secure link, including on read-only installations. Under Rosetta, Intel Homebrew may need to build [Poppler](https://formulae.brew.sh/formula/poppler) from source for the PDF plugin.

Linux CI runs headless. It checks the Wayland and X11 bridges, builds DMA-BUF support and tests H.264 in software. It does not exercise a physical desktop or host GPU acceleration. CEF and the Web plugin are outside the Tier 1 checks.

macOS and FreeBSD builds omit the Wayland and X11 bridges and the H.264 helper. Only Linux runs checks for these components, Landlock sandboxing and sealed `memfd` transfers. Linux also uses `/proc` to look up terminal working directories, `pidfd` to monitor process exits and a child subreaper to collect orphaned processes when available.

**Tier 2 coverage** includes the [Phase 4 nightly checks](../.github/workflows/nightly.yml) and manual WSL2 validation. Nightly checks may be nonblocking for PRs.

| Tier 2 platform | Environment | Configured scope |
| --- | --- | --- |
| Termux | Native `aarch64` | Build `headless-apps`. Run the portable tests plus `test_server`, `test_server_pressure`, `test_vt_backend`, `test_term` and `test_tui`. Check CLI runtime directories with `XDG_RUNTIME_DIR`, `TMPDIR` and the `$PREFIX/tmp` fallback. |
| Debian (Linux) | `linux/arm/v7` (`armv7*`) and `linux/riscv64` (`riscv64`) under QEMU user-mode emulation | Build `core` and run portable tests. |
| OpenBSD | `x86_64` (`uname -p`: `amd64`) and `aarch64` (`uname -p`: `aarch64`) QEMU guests | Build `core` and run portable tests. |
| Android | `arm64-v8a` APK | Compile the APK and run JVM and C transport tests on the host. No device or emulator is involved. |
| WASM | Real Chromium browser | Connect to the test fixture over WebSocket and verify rendering. No physical GPU is involved. |
| WSL2 | Ubuntu `x86_64` | Follow the [manual checklist](#wsl2-manual-checklist). There is no hosted WSL2 runner. |

For each Debian and OpenBSD target above, add terminal tests after verifying that Ghostty's `libghostty-vt` works on that target. Add GUI tests after verifying SDL3 and `SDL3_ttf` there.

The official OpenBSD package indexes for 7.8 ([amd64](https://cdn.openbsd.org/pub/OpenBSD/7.8/packages/amd64/), [aarch64](https://cdn.openbsd.org/pub/OpenBSD/7.8/packages/aarch64/)) and 8.0 ([amd64](https://cdn.openbsd.org/pub/OpenBSD/8.0/packages/amd64/), [aarch64](https://cdn.openbsd.org/pub/OpenBSD/8.0/packages/aarch64/)) list SDL3. Packages for `SDL3_ttf` and Ghostty are unavailable in all four indexes.

#### WSL2 manual checklist

1. In PowerShell, run `wsl -l -v` and confirm that the Ubuntu distribution shows `2` in the `VERSION` column.
2. In that Ubuntu distribution, run `uname -m` and confirm it prints `x86_64`.
3. With the [core dependencies](#building-from-source) installed, run the following in Bash from the checkout root. The commands check that Make includes every required test, build the core and test binaries, then run each test.

   ```bash
   (
     set -e
     tests=(
       tests/bin/test_protocol tests/bin/test_framing tests/bin/test_commands
       tests/bin/test_pubsub_sharing tests/bin/test_scene_session tests/bin/test_client_sdk
       tests/bin/test_crypto_ws tests/bin/test_transport tests/bin/test_log tests/bin/test_thirdparty
       tests/bin/test_server tests/bin/test_server_pressure
     )
     make check-ci-features CI_REQUIRE_TESTS="${tests[*]}"
     make core "${tests[@]}"
     for t in "${tests[@]}"; do "$t"; done
   )
   ```

4. With WSLg and the [desktop dependencies](#building-from-source) installed, run `make programs && build/n2t --viewer sdl term` in Ubuntu. Confirm that a terminal window opens on the Windows desktop. Type `echo WSLg` in that window, verify that it prints `WSLg`, then type `exit` to end the session.

### Termux and headless hosts

Use `./n2t --headless` or set `N2T_HEADLESS=1` for the core and terminal without desktop libraries. With no further arguments the launcher shows CLI help. Android and Termux select this mode automatically. From a checkout, use `make term` or `make headless-apps`.

On Termux, install the build tools and libraries below. The launcher finds Ghostty under `$PREFIX`. Run the verified launcher from your Termux home directory.

```sh
pkg install openssh unzip make clang pkg-config lua54 liblz4 zstd libsodium jsoncpp libpng libghostty-vt libandroid-spawn
```

To display the phone's shell on a laptop, follow the [SSH setup](#ssh-connections-and-recovery). For a server-only build see [private installations](#private-installations).

### Building from source

The launcher needs `unzip` for source builds. Use a path without spaces because the default build passes unquoted paths to Zig and the compiler.

The launcher tries the bundled `libghostty-vt` for your system, then checks installed libraries for compatibility and Kitty graphics support. If none works, it needs Git and Zig 0.17.x to fetch and build the pinned Ghostty source. To override detection, run `GHOSTTY=/path/to/ghostty-vt ./n2t` with a compatible prefix containing `include/` and `lib/`.

Both `make programs` and the launcher's desktop source fallback build the [Iroh helper](#ssh-pairing-and-iroh) by default (`IROH=1`). Install Rust 1.91 or newer with Cargo, a C toolchain and CA certificates. Cargo uses `iroh/Cargo.lock` and needs access to the locked crates on the first build.

To build without Rust, run `make programs IROH=0` or set `IROH=0` in the environment before the launcher builds from source. This skips the helper without removing an existing copy. Headless builds (`make core` and `make term`) need no Rust.

The lists below cover the remaining desktop dependencies with a compatible Ghostty library. They include the optional Wayland and X11 bridges, which Make detects automatically. If dependencies are missing, `./n2t` suggests an install command for the detected package manager. It never runs the command.

<details>
<summary>Arch Linux</summary>

```sh
sudo pacman -S --needed base-devel unzip pkgconf lua jsoncpp json-c lz4 zstd libsodium \
  sdl3 sdl3_ttf fontconfig libpng poppler-glib cairo \
  wayland wayland-protocols libxkbcommon pixman mesa libdrm \
  xorg-server-xvfb xorg-xkbcomp libx11 libxdamage libxtst libxrandr libxext
```

</details>

<details>
<summary>Debian / Ubuntu (SDL3 ≥ 3.2)</summary>

```sh
sudo apt install unzip build-essential pkg-config liblua5.4-dev libjsoncpp-dev libjson-c5 \
  liblz4-dev libzstd-dev libsodium-dev libsdl3-dev libsdl3-ttf-dev \
  libfontconfig-dev libpng-dev libpoppler-glib-dev libcairo2-dev \
  libwayland-dev wayland-protocols libxkbcommon-dev libpixman-1-dev \
  libgbm-dev libegl-dev libgles2-mesa-dev libdrm-dev \
  xvfb x11-xkb-utils libx11-dev libxdamage-dev libxtst-dev libxrandr-dev libxext-dev
```

</details>

<details>
<summary>Fedora 44</summary>

```sh
sudo dnf install unzip make gcc gcc-c++ pkgconf-pkg-config lua lua-devel \
  lz4-devel libzstd-devel libsodium-devel jsoncpp-devel json-c \
  SDL3-devel SDL3_ttf-devel fontconfig-devel libpng-devel poppler-glib-devel cairo-devel \
  wayland-devel wayland-protocols-devel libxkbcommon-devel pixman-devel \
  mesa-libgbm-devel libglvnd-devel libdrm-devel \
  xorg-x11-server-Xvfb xkbcomp libX11-devel libXdamage-devel libXtst-devel \
  libXrandr-devel libXext-devel
```

The desktop build uses Fedora's own repositories. For the [software video tests](#optional-linux-h264-replay), Fedora CI also needs RPM Fusion Free's full `ffmpeg` and `ffmpeg-devel` packages. Fedora's `ffmpeg-free` lacks the required `libx264` encoder.

</details>

<details>
<summary>Manual build &amp; dependency breakdown</summary>

- **Core (`make core`)**: C11 & C++17 compiler, `pkg-config`, `lua` (5.3+), `jsoncpp`, `liblz4`, `libzstd`, `libsodium`.
- **Terminal (`make term`)** requires `libpng` for [inline Kitty images](#terminal-settings). By default, Make builds `libghostty-vt` with Zig 0.17.x from the Ghostty submodule. For `n2t-source.zip`, [fetch the pinned source with Git](#building-from-source) or [link an existing prefix](#private-installations).
- **Desktop & built-in apps (`make programs`)** also use `sdl3`, `sdl3-ttf`, `poppler-glib` and `cairo`. The app and folder pickers require `json-c` at runtime. Install `fontconfig` for automatic font fallback.
- **Optional bridges**:
  - `n2t-wl` (Wayland): `wayland`, `wayland-protocols`, `libxkbcommon`, `pixman` (+ `mesa`/`libdrm` for DMA-BUF).
  - `n2t-x11` (X11): `xorg-server-xvfb`, `xorg-xkbcomp`, `libxkbcommon`, `libx11`, `libxdamage`, `libxtst`, `libxrandr`, `libxext`.

Run `make check-program-deps` to verify prerequisites before compiling from source.

</details>

Manual builds use Zig 0.17.x to build Ghostty unless you [link a compatible installation](#private-installations). The full tarball and `git clone --recursive` include the pinned source in `thirdparty/ghostty`.

For a manual build from `n2t-source.zip`, run these commands inside the extracted `n2t-source/` directory to fetch the recorded Ghostty commit.

```sh
git init -q thirdparty/ghostty
git -C thirdparty/ghostty fetch --depth 1 https://github.com/ghostty-org/ghostty.git "$(cat thirdparty/ghostty.revision)"
git -C thirdparty/ghostty checkout -q FETCH_HEAD
```

The CLI uses the `lua` executable for optional configuration. The native picker reuses the SDL3 viewer libraries. Install Neovim to use the `nvim` app. Keep the programs, `n2t_config.lua` and Ghostty shared library in place after building.

```sh
make -j4 programs
build/n2t
```

To add just the helper later, run `make n2t-iroh`. Keep `build/n2t-iroh` next to `n2t` or in a directory listed by absolute path in `PATH`.

Bare `n2t`, `n2t gui` and `n2t picker` open the local viewer. The standard SDL viewer starts in **All**. Choose an app or session to open it in the same window. Run `n2t APP --help` for launch arguments.

Standard SDL (`n2t` / `n2t-sdl`) defaults to Protocol 1.2 desktop output. The destination runs `n2t-tabs`, `n2t-picker` and `n2t-commands --route`.

- `n2t plugins` lists discovered plugins and diagnostics. With `--host dev`, it shows the destination catalog and local viewers. Use `n2t plugins --viewers` to list just the local viewers and `n2t gui --viewer sdl` to select the SDL viewer. You can also use `--viewer ID` with `picker`, `attach`, or before an app name or `--continue`.
- Use `n2t --viewer tui term --persistent` to start a shell in your current truecolor terminal or `n2t attach ID --viewer tui --read-only` to watch one. Press **Ctrl+]** to close the viewer. The last viewer closing a temporary session stops it. The TUI shows one text grid and displays a message for graphical surfaces. SDL remains the default when both bundled viewers are installed.
- With the release launcher, `n2t plugins --installable` lists optional installs for this host and `n2t plugins --installed` shows only those in the local cache. Both show status, path, the install command and whether upgrades update the install automatically. They exclude bundled plugins and do not start a server.
- Run `n2t install NAME` to install, reinstall or update an entry. Currently only [video on Linux](../video/README.md#install-from-a-release) is available. Compatible launcher upgrades reuse it without automatically rebuilding it. Run the command separately on each host. The launcher handles `install` locally, including after `--headless`. To launch an app plugin named `install`, use `n2t -- install [ARGS...]`.
- Launching an app starts the server as needed. Use `n2t server status`, `n2t server start` or `n2t server stop` to manage it. `n2t shutdown` also stops the server and its apps. For a foreground server, run `n2t server run` locally.
- Use [continuation](#continuation) to return to a session. **Pin or detach before closing** if you need to keep a temporary app’s live work.

With [CEF and a working Chromium sandbox](../plugins/web/README.md), choose **Web browser** in the picker or run `build/n2t web example.org`. Addresses without a scheme use HTTPS. Include `http://` for a plain HTTP server. Add `--no-shm` to send raster tiles from Web to the server instead of using local shared memory.

### Unix sockets and temporary files

The server, C SDK, GUI, bridge and CLI use `n2t_default_socket_path()`. The default Unix socket is `$XDG_RUNTIME_DIR/n2t.sock`. If `$XDG_RUNTIME_DIR` is unset or empty, Android and Termux place `n2t.sock` in an absolute `$TMPDIR` or, failing that, an existing absolute `$PREFIX/tmp` directory. macOS uses `$TMPDIR/n2t.sock`. The final native fallback on all platforms is `/tmp/n2t-<uid>.sock`. A path too long for `sun_path` fails instead of being truncated.

LuaSocket cannot check peer credentials, so Lua skips the shared `/tmp` fallback. For automatic discovery with `connect_unix()`, set `XDG_RUNTIME_DIR` for both the server and the Lua client to the same absolute directory you own with mode `0700`. The platform-specific directories above must meet the same requirements. Lua checks the parent directories and socket ownership too. To bypass discovery, pass a trusted path to `connect_unix("/private/path/n2t.sock")` or run the Lua demo with `--connect unix:///private/path/n2t.sock`.

For temporary files, n2t uses an absolute `$TMPDIR`, then an existing absolute `$PREFIX/tmp` directory, then `/tmp`. The native CLI prefers `$XDG_RUNTIME_DIR` for its catalog, manager and tabs directories, using the temporary directory only if `$XDG_RUNTIME_DIR` is unset or empty.

On Linux, for local raster updates of at least 256 KiB, the server can send an immutable `memfd` snapshot to a same-UID viewer over a direct Unix socket. This requires `SHM` and `SHM_REPLAY` without `REMOTE_REPLAY`. The server allows two outstanding snapshots totaling at most 64 MiB per viewer and 256 MiB across viewers. For exact raster replay, smaller updates, exhausted budgets and remote paths (TCP, SSH and WebSocket) use inline tiles. GPU links and optional remote H.264 have separate eligibility rules.

### Configuration

With no `cli.lua`, n2t uses the same portable profile that `n2t config default` prints and `n2t config init` writes. It puts tabs at the top and sets a [29 px font](#terminal-settings), the [Gogh palette](#colors), [11 favorites](#wayland-apps-and-favorites) and [five folder roots](#folder-terminals). It explicitly sets `timeout = 30` seconds, `remote_persistent = true` and `term.scrollback = 10000` lines.

If `$XDG_CONFIG_HOME/n2t/cli.lua` exists, n2t uses the table it returns. Omitted settings keep their previous fallbacks. For example, `return {}` puts tabs at the bottom, defines no favorites and keeps the legacy folder roots, including `~/uni`.

Over SSH, a destination with a partial file inherits omitted `timeout` and `remote_persistent` settings from the client. A direct `n2t --host dev term` launch can also inherit the client’s `term.scrollback` when the destination omits it. With no file on the destination, the portable profile supplies all three values.

Run these commands on the host whose settings you want to configure.

- `n2t config path` prints the path to `cli.lua`, normally `~/.config/n2t/cli.lua`.
- `n2t config default` prints the complete editable Lua template for the portable profile without writing a file.
- `n2t config init` creates the directory and writes the same template to that path. Use `n2t config init --force` only to replace an existing file. It overwrites all custom settings.
- `n2t config update` adds missing settings using the existing fallbacks. It keeps your values, comments and formatting, and refreshes a commented reference block. It leaves your favorites alone and keeps omitted `timeout`, `remote_persistent`, `term.scrollback` and window dimensions unset.
- `n2t config reload` [rereads the configuration](#reloading-the-configuration) on a running local managed destination.

The template leaves the `window` override commented so the viewer supplies the initial dimensions. Uncomment it to request a specific size. Other commented settings let the viewer choose the font and measure cells, use the host shell and inherit colors from the theme.

**Updating safely.** `config update` accepts a literal `return { ... }` table, including nested tables. It refuses dynamic Lua such as `require` calls or computed values, unknown settings, invalid configurations, symlinks and missing files without writing anything. For dynamic configurations, compare your file with `n2t config default` and merge changes by hand.

Before writing changes, the updater saves a private backup of the original. If the file is already up to date, it skips both the write and the backup.

Here are the main window and session settings from the portable profile. Use the complete template to keep the favorites.

```lua
-- local c = require("palette") -- optional, for example to use c.base05 below
return {
    leader = "C-Space",
    timeout = 30,
    remote_persistent = true,
    -- persistent = { term = true, web = false },
    -- window = { width = 1280, height = 800 },
    folder_roots = { "~/Documents", "~/code", "~/.config", "~/Downloads", "~" },
    tabs = {
        position = "top", show_single = true,
        indicator_height = 2, padding = 10, colors = {},
    },
    -- desktop = { picker = "default-picker", tabs = "tabs", commands = "commands" },
    background_fps = 2,
    term = {
        font_size = 29,
        padding = 0,
        hide_mouse = true,
        scrollback = 10000,
        -- font_path = "Iosevka NFM",
        -- shell = "/usr/bin/fish",
        cursor_style = "block",
        cursor_blink = false,
        copy_on_select = true,
        colors = {}, -- for example, { cursor = c.base05 } with the optional palette
    },
    picker = { colors = {} },
    gui = { colors = {} },
}
```

#### Reloading the configuration

The managed desktop watches `cli.lua` for changes. Run `n2t config reload` to force a fresh read after editing an imported Lua module or changing `cli.lua` without changing its size, modification time or inode.

This command is available only through the CLI. Run it on the destination host itself, without `--host` or other flags. It prints `reloaded` on success. If the local managed destination is stopped, the command fails without starting it.

Reload validates the entire `apps` table. A single invalid favorite, such as `editor = { cmd = {} }`, rejects the whole change. If reading or validating the configuration fails, the command reports the error and the running desktop keeps its previous configuration. Fix the file and run the command again.

- **Live updates** apply to the local viewer’s theme, font and pointer hiding, the running terminal’s theme and `term.selection`, and the desktop’s tabs and shortcuts. Other plugins can keep their initial colors. Use `leader` for the command chord. It takes precedence over the compatibility alias `prefix`. Set either to `false` to disable the chord.
- **Open pickers** refresh when their settings change. Favorites and desktop app discovery affect **All**. Changes to `picker.hosts` refresh local **All** and **Running**. Changing `folder_roots` refreshes **Folders**. Changes to `theme` or `picker.colors` refresh the open picker.
- **New sessions** use the destination’s shell, cursor, scrollback, grid, `term.padding`, `term.copy_on_select`, background frame rate and session lifetime settings. Set `persistent = { term = true, board = false }` to override local program defaults. Over SSH, `remote_persistent` controls the default for all programs. The destination’s `timeout` and `remote_persistent` take precedence over local settings. The CLI, new-tab shortcut and both pickers use `timeout` in seconds after the last viewer is lost. Set it to `0` for immediate expiry. Explicit launch flags take precedence.
- **New windows** use the local viewer and initial SDL window dimensions in pixels. Explicit `n2t gui --width` and `--height` options win. App surface dimensions are independent. SSH windows keep their initial local viewer appearance.

#### Desktop and tabs

The `desktop` entries select installed plugin IDs for each role. The picker also handles Overview by default.

Configure the tab strip on the destination in `tabs`.

- `position` places the strip at the `"top"` or `"bottom"`. An explicit `height` sets its height in pixels, with a 12 px minimum. Omit it to fit the font with a minimum of 32 px.
- `show_single = false` gives a single tab the whole window. The strip returns when you open a second tab.
- `indicator_height` sets the active line’s thickness in pixels, up to the strip height. Set it to `0` to hide the line.
- `padding` adds space on both sides of each label. It defaults to 10 px per side.

### Wayland apps and favorites

Run `n2t wl <cmd...>` on the app host to open a persistent tab. Put tab options before the command. Use `--` to separate the app and its arguments from bridge options.

The portable profile configures VLC, Helium, Zathura, Sioyek, mpv, Obsidian, Firefox, GIMP, LibreOffice, Kdenlive and Volume Control. Each favorite appears in **All** when its bridge is installed (`n2t-x11` for VLC, `n2t-wl` for the rest). Install the apps you want on the host that launches them.

- **Kdenlive** runs `kdenlive` from the app host’s `PATH`. The template also includes a commented AppImage example. Replace its placeholder with the path to your executable before enabling it.
- **Firefox** uses `firefox --no-remote -P n2t`. Create the named profile once on the app host and reserve it for n2t so a separate Firefox instance can run outside n2t without competing for the profile lock.

```sh
firefox -CreateProfile n2t  # Run once
build/n2t wl -- firefox --no-remote -P n2t
build/n2t wl --width 1280 --height 720 -- chromium --ozone-platform=wayland
```

The [`n2t-wl` plugin](../plugins/wl/wl.n2t.json) gives the child a private `WAYLAND_DISPLAY`, unsets `DISPLAY` to prevent fallback to X11 on `:0`, and sets `LIBGL_ALWAYS_SOFTWARE=1` in software mode. For X11-only apps, use `n2t x11` or set `backend = "x11"` in a favorite.

The Wayland bridge handles popup menus, subsurfaces, keyboard and pointer input, resizing and automatic tab titles. Stopping the session terminates the child process group.

**Keyboard layout.** The SDL viewer sends its active layout when it gains focus, when the desktop changes the focused app and when SDL reports a layout change. Both bridges keep physical key positions for shortcuts and games. The X11 bridge uses `xkbcomp` on its private Xvfb display. Older peers keep their existing keyboard behavior. If an update fails, the bridge keeps the last working map.

The layout covers printable keys, Shift, right Alt (AltGr) and Shift+AltGr. SDL must expose those levels. Dead keys, compose sequences, IMEs, custom modifier assignments and additional levels may differ from the viewer. Each private display uses the last layout supplied by an authorized writer.

**Automatic local GPU delivery.** On Linux, the managed desktop tries GPU delivery for the standard Wayland bridge and a compatible local SDL viewer. It respects an explicit SDL renderer. Use `N2T_GPU_LINK=0 n2t wl -- ...` to force raster in a fresh viewer. Set the override before starting the server as well to disable GPU grants. An existing server keeps its startup environment. Save work before stopping a server because stopping it ends its apps. Standalone peers still require `N2T_GPU_LINK=1` at both ends. Treat configured development plugin directories as trusted.

Use this only with trusted local programs and viewers. The bridge shares a writable copy with the sole local writer. Look for `GPU transfer` and `GPU link active` in the log. This needs compatible EGL export and GLES2 import, a DMA-BUF application and an unobstructed layer that fits inside the surface. Unsupported hardware, clipped or overlapping content and a second visible viewer return the bridge to raster uploads. The server then selects replay for each viewer using its negotiated capabilities. The remote active writer can qualify for H.264. A joining viewer waits for the bridge to confirm the saved image is current. If the bridge stalls, the first frame waits until it recovers. Closing the second viewer allows GPU delivery to resume. SSH never receives a GPU descriptor.

A focused writable viewer exchanges UTF-8 text with Wayland apps through the session clipboard. Clearing the app’s selection or replacing it with an image cancels a pending text copy. Image data stays local.

`n2t-x11` switches RandR modes as you resize the tab, up to the [Xvfb virtual screen limit](../plugins/x11/README.md) (normally 4096 × 4096). If VLC shows solid green video, try software decoding for that launch with `n2t-x11 -- vlc --avcodec-hw=none`.

To customize favorites, edit the `apps` table in the destination's `cli.lua`. If you have no file yet, run `n2t config init` first to keep the portable favorites. Merge the entries you want from this example. Use an argument list for a simple shortcut or a full table for a custom label, environment, persistence and initial size.

```lua
return {
  apps = {
    helium = { cmd = { "helium" }, reuse = true },
    zathura = { "zathura" },
    vlc = { backend = "x11", cmd = { "vlc" }, background_fps = false },
    xeyes = { backend = "x11", cmd = { "xeyes" }, background_fps = 0 },
    browser = {
      name = "Firefox",
      cmd = { "firefox", "--no-remote", "-P", "n2t" },
      env = { MOZ_ENABLE_WAYLAND = "1" },
      persistent = true,
      width = 1280,
      height = 720,
    },
  },
  discover_desktop_apps = false,
}
```

With `N2T_CAP_VISIBILITY`, the server sends `VISIBILITY_EVENT` separately from `FOCUS_EVENT`. Wayland and X11 apps run at full rate while visible and focused. An unfocused app still shown anywhere, even just in Overview, uses `background_fps` (default 2 fps).

When the last view disappears, the bridges pause capture while the app keeps running. Once hidden, they perform no steady-state DMA-BUF readbacks or X11 captures. Wayland also reports `suspended` to `xdg_toplevel` clients at version 6 or later. Reattaching triggers an immediate full refresh. Older servers still signal focus changes.

The global `background_fps` applies to Wayland, X11 and Web. A favorite’s `apps.<id>.background_fps` overrides it. Set either limit to an integer from 1 to 60 fps, use `0` to pause frames while the app keeps running, or use `false` to disable throttling, including the hidden pause. For a single launch, pass `--background-fps N` or `--no-throttle` before the command.

```sh
build/n2t x11 --background-fps 0 -- xeyes
build/n2t wl --no-throttle -- vlc
```

Save to reload the launcher live. Press `<leader>Space` to find favorites in **All**, or run `n2t <app-id>` (for example, `n2t helium` or `n2t browser`). To bypass the matching favorite and run the executable directly, use `n2t wl -- helium`. A local favorite is temporary by default. Set `persistent = true` as in the `browser` example to keep it running after the last viewer closes.

With `reuse = true`, running `n2t helium` or selecting Helium in **All** focuses or attaches to a live, accessible session for that favorite on the same destination. Its persistence stays unchanged. With `--detach`, only persistent sessions qualify for reuse. If none exists, n2t starts one. Reuse defaults to `false`. A custom `--name`, extra arguments such as `n2t helium https://example.org`, or a direct launch such as `n2t wl -- helium` starts a new provider.

Chromium and Helium can forward new windows to an existing browser process. To run independent instances, give each favorite a separate profile, for example `cmd = { "helium", "--user-data-dir=/home/alex/.config/helium-work" }`. Use your own absolute path. Separate profiles have independent cookies, logins and extensions.

For native touchpad gestures, use an n2t server that supports gestures and launch Helium through the Wayland bridge with `build/n2t wl -- helium --ozone-platform=wayland`. Build the SDL viewer with the optional `wayland-client` 1.22+ development files and run it on Wayland to capture two-finger scrolling. The viewer forwards finger movement and lift-off so Helium can keep scrolling after a flick. With SDL 3.4+, pinch to zoom falls back to **Ctrl+wheel** when the server or app lacks native pinch support.

Set `discover_desktop_apps = true` to include installed `.desktop` apps in **All**. Discovery is off by default. On Linux, n2t honors [PrefersNonDefaultGPU=true](https://specifications.freedesktop.org/desktop-entry/latest/recognized-keys.html) for discovered apps when it finds an executable `prime-run` on an absolute PATH entry. Explicit favorites take precedence.

The template includes three commented Balatro examples. To enable one, uncomment it in the `apps` table and replace `/path/to/Balatro` with the directory containing `main.lua` on the app host. If you use an example from the `config update` reference block, copy it into `apps` first. Updates replace that block.

On an Intel/NVIDIA laptop with Intel as the default, use `cmd = { "prime-run", "love", "/path/to/Balatro" }` to offload just that app to NVIDIA. The plain `love` command uses the default GPU. For EGL apps, `env = { __EGL_VENDOR_LIBRARY_FILENAMES = "/usr/share/glvnd/egl_vendor.d/50_mesa.json" }` selects Mesa for the bridge and app if that file exists. This selects Intel only when Intel is the active Mesa device. GPU selection works with normal raster delivery. The `N2T_GPU_LINK` setting controls how frames reach the viewer.

The build detects `wayland-server`, `wayland-protocols`, `xkbcommon` and `pixman-1` and uses `wayland-scanner`. The [integration test](../tests/test_wl.c) also needs `wayland-client`.

### Plugin isolation

On Linux, `n2t-image`, `n2t-pdf`, the server-facing `n2t-picker`, `n2t-tabs` and `n2t-commands` restrict themselves with the Landlock LSM after opening startup resources. They use the kernel’s Landlock ABI to restrict filesystem access, TCP bind and connect (ABI 4+), abstract Unix sockets (6+), pathname Unix sockets (9+) and UDP bind, connect and send (10+). Existing connections remain usable. Unsupported systems skip Landlock.

Image and PDF prompts allow file reads until you select a file. PDF can retain read access to that file for live reload.

### Component versions

Run `./n2t --version` for the one-line CLI build or `./n2t version` for the CLI, protocol, standalone server, SDL GUI and video helper versions. Add `--all` for plugin versions and the Ghostty VT header version when available at compile time. GUI and plugin versions come from validated manifests. This command never launches a viewer or probes a plugin.

Use `./n2t --host me@dev version --all --json` to inspect the remote installation over SSH. JSON uses `null` for unavailable components and maps plugin IDs to versions under `plugins`. Plugins without manifests are omitted.

### Capabilities

Run `./n2t capabilities` to see which features the build understands on the wire (`wire`) and which graphics and video features work in the current environment (`runtime`). Add `--json` for scripts.

`./n2t capabilities check me@dev` compares both hosts. The SSH column (`available` in JSON) estimates what a session can use. SSH excludes shared memory and GPU links. H.264 requires remote encoding and local decoding. Each session negotiates its actual features when it connects.

### Reporting a bug

Run `./n2t --report` to preview a Markdown template with the CLI build fingerprint, protocol version, OS, kernel, CPU architecture and desktop/display details. The installed CLI prepares it offline without starting a session. In a desktop terminal, answer `y` to open a prefilled [GitHub issue](https://github.com/hugoocoto/n2t/issues/new). Add reproduction steps, review the details and submit it yourself.

To save the template without a prompt, run `./n2t --report > report.md`.

### Logs and crash reports

Check the host running the failing process. Server and plugin logs for remote sessions are on the remote host. The log is `$XDG_STATE_HOME/n2t/n2t.log`, defaulting to `~/.local/state/n2t/n2t.log`. Fatal signal reports go to `crash.log` in the same directory.

```sh
state="${XDG_STATE_HOME:-$HOME/.local/state}/n2t"
tail -F "$state/n2t.log"  # Press Ctrl+C to stop following
cat "$state/crash.log"
```

Check `n2t.log.1` for older entries. If neither state directory is usable, look in `n2t-$(id -u)/` under the host's [temporary directory](#unix-sockets-and-temporary-files). Review `n2t.log` and any rotated logs before sharing them. Plugin and application stderr can contain private information.

### Private installations

For a headless host, `make core` builds without `libpng`. Keep `n2t`, `n2t-server` and `n2t_config.lua` together. Check the service with `n2t server start`, `n2t server status` and `n2t server stop`. Install a viewer on the machine displaying the session.

For a terminal too, use `make term` (alias `make headless-apps`). Keep `n2t-term` and `ghostty-vt/lib/` alongside the core files. The terminal requires `libpng` for inline images and builds without SDL, Poppler or Cairo.

For a manual Linux build with a matching Ghostty installation outside the system library path, link its prefix before running Make so the terminal can find the library at runtime. Replace the example path with an absolute path. GNU `ln -sT` leaves an existing `build/ghostty-vt` untouched.

```sh
mkdir -p build && ln -sT /absolute/path/to/ghostty-vt build/ghostty-vt && make term
```

For a relocated desktop, run `make programs`. Copy the core files, sibling `n2t-*` programs, staged `plugins/` directory and `ghostty-vt/lib/libghostty-vt.so*` together, preserving relative symlinks. Export `N2T_PLUGIN_PATH="$prefix/plugins"` with the absolute installation prefix before starting the service. Run `"$prefix/n2t" plugins` to check the selected paths. The verified bundle also works without web and PDF.

The external examples require Python 3. To try the [counter](../examples/external-app/README.md), [picker](../examples/external-picker/README.md) and [viewer](../examples/external-viewer/README.md), install their executables in `${XDG_DATA_HOME:-$HOME/.local/share}/n2t/plugins/` and check for `counter`, `alt-picker` and `alt-viewer` in the listing. Installing `alt-picker` demonstrates discovery. Standard SDL uses the destination’s `default-picker` unless you set `desktop.picker`. Installing `alt-viewer` alongside `sdl` makes automatic viewer selection ambiguous, so pass `--viewer sdl` or set `viewer = "sdl"` in `~/.config/n2t/cli.lua`.

### Tabs and picker

The tab workflow puts independent app sessions in one SDL window. When there is room, the window shows a tab strip. A background highlight marks the active tab. Click a tab to switch to it, or drag and drop it along the bar to reorder tabs. Labels stay the same when you switch tabs. The viewer renders one app at a time while the other apps keep running. Tab groups have no pane splits.

Press **Ctrl+Shift+F** to toggle performance stats in the top-right corner of the SDL window. The viewer reserves this shortcut. Once per second, **FPS** shows how many times per second the window presented new app content, **Frame** shows the latest gap between those presentations, and **Ping** shows the round trip to the connected n2t server. Ping excludes app rendering and display time. Multiple updates presented together count as one frame. An idle window shows zero FPS and a dash for frame time.

Among surfaces rendered with a texture, the panel selects the one with the largest configured pixel area. If none has a texture, it uses the largest draw-list surface. Ties go to the first surface drawn. **Src** shows the texture dimensions before scaling, or the configured dimensions for a draw list.

The path describes the last update displayed for that surface. **Local SHM** means shared-memory damage, **Raster tiles** means pixels carried in protocol messages, and **SHM + tiles** means both in one frame. **GPU link** appears once a linked frame is displayed. A second visible viewer stops GPU delivery for that surface and triggers raster replay. GPU delivery can resume when only one viewer remains. **H.264** shows the SDL upload format and **Decode** names the local decoder. During recovery the label stays with the previous picture until its replacement is ready.

**SDL** names the local renderer. **Device** shows the name it reports when available, which can be a software renderer such as llvmpipe. Short windows keep FPS and picture details first.

**Listed clients** is the server’s session count at discovery, before this viewer attached. Ordinary sessions count session attachments, excluding surface-only attachments. A managed presentation can report a fixed count of one. This snapshot does not track arrivals, departures or distinct physical devices. It is omitted without a matching list entry. The viewer receives no remote GPU or encoder model.

**Rx proto** shows incoming n2t protocol bytes per second over the last sampling interval (decimal MB/s, kB/s or B/s). It counts message headers and encoded payloads as the viewer processes them, including control traffic such as ping replies. It excludes outgoing traffic, encryption and transport overhead, file descriptors, shared-memory pixels and traffic on the separate GPU link. Large local screen changes can therefore show very little traffic.

**In>Frm** measures the time from the latest non-modifier key press, text input, click or scroll to the next app frame presented by SDL. It uses the SDL event timestamp when available and falls back to local submission time. The overlay shows the latest completed sample each second, or a dash if none qualified. Samples expire after one second. The viewer cannot tell which input caused a frame or when the monitor displayed it. If an event produces no visible change, the timer can run until a cursor blink hundreds of milliseconds later, even when typing feels instant. For a verified pixel change, use the [key-to-pixel benchmark](../tools/bench/README.md#terminal-key-to-visible-pixel).

During games and video, continuous animation can make **In>Frm** look faster than the actual response. Check **FPS** and **Frame** too. If a local game feels slow at 1080p, try a smaller window to reduce the number of pixels copied per frame. The [playback test](../tools/bench/README.md#local-browser-animation-and-video) compares window sizes using the same offline clip.

With SDL 3.4+, pinch on the touchpad to zoom in apps that support Ctrl+scroll.

By default, **Leader** means **Ctrl+Space**. Press and release it, then press a command key within three seconds. Use `--prefix C-b` to change the prefix.

| Key | Action |
| --- | --- |
| ? | Request Help |
| Space, w | Open All or Running |
| s | Open the text tree session picker |
| o | Open graphical Overview in this window |
| c, Shift+c | Open a terminal tab or a separate terminal window |
| f | Open Folders and choose a terminal directory |
| Tab, Shift+Tab, 1–9 | Select the next, previous, or numbered tab |
| p | Toggle persistence for the active app |
| x | Ask to stop the active app in the current window |
| Shift+d | Detach only the active tab and keep it running |
| d | Detach the window and pin its writable apps |

Configure shortcuts on the destination in `$XDG_CONFIG_HOME/n2t/cli.lua` (normally `~/.config/n2t/cli.lua`). This example changes the leader to Ctrl+B, moves new tab to **t** and disables single-tab detach.

```lua
return {
    leader = "C-b",
    mappings = {
        ["desktop.tab.new"] = "t",
        ["desktop.tab.detach"] = false,
    },
}
```

Unspecified commands keep their defaults. Use `false` or `""` to disable a binding. The shortcut examples in this guide assume defaults.

The SDL desktop window title follows the active session on tab switches and renames. It shows `<session>` locally and `<session> @ <host>` over SSH, including the username if supplied.

**Check the top edge before typing.** Writable local Unix sessions use the full window. For remote, unknown, or read-only connections, the local viewer reserves a 4 px line above the desktop and draws it after the remote content. The color comes from the viewer’s connection settings. A red segment on the right means read-only. Colors can repeat across hosts. Tabs and Overview use `N2T_DESKTOP_ORIGIN` for the host badge and show `[RO]` for read-only views. Those badges and the window title can come from the remote host.

Standard SDL still lacks a visible **Leader+?** overlay. Use the table above for default shortcuts.

A **◆** beside a tab name means the session is persistent. The same diamond appears in green on Overview cards. Press the prefix then **p** to toggle it.

Press **Leader+x** to request confirmation on the destination desktop. Press **y** to stop the active app for all viewers or Esc to cancel.

Server-hosted `n2t-commands` and `n2t-picker` accept a stop confirmation only after the viewer sends `FRAME_ACK` for the prompt on its private desktop UI.

A read-only viewer ignores **p**, **x**, **Shift+d** and **d** after the prefix. Use the window’s normal close control to leave.

Press **Ctrl+Space**, release both keys, then press **Space** to open **All** alongside the current app. Esc returns to that app. Choosing a result closes the picker and opens or focuses the selected app. A failed launch leaves the picker open.

Type immediately to filter the **All**, **Running** and **Folders** lists. Esc clears the query or closes an empty picker. Files and Live Overview start in navigation mode. Press **/** there to search. While search is open, printable keys such as h, j, k, l and / enter text. Ctrl+U clears the query. Esc exits search in the overview and Files.

**All** searches apps and sessions. **Running** (`n2t picker --running`) lists sessions only. In picker menus, Ctrl+N moves down and Ctrl+P moves up. The arrow keys and Ctrl+J/K also work.

**Cross-host session search** is opt-in. Set `picker.hosts` in your local `cli.lua` by adding `hosts = { "dev", "me@prod" }` to the `picker` table. **All** and **Running** show local sessions immediately, then add results labeled by host as the listed SSH hosts respond. Unreachable hosts appear as **Offline** without blocking the picker. Press **F5** to refresh local sessions, clear cached remote results and query the configured SSH hosts again. If a previously offline host responds, its sessions appear without you having to reopen the picker.

Press **Enter** to launch the selected app with defaults or attach to an existing session. With an empty query, press **Backspace** on an app to set its session name, working directory or other launch options. Move between fields with Tab or Ctrl+N/P. Press Enter to launch or Esc to go back. In search and text fields, Backspace deletes the previous character.

Bundled apps can start without arguments from the CLI or picker. Discovered apps can require arguments, such as the [counter](../examples/external-app/README.md) label. Image and PDF open a prompt for a file path and Web asks for a URL. Enter submits, Ctrl+U clears the field and Esc closes the prompt. File paths refer to the app host. Supply the argument at launch to open the content directly.

Use `<leader>s` for the text tree session picker and `<leader>o` for graphical Overview. Builds that still bind both keys to Overview have the earlier shortcut layout.

**Live Overview** zooms out to show the current window’s tabs, saved groups and other sessions in rows. The current tab starts with a highlighted border. Use ↑/↓ or k/j to move between rows and ←/→ or h/l to move between tabs. Enter opens the focused tab in the same window. You can also click to focus or double-click to open. Esc returns to the previous app. To open a separate viewer from a shell, run `n2t picker --overview`. The CLI also accepts `--tree` as an Overview alias.

Terminal tools that emit OSC 7501 show activity badges in the tab bar. In Live Overview, press **a** with search closed to show only blocked, completed or failed jobs. Press **a** again to show all tabs.

With search closed, use these keys on the focused card.

| Key | Action |
| --- | --- |
| g / Shift+g | Focus the first / last tab in this row |
| Shift+h / Shift+l | Move the tab left / right |
| Shift+j / Shift+k | Move the tab into the row below / above |
| r | Enter a new session name, then Enter to save or Esc to cancel |
| p | Pin or unpin the session |
| d | Detach this tab from the current window and keep its session running |
| x | Ask to stop this session for everyone. Press y to confirm or Esc to cancel |

Moving a tab into **This window** attaches it. Moving it out keeps the session running and pins it. If this window is the only row and has several tabs, Shift+j moves the selected tab into **Other sessions**. Reordering other sessions lasts for this window. Saved groups retain their order for reattachment. Renaming preserves the session’s persistence setting and running process. Names can include dots and slashes.

The focused preview stays centered as you move, even at the first or last tab or group. The edges show roughly a third of each neighboring preview, with adjacent tabs on the left and right and adjacent groups above and below. An edge stays empty if there’s no neighbor in that direction. The session total stays in the corner. Search shows matches out of that total.

The overview shows up to nine live read-only previews. Previews use the viewer’s terminal fonts and scale each scene into its card without sending input or resizing the app. This works locally and over SSH. A card remains selectable if its preview is unavailable. On slow connections, the server estimates drain time from frame acknowledgments and skips intermediate preview updates. Typing and other viewers need not wait for a slow card.

An external Overview with a `preview_only` grant can list and watch sessions and request preview views only. A desktop-bound Overview shares the desktop’s session scope. Revoking access discards queued frames and unsent shared-memory snapshots.

Press / or Ctrl+F to search. While editing, ←/→ move the caret and ↑/↓ change groups without leaving search. F5 reloads sessions. Ctrl+Shift+P toggles persistence (◆), and Ctrl+Delete asks before stopping the focused session. Read-only viewers can search, navigate and open sessions in read-only mode.

### Independent desktops

Viewers attached to the same app share its content. Each viewer controls its own tab order, focus, Overview, searches, help and confirmations. Switching tabs leaves other viewers where they are. Restoring a group or reconnecting preserves independent navigation. Any future follow mode would require separate opt-in and presenter consent.

When viewers use different font or cell sizes, the running app keeps its grid. The viewer fits the shared canvas proportionally with nearest-neighbor scaling and maps pointer and scroll positions back to surface coordinates. Start a new session to use a new grid.

### Persistence and SSH

Persistence keeps a running app alive between viewers. Stopping the server, exiting the app or rebooting the host ends the live session.

If you used the retired system monitor, remove its `monitor` entry from the `persistent` table in `cli.lua`. Lua checks ID syntax. The catalog reports stale settings for unavailable apps.

Remote sessions and sessions launched with an explicit name are persistent by default. Locally, the same default applies to Neovim, whiteboard and direct launches with `n2t wl` or `n2t x11`. Other local bundled apps default to temporary. Independent apps can request persistence with `default_persistent: true`. Use `-p` or `--persistent` to keep a session running, `--temporary` to override a default, or `--detach` to launch a persistent session without a viewer.

**Normal close.** Closing a window releases every tab, including hidden tabs. Each app keeps running while another viewer remains. Read-only viewers count. Overview previews do not. On the last normal close a temporary app stops immediately, regardless of `--timeout`. A pinned app (◆) stays running without a countdown while the server and supervisor run.

**Detach.** Use **Leader+d** to pin the window’s writable apps and save their tab order. Read-only siblings close normally. Attach to a saved member to reopen surviving pinned members with that member focused. **Leader+Shift+d** detaches only the active tab after confirming its pin. If confirmation fails, the tab stays attached. Other tabs keep their pin states. During an SSH outage, check that remote pins took effect once connectivity returns.

**Viewer loss.** If the supervisor detects loss of the last viewer through a crash, coordinator failure or managed GUI `SIGTERM`, a temporary app gets 30 seconds of grace by default. Set `--timeout SECONDS` at launch, or use zero for immediate expiry. `n2t list --json` shows remaining seconds in `expires_in`. Reattaching during grace clears the countdown and preserves live work. After expiry or app process exit, that work is gone.

Use `n2t attach ID_OR_NAME [--read-only]`, `n2t pin ID_OR_NAME [--name NAME]`, `n2t unpin ID_OR_NAME` or `n2t toggle ID_OR_NAME`. All-digit names are reserved for IDs. **`n2t stop ID_OR_NAME` ends the app for everyone**, including pinned apps.

#### Continuation

Run `n2t -c` or `n2t --continue` for the last recorded writer exit on this host. Use `n2t --host dev -c` for that SSH destination. History retains the effective prefix and lasts until the runtime directory is cleared. A window close or detach records only the active writable tab. Detaching that tab alone records it even if the window stays open.

- If the original launch is live, continuation rejoins it and restores eligible group members. A pinned close, detach or close with another viewer remaining saves no command to rerun.
- Only a writer closing the last view of an active temporary app saves a relaunch recipe. Continuing runs the command again with its saved options and working directory. It gets a new `launch_id` and fresh process state. Commands can repeat side effects.
- A spectator closing the last view stops a temporary app without recording history or a recipe. Viewer loss and grace expiry also save no recipe. **Explicitly stopped apps stay stopped.** Continuation rejects a replacement even if it reuses the same name or ID.

#### SSH pairing and Iroh

On the host you want to reach, enable SSH and run `n2t pair` or `n2t pair --gui`. Use `n2t pair --port 2222` if SSH listens on port 2222. Scan the live QR code on the other device or run `n2t pair --import -` on a second desktop and paste the URI at the hidden prompt. Keep the QR and URI private. A live card can authorize one device's SSH key within 120 seconds.

The first live local SSH pairing automatically starts `n2t-iroh` when available. It needs an absolute `XDG_RUNTIME_DIR` and forwards to `127.0.0.1` on the selected SSH port (default 22). A running helper on that port can be reused. The v3 card includes the endpoint ID alongside direct addresses. If the helper is unavailable, pairing can still use direct SSH. `--uri`, `--json` and `--no-enroll` never start the daemon. For a different machine, supply its own ID with `--iroh Z32` or use `--no-iroh`.

**Network privacy.** The daemon advertises its endpoint on the LAN using mDNS. Iroh also uses N0 discovery and relay services, so starting it can contact external servers even for local pairing. Discovery exposes endpoint information and relays can observe connection metadata. Peers that know the ID can reach the forwarded SSH service. SSH still checks the host key, authenticates the user and encrypts the session. Verify the host fingerprint independently.

After startup the helper saves the SSH destination in `${XDG_STATE_HOME:-$HOME/.local/state}/n2t/iroh.enabled`. For `127.0.0.1` it saves just the port. For other loopback addresses it saves the full address and port, such as `[::1]:2222`. The local manager restores that destination on later starts. Keep the `n2t` directory private (`0700`) and the marker a regular file (`0600`) with a single link, both owned by your user. The manager ignores unsafe or malformed markers. An older empty marker means `127.0.0.1:22`. Keep `iroh.key` private.

Use `n2t pair --no-iroh` for one pairing without Iroh. To disable automatic startup and automatic inclusion of the endpoint ID, export `N2T_IROH_AUTO=0` in the environment of both the pairing command and the manager before they start. This also omits a running daemon's ID unless you explicitly supply `--iroh Z32`. Neither setting stops an existing daemon or removes previously enrolled SSH keys.

#### SSH connections and recovery

To display a shell from Termux or another host on your laptop, enable SSH on the laptop, put `n2t` on its noninteractive PATH and run `n2t server start` there. SSH runs `n2t bridge` on the laptop to relay data to the local server socket. On the sending host, install OpenSSH (`pkg install openssh` on Termux) and run the following command.

```sh
n2t --connect user@host term --session phone
```

Use `host` for your default SSH login or supply a full `ssh://`, `unix://`, `tcp://` or `ws://` URI. The launcher selects the terminal build automatically. The older `./n2t --headless --connect ssh://user@host --session phone` still works. With a desktop build that includes Wayland, use `n2t --connect host wl -- COMMAND` to display a local Wayland app on the server.

In an interactive terminal, SSH can prompt for a host key and password or passphrase without a preconfigured key or SSH profile. Verify the fingerprint before accepting. Keep the command running and run `n2t attach phone` on the laptop. The shell runs on the sending host.

Run **`build/n2t connect`** locally to open the remote picker. Keep `n2t-connect` next to `n2t` and install the OpenSSH client. The remote host needs a matching build with `n2t` on its noninteractive PATH. App paths refer to the remote host. Tabs share one host per window.

1. Enter your SSH username, press Tab, enter the hostname or SSH alias and press Enter.
2. If OpenSSH asks about a new host, compare the fingerprint with one obtained independently from the host administrator. Use Page Down to read a long prompt. Cancel is selected by default. Only after a match, press Tab then Enter to approve. Press Esc to cancel.
3. If prompted, enter your password or key passphrase in the masked window. The local helper sends the answer directly to OpenSSH. A key or agent may sign you in without a prompt.

The picker and its viewers reuse a private SSH connection for that exact `user@host`. OpenSSH checks your configured host keys. New approvals last only for this run, even if OpenSSH reports that it permanently added a key. On exit, the command closes the connection and removes its temporary files. If the connection drops and batch authentication fails, run `n2t connect` again.

**SSH uploads.** Drop a local file into a writable SSH viewer or press **Ctrl+Shift+V** to paste a clipboard image. Clipboard text takes precedence. Check the destination, file name and size in the prompt, then press **Enter** to upload or **Esc** to cancel. Each upload is limited to 25 MiB. The viewer stores the file in a private subdirectory (`0700`) of the remote host's [temporary directory](#unix-sockets-and-temporary-files), inserts its shell-quoted path and removes the subdirectory and its contents when the viewer exits.

For initial images and exact repairs after video, the native remote viewer offers `RGB8_REPLAY`. The server can omit the alpha byte when every pixel in a tile is opaque and the result beats the usual raw or Zstd-compressed RGBA tile. Older peers, tiles with transparency and partial updates keep RGBA.

The current native viewer and overview previews automatically request lossless Zstd compression for large draw lists over SSH. Both the server and the receiving viewer or preview must support `DRAW_ZSTD`. If either peer lacks that capability, draw lists stay raw. A beta terminal can still supply draws for compression by a current server. Small lists and direct Unix connections stay raw. This works independently of OpenSSH compression.

To opt into draw prefix compression for a remote connection from the native GUI, run `N2T_ZSTD_PREFIX=1 build/n2t --host dev attach work`. With `ZSTD_PREFIX` negotiated, level-1 Zstd can reuse the last decoded draw list only after acknowledgment on the same surface and attachment. Resize, reconnect or an uncertain base triggers a complete, independently decodable list. The server also uses standalone delivery whenever it is as small or smaller.

If you customize `UserKnownHostsFile`, use paths without spaces. For multiple files, use absolute paths. OpenSSH's `ssh -G` output drops quotes, so `connect` rejects ambiguous paths that could cause it to read a different trust file.

For direct access, try `build/n2t --host user@hostname list` or `build/n2t --host user@192.0.2.10 nvim README.md`. An SSH alias is optional. `attach ID --read-only` opens a separate viewer and limits input there. It leaves the SSH account’s permissions unchanged.

Direct `--host` commands, management requests and the GUI bridge use `ssh -T -o BatchMode=yes`. They require noninteractive authentication or an existing connection.

In an interactive terminal with no configured `ControlPath`, n2t can set up automatic SSH multiplexing. It tries `$XDG_RUNTIME_DIR`, `$TMPDIR`, `$PREFIX/tmp` and `/tmp` in order for a private control directory. The expanded socket path, including OpenSSH's temporary suffix, must fit OpenSSH's path limit. If no candidate fits, n2t uses ordinary batch SSH.

To share a connection across separate commands on a trusted computer, optionally add this block to your local `~/.ssh/config`. Replace `host` with the same hostname or IP throughout and keep `~/.ssh` private.

```sshconfig
Host host
    ControlMaster auto
    ControlPath ~/.ssh/n2t-%C
    ControlPersist 10m
```

Run `ssh user@host true` interactively, verify any new host key and sign in. Then `build/n2t --host user@host list` reuses that connection. It expires after 10 minutes with no clients. Repeat the interactive login after expiry, or run `ssh -O exit user@host` to close it early once all viewers are done.

By default, SSH viewers require explicit release. A lost acquisition reply or a coordinator crash before release can leave a temporary app running indefinitely. To recover from these losses, set `N2T_SSH_LEASES=1` on the client when starting a window. Older clients, remote helpers or supervisors still require explicit release.

**Enable this only if SSH has spare command channels while the display is connected.** The client confirms each negotiated lease and renews it every 10 seconds, including for hidden tabs. After 45 seconds without renewal, the supervisor counts that viewer as lost. If it was the last viewer, a temporary app stops after its additional `--timeout` grace period unless you reattach, even if the display still works.

Once SSH reports a lost connection for an active managed tab, the window shows **Reconnecting...** and retries after 250 ms, 500 ms, 1 second and 2 seconds. Each attempt has up to 5 seconds to restore the same running session. Recovery checks the session ID, wire name, program, `launch_id` and any negotiated lease token. An expired token requires a fresh attach, even during grace. Read-only viewers stay read-only. Input typed on the reconnect screen is discarded. Input sent before SSH detects the outage can still reach the app. Check the restored screen before repeating a command.

If a silent network outage leaves the viewer waiting, consider setting `ServerAliveInterval 5` and `ServerAliveCountMax 3` in the relevant SSH host block. These settings apply when the SSH connection is established. Short intervals can disconnect a slow but working link.

In the CLI’s non-desktop fallback, switching remote tabs and opening the overview require a fresh session list. If the manager cannot answer within two seconds, the viewer stays on the current tab. This can happen even when the display connection works. Retry the shortcut when the host responds.

Closing the window or detaching cancels retries. Releasing remote tabs can take up to two seconds per tab. If SSH is still down, the CLI queues failed releases. Run `n2t --host dev list` once connectivity returns to retry cleanup and check which sessions survived. A writer’s queued close or detach can save `--continue` history if its viewer lease still exists and no history for that host was written since the lease opened. Check `launch_id` in `n2t --host dev list --json` before using a reused name or ID. Use `n2t --host dev attach ID` to rejoin a surviving session. Automatic recovery never relaunches an app.

### Fixed-size sessions

Start `build/n2t-server --resize-policy fixed` to keep the session canvas at its original size for everyone. Each viewer fits the canvas into its own window, preserves its aspect ratio and centers it between any unused margins. Clicks and scrolling in the margins do not reach the app.

To fit one viewer without asking the app to resize, run `build/n2t-gui --session NAME --resize-policy fixed` for a session accessible on the direct listener. For managed sessions use `n2t attach NAME` to obtain a scoped connection. Other viewers can still change the canvas size if the server allows it. The server's default `active` policy follows the most recently focused writer that reported a size, including when focus is on a child surface. Its `min` policy uses the smallest reported width and height independently.

### Folder terminals

Press **Ctrl+Space**, then **f**, or run `n2t picker --folders`. Type to filter, use ↑/↓ to select, then press Enter. Esc cancels.

The portable profile searches `~/Documents`, `~/code`, `~/.config`, `~/Downloads` and `~`, including one level of subdirectories. An existing `cli.lua` that omits `folder_roots` also searches inside `~/uni`. Running `n2t config update` preserves that behavior. To replace the roots, set `folder_roots = {"~/code", "~/projects", "/srv/work"}` in the destination’s `cli.lua`. The SSH host expands `~` for remote sessions.

In the default desktop, each folder selection starts a separate terminal session, even when you select the same directory through a symlink. Existing shells keep their working directory and pin state. New folder terminals use the usual `term` settings. By default they are temporary locally and persistent over SSH.

**To keep shell jobs running in a temporary local folder terminal**, pin it (prefix then **p**) or detach (prefix then **d**) before closing the last viewer.

On Linux, unnamed terminal tabs show the current folder at the shell prompt and the foreground program while it runs. If the folder is unavailable, the tab shows the shell name. Use `--name` or rename the session to keep a fixed label. **Ctrl+Space**, then **c**, opens a new tab in the current shell directory on Linux. If the shell directory is unavailable, n2t falls back to the terminal’s launch directory.

### Files

Run `build/n2t files DIR` or `build/n2t --host dev files DIR`. Files reads the directory on the selected host. Move with ↑/↓ to preview the selection. Press → to expand a folder and → again to select its first child. Press ← to collapse the folder or select the parent. Enter makes a folder the new root. Alt+↑ moves the root up one level.

Use h/j/k/l like ←/↓/↑/→. Press / to fuzzy-search filenames in the expanded tree. Search ignores case. Ctrl+U clears the query. Ctrl+R reloads the directory.

### tmux settings

The [tmux profile](../contrib/tmux.lua) maps the prefix and folder roots from `tmux.conf` and `tmux-session-dispensary.sh`. It uses the default prefix and the legacy folder roots. To combine it with the [Foot profile](../contrib/foot.lua), put `prefix`, `folder_roots` and `term` in the same returned table.

The portable profile puts the managed tab strip at the top. A `cli.lua` that omits `tabs.position`, like the tmux profile, keeps it at the bottom. Tabs are numbered from one and renumber on close. The terminal supports truecolor, mouse and focus events. Hyprland manages desktop shortcuts and Neovim keeps its own mappings.

The profile does not import pane splitting, pane navigation, status formatting, vi copy mode, shell clipboard commands, fzf options or the script’s Neovim directory sync. If you run tmux inside n2t, use a different outer prefix such as `n2t --prefix C-b term` so Ctrl+Space reaches tmux.

### Colors

The default Gogh palette uses `#141617` for the background, `#d4be98` for text and `#ddc7a1` for the cursor. The active tab uses `#262522` against a `#161615` strip. Run `n2t config default` to see all 16 Base16 colors.

Set shared colors in `theme` in `~/.config/n2t/cli.lua`. Each plugin’s `colors` table overrides just the slots you specify. Omitted slots keep their existing theme defaults. Colors accept six RGB or eight RGBA hex digits with an optional `#`.

You can define a palette directly in `cli.lua`. To reuse a separate module, replace the local table with the commented `require` line. The CLI and standalone GUI search the config directory first.

```lua
local c = { base00 = "#141617", base05 = "d4be98", base0d = "#7daea3" }
-- local c = require("palette")
return {
    theme = c,
    tabs = { pin = "•", colors = { pin = c.base05, indicator = c.base0d } },
    term = { colors = { cursor = c.base05 } },
    picker = { colors = { selected_bg = c.base0d, selected_fg = c.base00 } },
    gui = { colors = { status_bg = c.base00 } },
}
```

Use `base00` through `base0f` to change related colors together, including the terminal ANSI palette. Missing entries keep their Gogh defaults. Within `theme`, the semantic keys `bg`, `fg`, `cursor`, `border`, `accent`, `selection`, `status_bg`, `status_fg`, `tab_bg`, `tab_active`, `tab_inactive`, `tab_fg` and `tab_pin` take precedence over Base16 values.

| Plugin table | Supported keys |
| --- | --- |
| `tabs.colors` | `bg`, `active_bg`, `inactive_bg`, `fg`, `inactive_fg`, `indicator`, `border`, `pin`, `readonly_badge` |
| `term.colors` | `bg`, `fg`, `cursor`, `selection_bg`, `selection_fg`, `palette` |
| `picker.colors` | `bg`, `fg`, `muted`, `selected_bg`, `selected_fg`, `accent`, `cursor`, `pin`, `status_bg` |
| `gui.colors` | `bg`, `fg`, `accent`, `status_bg`, `status_fg`, `readonly_badge` |

`tabs.pin` sets the marker for persistent tabs and `tabs.colors.pin` sets its color. Omit `tabs.pin` or set it to `nil` for `◆`. Set it to `""` to remove both the marker and its gap. The marker accepts up to 16 bytes of UTF-8 and displays the first four graphemes.

`term.colors.palette` takes all 16 ANSI colors in order, either as a Lua array indexed 1 through 16 or with explicit keys `[0]` through `[15]`. The terminal uses RGB for its base colors, cursor and ANSI palette. Each selection color falls back to its half of `term.selection` (`"RRGGBB/RRGGBB"`, foreground first). With only one color set and no `term.selection`, the other uses the terminal foreground or `theme.selection`. With neither configured, the usual translucent highlight remains.

The viewer and Connect use the local profile. After editing an imported module such as `palette.lua`, run [`n2t config reload`](#reloading-the-configuration) on the destination host. You can leave `cli.lua` untouched.

### Terminal settings

The native interface uses the `term` profile for text throughout the window, including Neovim, tabs, dialogs, All, Running and Live Overview. The local viewer defaults to 29 px. With `font_path` unset, it tries `/usr/share/fonts/TTF/IosevkaNerdFontMono-Regular.ttf`, then Fontconfig’s `monospace` match when available, then common font paths for DejaVu Sans Mono, Adwaita Mono, IBM Plex Mono and Liberation Mono, in that order.

Set `term.font_path` to a local font file or a Fontconfig family name and `term.font_size` to the size in pixels. The viewer measures the font to determine cell width and height unless you override them with `cell_w` and `cell_h`. The [shared grid](../plugins/imgui/n2t_grid.h) also sizes app controls. Web pages, document pixels, images and drawing canvases keep their own scale.

[This sample profile](../contrib/foot.lua) maps Foot’s Iosevka NFM and Gogh settings to the `term` table in `~/.config/n2t/cli.lua`. Merge the table into an existing config or copy the sample if you have none. The font path is local to the viewer. For a configured `-Regular.ttf` or `-Regular.otf` file, the viewer looks for matching `-Bold`, `-Italic` and `-BoldItalic` files alongside it. It can also find matching faces through Fontconfig and synthesize missing styles. The sample rounds 22 pt at 96 DPI to 29 pixels. For automatic measurement, omit both `cell_w` and `cell_h`.

Set `term.shell` to an executable path. An explicit `--shell` wins. With neither set, the terminal uses `$SHELL`, then `/bin/sh`. Set `term.cursor_style` to `"block"` (default), `"beam"` or `"underline"` and `term.cursor_blink` to `true` or `false`. The older name `"bar"` still works for a beam. Programs can override the shape while running.

`term.padding` sets the margin in pixels on all four sides of the terminal grid. It defaults to `0`. New terminals fit whole cells inside the margin and reduce it if necessary to keep one cell visible.

New terminals use the configured grid, scrollback limit (zero disables history) and selection colors (foreground/background). Explicit terminal or Neovim cell flags override the grid for that app. The viewer controls the font and hides the pointer while typing when `hide_mouse` is enabled. New windows read the current profile. Removing a font or pointer setting restores its default in new windows. Running apps keep their cell dimensions on reattach. After a grid change, start new sessions to match the new window.

**Inline images.** Programs can send static RGB, RGBA and PNG images with the Kitty graphics protocol. Choose direct transfer (`t=d`) so the image bytes travel through the PTY, including over SSH. File paths, temporary files and shared memory are disabled. Inline images require raster tile support. Image storage and the RGBA viewport each have a 16 MiB limit. If the terminal exceeds 4,194,304 pixels, shrink the window or use `n2t image FILE`.

The renderer considers up to 4,096 image placements per frame. It gives topmost placements priority and skips any that exceed the remaining 16,777,216-pixel budget. Overlapping pixels count once per placement. An image above text hides a glyph only when opaque pixels cover the entire cell. In partially covered cells, the glyph appears on top of the image.

With Kitty’s `kitten` installed, run `kitten icat image.png`. Use `kitten icat --fit=both image.png` to fit a tall image in the window. If detection fails, try `kitten icat --transfer-mode=stream image.png`. Use `kitten icat --clear` for ordinary images. For Unicode placeholders, `kitten icat --clear-all` also removes images from scrollback.

To check a newly launched terminal without installing Kitten, run this command. It draws four colored squares.

```sh
printf '\033_Ga=T,f=24,s=2,v=2,c=16,r=6,q=2;/wAAAP8AAAD///8A\033\\\n'
```

Drag with the left mouse button to select text, double-click a word or triple-click a logical line, including wrapped rows. The highlight stays after release. Click once to clear it without changing the clipboard. If an app captures the mouse, hold **Shift** to select text or scroll terminal history with the wheel.

New terminals copy selected text on release by default (`term.copy_on_select = true`). Set it to `false` on the destination to disable automatic copying. Launch with `n2t term --copy-on-select` or `n2t term --no-copy-on-select` to override that setting for one session. **Ctrl+Shift+C** and **Super+C** copy the selection even when automatic copying is off. **Ctrl+C** still interrupts the foreground job.

Hold **Shift** and press **PageUp** or **PageDown** to scroll a page, **Up** or **Down** to scroll a line, **Home** to reach the oldest retained line or **End** to return to live output. Typing or pasting also returns to live output.

A focused, writable viewer syncs plain text with the session clipboard, including over SSH. A terminal program can copy text to your local clipboard with OSC 52. Read-only viewers cannot access the session clipboard.

When several writers focus the same surface, an app copy updates the session clipboard without automatically replacing anyone’s local clipboard. The app supplies no viewer ID. If focus changes while a copy is in progress, the sole focused writer at delivery can receive it.

Press **Ctrl+Shift+V** in a focused, writable terminal to paste once. The viewer rejects empty, malformed or NUL-containing UTF-8 and text too large for one input message. Changing focus, target surface, modal dialog or viewer cancels a pending paste. Key repeat cannot paste again. IME composition stays separate and the terminal honors bracketed paste mode.

### Neovim yanks

Use the optional [Neovim snippet](../contrib/nvim-yank.lua) only in trusted n2t terminals. It sends plain interactive yanks and explicit `"+` yanks through OSC 52 to the session clipboard, including linewise and blockwise selections. The sole focused writer at delivery can receive the text, even over SSH. The snippet does not broadcast to viewers.

In a Lua mapping, `vim.cmd('normal! yy')` can write to the Neovim host’s Wayland clipboard because Neovim may delay the clipboard write until after `TextYankPost`. Use `vim.cmd('normal! "+yy')` in the mapping to send the line through OSC 52.

With `unnamedplus`, `p` and `P` read the Wayland clipboard on the host running Neovim. Deletes such as `dd` still write there. Neovim warns if `wl-copy` fails. If the viewer shares that clipboard, a yank can reach it through the viewer. If the clipboards are separate, as they often are over SSH, `p` can paste older host text. Use `"0p` to paste the last plain yank directly from register 0.

On the host running Neovim, install `wl-copy` and `wl-paste` and use Neovim with built-in OSC 52 support. Load the file immediately after setting `vim.o.clipboard = "unnamedplus"`, before the clipboard provider initializes. Adjust the checkout path in `init.lua`.

```lua
dofile("/path/to/n2t/contrib/nvim-yank.lua")
```

The snippet requires `N2T_SURFACE_ID` and `WAYLAND_DISPLAY` and leaves an existing `vim.g.clipboard` provider alone.

### Interactive updates

`n2t-term` honors DEC Private Mode 2026 synchronized output. An app can bracket a redraw with `ESC[?2026h` and `ESC[?2026l`. A 32 ms safety timeout releases pending output if the reset is late. The terminal tries to flush each committed frame immediately without blocking.

SDL merges adjacent undecorated blank cells with the same opaque background into one fill. After input, the native viewer waits up to 1 ms for socket readiness only when no frame is ready to present. The Wayland bridge can send the next damaged foreground frame after input ahead of its usual schedule.

### Building text controls

For C plugins, [`n2t_ui.h`](../plugins/imgui/n2t_ui.h) exposes immediate-mode widgets linked through `libn2t.a`. Pass zero for both cell dimensions to `n2t_ui_init` to use the launch profile. For custom layouts, read `n2t_grid_env()` once at startup, use the same grid for drawing and hit testing, and emit labels with `n2t_grid_text`. The renderer chooses the font size. [UI tests](../tests/test_ui.c) show the input and drawing sequence.

## Packaging

See [Android releases](android-releases.md) for Google Play internal testing,
upload signing and local APKs.

The [release workflow](https://github.com/hugoocoto/n2t/blob/main/.github/workflows/release.yml) builds n2t on each push to `main` for the rolling `nightly` tag and reuses unchanged archives. It stages archives by SHA-256 before uploading the launcher and retains the previous launcher's archives until the next publication attempt. GitHub Actions keeps `nightly` marked as Latest. Release Please opens a version PR based on Conventional Commits. Squash-merging it creates a versioned release. The workflow repackages the launcher with that tag so its downloads stay pinned to the version.

Review [the input list](../tools/dist.sh)
and [installation check](../tests/test_m7_3_install.sh) before packaging.
Pause edits and generators, then inspect all selected paths for omissions and
private files. Globs can include ignored and untracked files.

Both source archives record the Ghostty commit from `HEAD:thirdparty/ghostty`
in `thirdparty/ghostty.revision`. When you run `make package` from an extracted
archive, it reads that file without requiring Git or a Ghostty checkout.

- **Executable source ZIP (`n2t`) and plain source ZIP (`n2t-source.zip`).**
  With Info-ZIP installed, `make package` creates or replaces `n2t`,
  `n2t.sha256`, `n2t-source.zip`, and `n2t-source.zip.sha256` in Make's working
  directory (after any `-C` option). Use `make package BUILD_DIR=build/candidate`
  to write all four files under `build/candidate/`.
  Without `N2T_BINARY_DIR`, the launcher always uses source.
  - The source path builds once in `${XDG_CACHE_HOME:-$HOME/.cache}/n2t/<sha256>/`.
    The hash covers the source and any bundled files. Use `./n2t --headless`
    or `N2T_HEADLESS=1` for the core and terminal in a separate `<sha256>-term/`
    cache. Android and Termux select this automatically.
  - The launcher tries the matching bundle, then installed prefixes including
    `$PREFIX` and the one reported by `pkg-config`. It skips incompatible
    libraries and falls back to Git and Zig to build the pinned revision.
    Set `GHOSTTY=/path/to/ghostty-vt` to select a compatible prefix explicitly.
  - `unzip n2t` extracts `n2t-source/` and any bundled files under `ghostty/`.
    `n2t-source.zip` always contains just the source tree. Both ZIPs omit
    Ghostty source and the paper.
- **Full tarball.** Use the clean pinned Ghostty checkout. Run `make docs`
  and copy the verified `build/docs/n2t-paper.pdf` to `docs/paper/` and
  `build/docs/n2t-protocol.pdf` to `docs/rfc/`. Run `make dist` with GNU tar and gzip. It writes
  `n2t-snapshot.tar.gz` and its `.sha256` file under `build/dist/` without
  overwriting either. Verify with `(cd build/dist && sha256sum -c n2t-snapshot.tar.gz.sha256)`.
  Extract into a fresh directory and build from `n2t-snapshot/`. For a second
  capture, set a fresh `DIST_DIR` and compare the tarballs with `cmp`.

Keep archives and checksums together outside the build tree. Preserve
`LICENSE`, `LICENSE.LGPL`, `LICENSING.md`, [vendored notices](../thirdparty/README.md) and applicable
dependency licenses when redistributing. See [private installations](#private-installations)
for the runtime layout.

### Bundling Ghostty

The [release workflow](https://github.com/hugoocoto/n2t/blob/main/.github/workflows/release.yml) builds Ghostty headers,
shared libraries and notices once per pinned `thirdparty/ghostty` commit.
It publishes `ghostty-vt.tar.gz` under `ghostty-vt-<full-sha>`. Later runs verify
the archive’s SHA-256 and reuse it for nightly and versioned launchers.

Plain `make package` leaves the launcher source-only. To bundle one target in
`build/candidate/` on x86-64 Linux, run these commands from the root of a
recursive checkout with Bash, Python 3 and curl. The helper downloads Zig and
verifies its SHA-256 using Ghostty's `flatpak/dependencies.yml`.

```sh
work=$(mktemp -d) &&
payload="$work/payload" &&
tools/fetch-ghostty-zig.sh "$work/zig" &&
PATH="$work/zig:$PATH" tools/build-ghostty.sh "$payload" linux-x86_64-gnu &&
python3 tools/ghostty-notices.py "$work/zig" > "$payload/NOTICE-ghostty.txt" &&
N2T_GHOSTTY_BUNDLE="$payload" make package BUILD_DIR=build/candidate
```

### Optional Linux H.264 replay

The base build and source fallback need no FFmpeg or x264. On Linux, use [`n2t install video`](../video/README.md#install-from-a-release) with the release launcher on both the viewer and SSH server. From a checkout, run `make n2t-video` on each host. The server and SDL viewer look for a sibling helper first. Release builds also check the launcher cache if the sibling is absent. Video requires negotiated `H264`, `REMOTE_REPLAY` and `RASTER_TILE`. Older peers keep ordinary replay. Each end independently tries NVIDIA, VA-API and then software.

Private video-enabled archives bundle the helper and codec libraries. No separate FFmpeg command, CUDA toolkit or matching GPU vendor is required. The server needs a working encoder and the viewer needs a decoder. An NVIDIA driver with NVENC on the server can pair with an Intel VA-API driver on the viewer, for example. Software operation needs neither GPU. For exact replay only, leave at least one end without a bundled or installed helper.

When SDL advertises native support for the decoded NV12 or IYUV format, the viewer uploads BT.601 and BT.709 frames in limited or full range for renderer color conversion. An unspecified matrix defaults to BT.601. An unspecified range defaults to limited, except for YUVJ420P, which defaults to full. Hardware decode still downloads pixels to CPU memory. Other formats, unsupported renderers and older helpers keep the RGBA path. Exact repairs always restore RGBA.

For a native build, check `pkg-config --exists libavcodec libavutil libswscale` before building the helper. A successful driver query alone does not establish codec support. Run `make bench-video-helper` to see which backend actually encoded and decoded on this host. Run [`make calibrate-video`](remote-game-benchmark.md#calibrate-the-viewer-decoder) on the viewer to compare decode, texture upload and presentation on the same capture. See [production measurements](remote-game-benchmark.md#two-host-production-h264-measurement) for testing a pair of machines. A source fallback on an older glibc host omits the helper unless you build it separately.

For the visible active writer, the server samples 256 RGB positions on an opaque raster. Video can start after three broad updates (at least 96 changed samples each) or four sustained partial updates (at least 24 each), with gaps under 350 ms. The last two qualifying producer updates must each encounter unfinished exact replay, a full credit or server window, or at least 256 KiB queued with a commit outstanding. Refills do not count. The `age` field in `n2t-select` is diagnostic only. A long round trip alone keeps replay lossless.

Motion can look lossy. One video commit may await acknowledgment while updates coalesce. P frames reference the last acknowledged video frame. Driver startup can take up to one second each for encoding and acknowledging an independent frame while motion continues. Predicted frames and idle motion retain a 350 ms timeout. On failure or exit, full exact repair precedes deltas even on a paused surface. Credit and transfer can delay completion. After a decode failure, the server waits for the exact repair ACK and at least three seconds from failure. Only fresh qualifying updates can trigger one IDR retry per view. A second failure keeps that view lossless. See the [matched local comparisons](remote-game-benchmark.md#production-gui-at-the-remote-game-input-cadence).

### Packaging a precompiled app

For an offline single-file Linux build with optional H.264, see the [video packaging instructions](../video/README.md). Set `N2T_VIDEO=1` when staging private archives. Rebuild both archives and the launcher together. The highest glibc requirement across staged binaries and libraries sets their shared minimum and can exceed the table above. GPU drivers still come from the host.

In a fresh private copy of the checkout, use the [Debian build environment](https://github.com/hugoocoto/n2t/blob/main/.github/build-linux.sh) for the target architecture. A newer build host can introduce dependencies above the launcher’s ABI minimum. Set `payload` to the absolute path of the extracted pinned Ghostty archive containing the native target and `NOTICE-ghostty.txt`. On x86-64, you can reuse `payload` from the previous example. Use Bash, Info-ZIP, GNU tar, gzip, binutils, patchelf and the [desktop and Iroh build dependencies](#building-from-source). The packager requires a dynamically linked `n2t-iroh`. On musl, use `RUSTFLAGS="-C target-feature=-crt-static"` when building it.

```sh
(
  set -e
  id=linux-$(uname -m)-gnu
  test -s "${payload:?Set payload to the extracted Ghostty directory}/$id/lib/libghostty-vt.so"
  export GHOSTTY="$payload/$id"
  make -j3 programs IROH=1
  export N2T_BINARY_DIR="$PWD/build/candidate"
  bash tools/package-binaries.sh "$id" "$N2T_BINARY_DIR"
  N2T_GHOSTTY_BUNDLE="$payload" N2T_BINARY_TAG=nightly make package BUILD_DIR=build/candidate
  cd build/candidate
  sha256sum -c n2t.sha256
  sha256sum -c n2t-source.zip.sha256
)
```

The two tarballs stay beside the launcher in `build/candidate/` for offline use. At packaging time, `N2T_BINARY_DIR` must be an absolute directory containing complete app/runtime pairs. `N2T_BINARY_TAG` defaults to `nightly`. Set it to the exact release tag for a versioned launcher.

## Development and verification

The C++17 CLI uses the [client API](../libn2t/n2t_client.h) for destination session management. Independent apps can use the same API to produce surfaces. The executable finds its helpers beside itself. Deploy `n2t_config.lua` alongside it on each host. Optional trusted settings still come from `n2t/cli.lua` under the user's configuration directory.

`make programs` builds the [counter demo](../examples/demo/demo_c.c) and [layout example](../examples/layout/main.c) outside the default catalog. To try either through the CLI, copy its binary (`build/n2t-demo` or `build/n2t-layout`) and matching `.n2t.json` from the example directory into your user plugin directory. Layout takes a specification with surface IDs from the same session.

The [wire schema](../protocol/n2t.json) generates C, Lua and Zig bindings. `make gen` needs Lua 5.3 or later and jq. Use `tools/n2t-gen --lang lua protocol/n2t.json --check` to check a single binding without writing. The [Lua demo](../examples/demo/demo_lua.lua) accepts `--connect unix:///path` or `--connect tcp://host:port` and an optional `--session ID`. Its blocking client requires LuaSocket with Unix socket support. Record codecs use only Lua's standard library. See [the binding tests](../tests/test_bindings.lua) for examples.

| Command | Coverage |
| --- | --- |
| `make test` | Native unit suites, desktop commands and CLI policy tests |
| `make test-clean` | Simulate cleanup and check that the build root and `dist` are excluded |
| `make test-gen` | Generated files, invalid schemas, Lua framing and Zig round trips |
| `protocol/tests/check.sh build` | Protocol interoperability, compatibility and invalid frames |
| `tests/test_m1_3_discovery.sh` | Local and SSH discovery |
| `tests/test_m2_split.sh` | Headless server and separate viewer |
| `tests/test_m6_2_external.sh` | External app, picker and viewer |
| `tests/test_m7_3_install.sh` | Relocated headless and desktop installations |
| `make smoke` | Live plugins and terminal recovery with LuaSocket, Typst and optional Neovim |
| `make smoke-cli smoke-continue` | Process lifetime, persistence, reconnect and history |
| `make smoke-picker smoke-tabs smoke-readonly smoke-terminal` | Interactive viewer behavior under Xvfb |
| `make smoke-multiview` | Two writers and a read-only viewer share a named terminal under Xvfb |
| `make smoke-tabs-wayland smoke-terminal-wayland smoke-viewer-close` | Nested Qt Wayland compositor and viewer loss |
| `make smoke-ssh-cli smoke-bridge` | Local OpenSSH over pipes and bridge replay |
| `make smoke-connect` | SSH connection workflow under Xvfb |
| `make smoke-ssh-loss` | OpenSSH recovery after 100% loopback loss. Needs Linux user, mount and network namespaces, subordinate UID/GID mappings (`unshare --map-auto`), `setpriv`, iproute2 and netem |
| `make smoke-network-loss` | TCP replay with 0% and 1% loopback loss |
| `make smoke-hyprland` | Headless Hyprland |
| `make smoke-web` | Sandboxed CEF with a loopback page |
| `make benchmarks test-bench-native` | [Native workloads](../tools/bench/README.md) and archived results |

Pass `BUILD_DIR` and `TEST_DIR` on the Make command line for a private build. Use the same overrides for cleanup. `make clean` removes listed outputs, including generated subdirectories, and leaves `build/dist` in place. See [Packaging](#packaging) before creating an archive.

The `smoke-tabs`, `smoke-picker`, `smoke-ssh-cli` and `smoke-viewer-close` fixtures still match legacy window titles and need Protocol 1.2 updates.

The desktop smoke runner needs X11 and Xtst development files and Xvfb. Wayland checks use Qt 6 QML and Qt Wayland Compositor. The SSH fixture uses local OpenSSH client and server binaries with temporary keys. The benchmark build also needs OpenSSL libcrypto and zlib development files. The codec comparison uses pdftoppm and ImageMagick.


## License

The core and official apps use [GPLv3](../LICENSE). The plugin SDK uses
[LGPL-3.0-only](../LICENSE.LGPL). Before distributing a plugin linked with
`libn2t.a`, see [SDK scope and relinking requirements](../LICENSING.md).
