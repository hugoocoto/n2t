# n2t licensing

Copyright (C) 2026 Hugo Coto Flórez.

The n2t core, server, CLI, GUI, official apps and plugins, and other n2t
code outside the SDK below are licensed under GNU GPLv3 (see LICENSE).

## Binary release contents

Public binary archives include the SDL and terminal viewers (`sdl`, `tui`), `term`, `tabs`, the picker
(`default-picker`), `commands`, `board` and `image`. Linux archives also include
`wl` and `x11` when built. Development builds (`make programs`) also stage
`nvim`, `pdf`, `files` and, with CEF available, `web`. These four plugins stay
out of release archives.

The CLI uses Project Nayuki's qrcodegen under the MIT license. Its notice
is in `thirdparty/qrcodegen/LICENSE` in the source tree and
`licenses/qrcodegen.LICENSE` in binary archives.

Precompiled Linux releases include `n2t-iroh`. The runtime archive lists its
Rust dependencies in `licenses/iroh-crates.txt` and collects license and notice
files distributed with the crates in `licenses/NOTICE-iroh.txt`.

Public archives omit the prebuilt `n2t-video` helper. Run `n2t install video`
to build it locally. See video/README.md for prerequisites and private builds.

## Plugin SDK

The following n2t files are licensed under GNU LGPL version 3 only
(SPDX identifier `LGPL-3.0-only`). See LICENSE.LGPL and the GPLv3 terms
it incorporates in LICENSE.

- `libn2t/*.c` and `libn2t/*.h`
- `protocol/n2t_proto.c`, `protocol/n2t_proto.h` and `protocol/n2t.json`
- `tools/gen/c.lua`, `tools/gen/primitives.c.in` and `tools/gen/slices.h.in`
- `plugins/imgui/n2t_ui.c`, `plugins/imgui/n2t_ui.h`, `plugins/imgui/n2t_grid.h`,
  `plugins/imgui/n2t_prompt.h`, `plugins/imgui/n2t_utf8.h` and `gui/n2t_theme.h`

This includes the n2t objects in the default static library `libn2t.a`.
Third-party code, including utf8proc in that archive, retains its own
licenses and notices. See thirdparty/README.md and the individual files.
Separately licensed materials such as docs/rfc retain their stated terms.

## Distributing a statically linked plugin

You may use your own plugin license subject to LGPLv3. Under section 4,
prominently identify the SDK and its license, include both license texts
and preserve applicable notices. Allow modification of the SDK portions
and reverse engineering for debugging those modifications.

For static linking under section 4(d)(0), provide the corresponding SDK
source including changes, plugin object files or suitable source, and the
build instructions and inputs needed to relink with a modified SDK. Use
terms that permit relinking and provide installation information when
section 4(e) requires it.
