# n2t-gui in the browser

This page covers the current browser viewer. The [target viewer contract](../../docs/product.md#who-does-what) puts desktop composition and command routing on the destination host. A browser viewer should then receive the same picker, shortcuts and independent desktop as a native viewer through the public protocol. The existing surface rendering tests alone do not verify that future behavior.

The browser binary requires **emcc** from an activated Emscripten SDK. The
desktop executable and WebSocket stub do not produce WASM.

## Build

Run the following from the repository root. Set `WASM_PREFIX` to an installation
of static **wasm32 Emscripten** builds of SDL3, SDL3_ttf, LZ4, Zstandard and
their dependencies, including the corresponding pkg-config files. Use a
single-threaded build with WebGL 2 support. Set `FONT` to a monospace TTF
you can distribute with the client. The browser uses the bundled utf8proc tables
for text layout and relies on this one font for glyph coverage.

```sh
export WASM_PREFIX="$HOME/wasm"
export FONT=/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf
make wasm
```

The local Chromium smoke check used Emscripten 7.0.5, SDL 3.2.28, SDL_ttf
3.2.2 with vendored FreeType 2.14.1, LZ4 1.10.0 and Zstandard 1.5.7.
SDL_ttf had HarfBuzz and PlutoSVG disabled. The test font was IBM Plex Mono Regular.

The adapter provides the viewer calls used by the SDL loop in place of
`libn2t/n2t_client.c`. It negotiates capabilities asynchronously and sends
one protocol frame per binary WebSocket message. It rejects text, incomplete
frames and extra bytes in incoming messages. The renderer links shared
memory cleanup code, but the browser never advertises FD passing or SHM.

## Run locally

Start the server and the static host in separate terminals.

```sh
n2t-server --ws-bind 127.0.0.1 --ws-port 7421
```

```sh
php -S 127.0.0.1:8080 -t build/wasm
```

Open [the viewer](http://127.0.0.1:8080/?ws=ws://localhost:7421&surface=0&readonly=0).
Start a plugin on the same server to create a session. Surface `0` follows
the first session's root. Set `surface` to a decimal surface ID to select it,
or set `readonly=1` for spectator mode. Reload to reconnect.

Serve `index.html`, `n2t-gui.js`, `n2t-gui.wasm`, `n2t-gui.data`,
`LICENSE`, `LICENSE.LGPL`, `LICENSING.md` and
`utf8proc-LICENSE.md` together over HTTP. Use a trusted endpoint. For HTTPS hosting, supply a `wss://`
URL through a TLS-terminating proxy. URL-encode the endpoint if it has its
own query string. Clipboard access depends on browser permissions and user
interaction.
