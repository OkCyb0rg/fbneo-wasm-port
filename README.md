# FBNeo WASM Port

This is a standalone WebAssembly FBNeo port. The browser shell here is intentionally small: it loads the WASM module, lets you add local ROM and support zip files, centers the emulator on the page, and keeps the exported development tools in the in-game HUD.

The port is based on the FBNeo source tree included in `fbneo/`.

No ROMs or BIOS files are included.

## Run locally

Serve the directory over HTTP. Opening `index.html` directly from disk will usually fail because browsers restrict ES module and WASM loading from `file://`.

```sh
cd fbneo-wasm-port
python3 -m http.server 8080
```

Then open `http://localhost:8080`.

Use **Add ROM** for a game zip. The loader detects renamed zips by comparing the zip contents against the generated FBNeo driver index, so the zip does not have to be named after the driver. Use **Add Support ZIP** for BIOS files such as `neogeo.zip`, parent sets such as `1944.zip`, or any other support zips before loading games that need them. Selecting support zips replaces the previous support set, so select every required support zip together.

## Controls

P1 uses arrow keys for movement, `Z X C V B N` for buttons, `1` for Start, and `5` for Coin.

P2 uses `I K J L` for movement, `T Y U G H ;` for buttons, `2` for Start, and `6` for Coin.

The HUD exposes frame stepping, coin/start pulses, service/test/reset pulses, memory peek/poke, save state, load state, upload state, and download state. The active WASM module is also available in the console as `window.fw`, with helper methods on `window.fbneoWasm`.

## Build

The WebAssembly wrapper lives in `fbneo/src/wasm/fw_main.cpp`, and the Emscripten build is in `fbneo/makefile.wasm`.

```sh
cd fbneo-wasm-port/fbneo
source /path/to/emsdk/emsdk_env.sh
make -f makefile.wasm -j$(sysctl -n hw.ncpu)
```

The build emits `fbneo-wasm.js` and `fbneo-wasm.wasm` in the repository root.

## Layout

- `index.html`, `styles.css`, and `app.js`: the standalone browser shell.
- `audio-worklet.js`: the simple audio ring buffer used by the browser shell.
- `driver-index.js`: generated ROM fingerprints used to identify renamed zips.
- `fbneo-wasm.js` and `fbneo-wasm.wasm`: current compiled WebAssembly artifacts.
- `fbneo/`: FBNeo source plus the WASM wrapper and build file.
- `tools/build-driver-index.mjs`: regenerates `driver-index.js` from the copied FBNeo source.

## License Notes

FBNeo has its own license and redistribution requirements. Keep `fbneo/LICENSE.md` and `fbneo/src/license.txt` with the source, publish any source changes you make, and do not distribute ROM or BIOS images unless you have the legal right to do so.
