# <img src="site/assets/logo.svg" alt="n2t" width="150">

[![Production LOC](https://img.shields.io/endpoint?url=https://raw.githubusercontent.com/hugoocoto/n2t/loc-stats/loc-prod.json)](https://github.com/hugoocoto/n2t/blob/loc-stats/loc.md)
[![Total LOC](https://img.shields.io/endpoint?url=https://raw.githubusercontent.com/hugoocoto/n2t/loc-stats/loc-total.json)](https://github.com/hugoocoto/n2t/blob/loc-stats/loc.md)

**Pick up where you left off.**

n2t keeps terminals, browsers and Linux GUI apps together in one native workspace. Start a build on your desktop, detach, then reconnect over SSH from your laptop or check the same shell from your phone with `n2t-tui`.

[![Watch two terminals, Firefox, a video and Balatro in one take (37.8 s, 1080p60).](https://raw.githubusercontent.com/hugoocoto/n2t/main/site/assets/demo.webp)](https://raw.githubusercontent.com/hugoocoto/n2t/main/site/assets/demo.mp4)

## Quick start

On a Linux desktop, run this in an empty directory to [verify the launcher](docs/guide.md#quick-start) and open the [nightly](https://github.com/hugoocoto/n2t/releases/tag/nightly) app and session picker.

```sh
nightly=https://github.com/hugoocoto/n2t/releases/download/nightly
curl -fLO "$nightly/n2t" &&
  curl -fLO "$nightly/n2t.sha256" &&
  sha256sum -c n2t.sha256 &&
  chmod +x n2t && ./n2t
```

The launcher checks the app and runtime automatically and falls back to a [source build](docs/guide.md#building-from-source) if needed.

- **Fast.** Terminals send drawing commands over SSH. Press `Ctrl+Space`, then `o`, to switch tabs in Live Overview.
- **Native.** Run Wayland and X11 apps beside your shell. Use `n2t --viewer tui` for terminal sessions in Termux.
- **Customizable.** Configure each plugin in Lua, track jobs with OSC 7501 badges and automate terminal checks with `n2t capture` and `n2t wait`.

**Pre-alpha.** Pinned tabs stay live while the host, server and apps keep running. A reboot ends them.

## Docs

[Guide](docs/guide.md) · [Linux builds and offline setup](docs/guide.md#linux-builds) · [Termux and headless](docs/guide.md#termux-and-headless-hosts) · [SSH and persistence](docs/guide.md#persistence-and-ssh) · [Report a bug](docs/guide.md#reporting-a-bug)

[Display pipelines](docs/pipelines.md) · [Technical paper](https://github.com/hugoocoto/n2t/blob/main/docs/paper/n2t-paper.pdf) · [Protocol RFC](https://github.com/hugoocoto/n2t/blob/main/docs/rfc/n2t-protocol.pdf) · [Roadmap](https://github.com/hugoocoto/n2t/blob/main/ROADMAP.md) · [Contributing](CONTRIBUTING.md)

## Remote commands

Use `./n2t` for the downloaded launcher and `n2t` for an installation on your PATH. Replace `user@host` with your Linux SSH login. SSH must find `n2t` on the server’s noninteractive PATH. Termux can prompt for a password. `--host` needs noninteractive SSH authentication or an existing connection. See [SSH setup](docs/guide.md#ssh-connections-and-recovery).

### Phone shell

**Linux server** — start the server before connecting from your phone.

```sh
n2t server start
```

**Phone (Termux)** — follow the [Termux setup](docs/guide.md#termux-and-headless-hosts), then leave this running.

```sh
./n2t --connect user@host term --session phone
```

**Linux server (graphical desktop)** — open the shell running on your phone.

```sh
n2t attach phone
```

### Remote game

**Linux game host** — install the Wayland plugin and SuperTuxKart, then launch the game without opening a local viewer. n2t starts the server automatically.

```sh
n2t wl --name game --detach supertuxkart
```

For another Wayland game, replace `supertuxkart` with its launch command. Put `--` before the command if it takes flags.

**Linux viewer** — connect directly to the `game` session from your desktop.

```sh
n2t --host user@host attach game
```

To watch without sending input, use this instead.

```sh
n2t --host user@host attach game --read-only
```

To look up other session names, run `n2t --host user@host list`.

---

Copyright (C) 2026 Hugo Coto Flórez. The core and official apps use [GPLv3](LICENSE). The plugin SDK uses [LGPL-3.0-only](LICENSE.LGPL). See [scope and static linking](LICENSING.md).
