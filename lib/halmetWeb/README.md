# lib/halmetWeb

Halmet-owned web UI extensions. The core web files (`web/index.js`,
`web/index.html`) stay untouched; everything here hooks into the existing web
build.

## Structure

- `web/ble-transport.js` - pure BLE plumbing: device connection, the 3-byte
  request/response framing used by `halmetBleApitask`, a serialised request
  queue and envelope decoding. Exposed as `window.halmetBle`, reusable by the
  standalone hosted frontend later.
- `web/ble-adapter.js` - intercepts `window.fetch` to route `/api/*` through
  BLE when connected, DOM-injects the "Connect BLE" button, holds the initial
  `api/capabilities` request until BLE connects (so the config form builds
  once with the board's real capabilities), and keeps the "connected"
  indicator honest until a real status answer arrives.

## Build integration

Both files are appended to the `custom_js` list in
`lib/halmettask/platformio.ini` (halmet environment), so they are concatenated
into the web bundle after the core files - exactly like the halmet dashboard
files. They run before the window `load` event, which is when the core UI
fires its first config request, so the fetch patch is always in place in time.
The `platformio.ini` here is picked up by the `lib/halmet*/platformio.ini`
extra_configs glob.

## Dev workflow

Use the Node dev server (`halmet-dev-server.js` in this directory - no Python,
no npm dependencies; all halmet web tooling lives under `lib/halmetWeb`):

    cd lib/halmetWeb && npm run dev                 # BLE mode on port 4174
    cd lib/halmetWeb && npm run dev -- 192.168.1.5  # + HTTP/WS proxy to board
    npm run dev --prefix lib/halmetWeb -- 192.168.1.5 8080

`npm test` in this directory runs the adapter smoke test
(`test/adapter-smoke.js` - mocked browser + BLE board, no hardware needed).

Then open `http://localhost:4174/` (the root URL) and click **Connect BLE**.
With a BLE-only board no proxy target is needed - all `/api/*` calls go through
Web Bluetooth once connected.

How it serves:

- `/index.js` and `/index.css` are assembled on the fly from `web/` plus the
  `custom_js`/`custom_css` lists in `lib/halmettask/platformio.ini` (the
  halmetWeb files included), so JS/CSS edits appear on browser reload with no
  build step.
- `/config.json` serves the merged `lib/generated/config.json`; when a
  `config.json` source changes it regenerates via
  `pio run -e halmet -t compiledb` (verified to run the full prebuild chain).
- Everything else falls back to `lib/generated` first, then `web/` (with gzip
  variants supported).

The old `lib/halmettask/halmet-dev.py` is superseded by this server.

## BLE N2K streaming (NAVLink)

On the BLE-only profile the board advertises one device carrying both GATT
services, so a single Web Bluetooth connection serves everything:

- `f1b7c6d0-...` API characteristic - config/status requests (above)
- `ABF0` service / `ABF2` characteristic - the NAVLink Blue stream, same PDGY
  format (`!PDGY,<pgn>,<prio>,<src>,<dst>,<timer>,<base64>\r\n`) navlinkBLE
  apps use, so third-party apps keep working unchanged. The device is named
  `NAVLinkBlue-XXXX` (MAC-derived).

Firmware: `halmetNavlinkBLEtask` attaches its service to the API task's
NimBLE server (`halmetBleApiGetServer()` / `halmetBleApiAddConnListener()`)
instead of creating its own - the ESP32 allows a single BLE server. The
stream channel enables/disables with the connection count, and advertising
carries both service UUIDs.

Web: `ble-transport.js` subscribes to ABF2 notifications and reassembles the
CRLF-terminated PDGY lines. The stack is PDGY-native end to end: canboatjs
decodes `!PDGY` lines directly (`FromPgn.parseString`) and `toPgn` encodes
switch-control messages back to payload bytes, so `ble-stream-bridge.js` is
a pass-through hub with no format translation. The WebSocket path and the
Actisense intermediate format were removed from the web code; the navlink
stream delivers everything while connected (no subscription control needed).

## Rebase notes

No core files are modified, so upstream web changes merge cleanly. The
coupling points to check after an upstream rebase:

- the fetch API shape used by `getJson`/`getText` in `web/index.js`
- the `/api/*` endpoint list in `ble-adapter.js` (mirrors `createApiRequest`
  in `src/main.cpp`)
- the BLE framing (mirrors `lib/halmetBleApitask/GwHalmetBleApiTask.cpp`)