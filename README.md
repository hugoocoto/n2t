# n2t

n2t puts terminals, Wayland/X11 apps and games in shareable tabs on Linux, locally or over SSH. Start a build on your desktop, detach, then check its progress from your laptop in the same shell.

**Pre-alpha.** Pinned tabs stay live while the host, server and apps keep running. A reboot ends them.

## Quick start

On a Linux desktop, open a terminal in a writable directory. You'll need `curl`, `sha256sum`, `tar` and `gzip`. This creates a fresh directory for the [nightly](https://github.com/hugoocoto/n2t/releases/tag/nightly) from `main`.

```sh
mkdir n2t-nightly && cd ./n2t-nightly &&
base=https://github.com/hugoocoto/n2t/releases/download/nightly &&
curl -fLO "$base/n2t" &&
curl -fLO "$base/n2t.sha256" &&
sha256sum -c n2t.sha256 &&
chmod +x n2t &&
./n2t term --name work
```

Expect `n2t: OK`, then a window with a pinned terminal named **work**. The launcher downloads and verifies a matching app and runtime. If unavailable, it tries a [source build](docs/guide.md#building-from-source). If the checksum fails, stop and download both files again.

1. In **work**, run `echo hello`. Press **Ctrl+Space**, release, then press **d** to detach. Leave the shell running.
2. In your original terminal, still in `n2t-nightly`, reattach with

```sh
./n2t attach work
```

You should see `hello` above the prompt. Run `./n2t` without arguments to browse apps and sessions in the picker.

[![n2t demo showing a terminal, PDF, Helium, VLC, and Balatro in live tabs](https://raw.githubusercontent.com/hugoocoto/n2t/main/site/assets/demo.webp)](https://raw.githubusercontent.com/hugoocoto/n2t/main/site/assets/demo.mp4)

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
./n2t --headless --connect ssh://user@host --session phone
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
