Simplified system plan
======================

1. Commit all changes so far to my fork
2. Rebase against origin – there's been a few updates since I last looked at this
3. Investigate disabling WiFi entirely, disabling the web server code and associated heap usage
4. Discover if it's possible to import the web api base / class for special handling
5. Attempt to run the api over BLE using something like NimBLE-DataPipe. Probably need to stub a few IP specific things
6. Create a separate project forked off the web server files which adds a WebBLE API layer/hook to communicate with HALMET over BLE only for all API calls
7. Plan to host the static frontend on the internet so I can open the page on my phone (can look into offline manifest/workers so it can work without reception occasionally) and connect to the board over BLE only – best of both worlds.
  This should avoid overloading the small ESP32 heap with complex web requests and allow it to be a simple API server but with no IP stack at all. I can serve a large static frontend app from the internet and read/write all my data and config over a nippy BLE connection



* Measure and then remove WiFi and the web server in a BLE-only build profile
* Keep the existing API logic transport-neutral and add a BLE transport adapter
* Use NimBLE for BLE and NimBLE-DataPipe for MTU/frame splitting
* Host the static frontend on the internet or package it in Beacio; it will communicate with HALMET over BLE
* Preserve the existing web build as a feature build profile, without requiring a project fork




Further requirements
--------------------

* Allow multiple BLE connections
* Connect to Bluetooth battery monitor
* Work on the BLE flash:
  * Need to create a halmet tool (in the BLEOTA task) for uploading via cli based on /tmp/bletest/ble_ota_test.py
  * Set up the web OTA transport
  * Explore speeding up with write-without-response – can verify happen after? with hashes?
  * BLE PIN: NimBLE pairing passkey to lock down the whole GATT surface (API + stream + OTA) — with the OLED task on the board we could even display the passkey. This is the right security layer once the web flow lands.



* I've plugged the board into power, can you try it! Any of these tools should be saved in our hamletBleOta, halmetBleApi or halmetWeb lib as appropriate (in a tasks directory), no more storing things in /tmp other than true investigations please
* Speed investigation: yes use the fasted otaStatus polling and  a hash check before boot switch
* Yes let's add a showMessage hook to show the pin during a pairing attempt (the security here is physical boat access, if someone is on board they already have access to everything)
* BTW I tried uploading the bin via the web and it gave me an error `Failed to load resource: the server responded with a status of 502 (Bad Gateway) index.js:2093  POST http://localhost:4174/api/update?_hash=aef0f37856cf50982038a1bbde53e7a5 502 (Bad Gateway)`




Architecture decisions
---------------------

- BLE is the primary transport for the small, personal HALMET deployment; WiFi is not required in this profile.
- The web server and associated embedded frontend are likely the major heap pressure. Disable both in the BLE-only build rather than trying to keep and reduce them.
- BLE has remained stable while streaming channel messages. The existing BLE NMEA/N2K task may share NimBLE infrastructure, but API and channel traffic should use separate characteristics or a clearly defined multiplexed frame format.
- NimBLE MTU may be requested with `NimBLEDevice::setMTU(256)`. Actual negotiated MTU can be lower, so all framing must remain device- and connection-safe.
- NimBLE-DataPipe already provides frame splitting. Use it for larger JSON requests and responses where practical rather than maintaining a second payload fragmentation implementation.
- JSON is acceptable for the control/API side. This is a low-rate, structured interface, while channel streaming can remain in the existing compact Actisense format.
- The implementation should not add JSON inside the core `GwApi` where possible. Add JSON at the BLE transport boundary and reuse existing `GwApi` methods and task interfaces.
- Build toggles such as `BLE_API_ENABLED`, `WS_STREAM_ENABLED`, and `WIFI_ENABLED` will keep HALMET variants in one source tree. Core code should compile without all optional transports.

Current build measurement
-------------------------

- The existing `halmet` profile uses 71,580 bytes of linked RAM and 1,729,133 bytes of flash.
- The new `halmet-ble` profile uses 63,084 bytes of linked RAM and 1,252,513 bytes of flash.
- This profile-level comparison removes 8,496 bytes of linked RAM and 476,620 bytes of flash before runtime allocation and NimBLE API additions.
- The BLE-only firmware built successfully with WiFi, MDNS, and HTTP setup guarded in `src/main.cpp`.
- Runtime measurement on the `halmet-ble` firmware is stable: current free heap is 134,184 bytes with 129,020 bytes minimum-ever-free.
- TWAI remains in RUNNING state; no reboot, panic, or watchdog recovery was observed in the initial serial window.
- This runtime result gives a useful BLE-only baseline before adding the BLE API and pairing service.
- Embedded web assets are not included in the BLE-only profile, although the HTTP library dependency still remains in this first pass because `GwApi.h` and web handler types are not yet fully transport-independent.

Transport audit findings
------------------------

- `GwRequestMessage` is already mostly transport-neutral: subclasses process on the main loop and expose `getResult()`, `getContentType()`, timeout, and queue handling.
- The web server is only an adapter that creates a `GwRequestMessage`, calls `GwRequestQueue::sendAndWait()`, and sends the returned `String`.
- The BLE API prototype can reuse the existing request classes and queue instead of duplicating status/config logic.
- `GwApi.h` itself includes `ESPAsyncWebServer.h` only for `registerRequestHandler()` and user-task HTTP handlers. Core API methods are otherwise usable from BLE tasks.
- The first transport cleanup should remove HTTP types from the core handler boundary or provide guarded overload stubs, while leaving the existing HTTP adapter intact.
- The existing NAVLink BLE task already owns NimBLE initialization and one bidirectional GATT characteristic. The API prototype should initially use a dedicated API service/characteristic to avoid mixing PDGY frame traffic with JSON requests.

Authentication decisions
------------------------

- Use BLE pairing/bonding and a passcode for write operations.
- Reuse the existing `adminPassword` config and `GwConfigHandler::checkPass()` mechanism where possible.
- Use the passcode as a user-facing pairing secret; do not log it or expose it through status structures.
- Read-only status endpoints can remain open or can require a shorter session token, while configuration and reboot/reset operations require authentication.
- Since the service is personal and range-limited, encryption/pairing is primarily for accidental access and normal protection, not internet-grade security.
- BLE should have one actively connected device for the first prototype. Tune connection limits and bond storage only after heap measurement.

Browser/device decisions
-----------------------

- Chrome on laptops has native Web Bluetooth support.
- Beacio is confirmed as a practical Safari bridge for iPhone; it allows a BLE Web API workflow inside Safari.
- The same frontend should work across native Web Bluetooth and the Beacio bridge through a small transport adapter.
- Apple native Web Bluetooth support is not required because the Beacio workflow is sufficient for this deployment.
- Host the frontend on HTTPS for browser Web Bluetooth. Cache it for offline use with a service worker/PWA if desired.
- Keep the frontend transport-independent: implement `read`, `write`, `subscribe`, and `unsubscribe` operations that are satisfied by the browser transport or Beacio bridge.

Implementation sequence
----------------------

1. Commit current work and rebase against origin.
2. Add a BLE-only build profile and disable WiFi, HTTP server, and embedded web assets.
3. Measure idle heap, connected BLE heap, and heap while streaming CAN/channel traffic.
4. Audit `GwApi`, web handlers, and status/config code for transport coupling. The HTTP adapter and BLE adapter should depend on core data; core data should not depend on HTTP types.
5. Introduce a small BLE API frame format, for example: JSON request -> DataPipe response, with operation ID, one response per request, and explicit errors.
6. Expose read-only status first. Then add config reads/writes, then subscriptions/streaming.
7. Add pairing/passcode verification before write operations.
8. Adapt or reuse the existing BLE channel as a second transport characteristic or keep a separate API characteristic with a multiplexed frame type.
9. Run the frontend against both Chrome and Beacio/iPhone and compare heap stability.
10. Only retain the web server build as an optional profile; do not create a permanent feature fork.

Open implementation questions
----------------------------

- Should API frames share the existing BLE service/characteristic or use a dedicated API service and characteristic?
- How should subscriptions be throttled and disconnected cleanly? Reuse the existing PGN subscription concept if it can be mapped to BLE messages.
- Which config items are read-only in the BLE-only build, and which writes require reboot or a WiFi-related stub?
- Can BLE pairing/bonding remain enabled while reusing the existing NAVLink BLE service, or should API pairing be isolated in a separate service?
- Does NimBLE-DataPipe support notification queues and acknowledgements sufficiently, or does it need a thin request/response layer on top?
- Scheduling decision: keep periodic hardware, display, and sensor work in the microtask loop; run the request-driven BLE API as a long-lived user task. Do not convert every microtask until each task's cadence, blocking behavior, and shared-state contract have been audited.

BLE API prototype status
------------------------

- The `halmet-ble` profile uses a dedicated `halmetBleApitask` and NimBLE-DataPipe service.
- The NAVLink channel/BLE task is excluded in `halmet-ble`; this profile uses one NimBLE server for the JSON API only.
- Service UUID: `f1b7c6d0-4e77-4d32-9a5d-6de7a1b4c801`
- Characteristic UUID: `f1b7c6d1-4e77-4d32-9a5d-6de7a1b4c801`
- Device name: `HALMET-API`
- Prototype commands use JSON frames: `{"cmd":"ping","id":"optional"}` and `{"cmd":"status","id":"optional"}`.
- Ping responds with `{"ok":true,"cmd":"ping","id":"..."}` when an ID was supplied.
- Status responds with `heap`, `heapMin`, `n2kRx`, `n2kTx`, negotiated `mtu`, and the optional request ID.
- Unknown commands return `{"ok":false,"cmd":"...","error":"unknown-command"}`.
- NimBLE-DataPipe 0.5.0 requires ArduinoJson 7.4.3. That dependency is scoped to `halmet-ble` so the standard `halmet` profile remains unchanged.
- Both the standard and BLE-only profiles build successfully. The prototype adds 56 bytes of linked RAM and 8,168 bytes of flash over the first BLE-only profile measurement.
- Runtime test passed with the board on `halmet-ble`: macOS discovered `HALMET-API` at RSSI -41, Ping returned a matching response, and Status returned `heap=139764`, `heapMin=135828`, `n2kRx=0`, `n2kTx=0`, and negotiated MTU 185.
- The standalone test page is at `tools/halmet-ble-test.html` and is served on `http://localhost:4173/halmet-ble-test.html` for Chrome/Web Bluetooth testing.
- The BLE API task now dispatches existing `GwRequestMessage` classes through `GwRequestQueue::sendAndWait()` for status, checkPass, capabilities, converterInfo, config, resetConfig, boatData, boatDataString, xdrExample, xdrUnmapped, testTime, n2kDeviceList, reset, and setConfig.
- `setConfig`, `resetConfig`, and `reset` reuse the existing time-windowed `_hash`/admin-password mechanism. The test page exposes the hash field but does not yet compute it; MD5 + pairing UI remain the next auth pass.
- The integrated dispatcher builds in both `halmet` and `halmet-ble` profiles. Live browser automation cannot reliably trigger macOS Web Bluetooth's OS chooser, so the final endpoint round-trip should be validated with a manual browser click.
Transport simplification (Dec 18)
---------------------------------

- NimBLE-DataPipe has been removed. The BLE API uses a hand-rolled 3-byte header
  framing layer (flag + 16-bit little-endian length, max 4096-byte request) with
  MTU-sized chunked indications and a FreeRTOS event loop. This answers the open
  DataPipe question above: a thin request/response layer was built instead.
- Config is no longer paged over BLE. The framing carries payloads up to 65,532
  bytes, so the BLE "config" command returns the same full JSON as HTTP
  /api/config (ConfigRequest -> config.toJson()). The core paging changes
  (GWConfig::toJsonPage, ConfigRequest offset/limit) have been reverted so core
  files stay untouched and rebases against upstream stay clean.
- The BLE task is a pure transport: every command is dispatched through
  GwApi::createApiRequest(), the same factory the HTTP registerMainHandler
  lambdas use. Generic arg1/arg2/argValue JSON fields pass through, so any route
  added to the core createApiRequest() factory is automatically available over
  BLE with no firmware changes. Friendly aliases (hash, mapping, time, value,
  values) remain for existing clients.

halmetWeb library (Dec 18)
--------------------------

- Web-side BLE support now lives in lib/halmetWeb (halmet-owned):
  ble-transport.js exposes window.halmetBle (connection, 3-byte framing,
  serialised request queue, envelope decoding) and ble-adapter.js intercepts
  window.fetch to route /api/* over BLE, DOM-injects the Connect BLE button,
  and corrects the connected indicator.
- Both files are appended to the custom_js list in
  lib/halmettask/platformio.ini and concatenated into the web bundle after the
  core files. web/index.js and web/index.html are back to pristine core state -
  the earlier in-place adapter edits were reverted.
- The adapter holds the initial api/capabilities request until BLE connects (on
  a BLE-only setup the HTTP probe fails within ~1.2s), so the config form
  builds once with the board's real capabilities. All halmet task config items
  are capability-gated ("halmet": "true") for consistent visibility.
- Dev workflow: `npm run dev` from lib/halmetWeb (halmet-dev-server.js there,
  Node-only, no deps; `npm test` runs the adapter smoke test).
  It assembles the bundle on the fly from web/ + custom_js (halmetWeb
  included), serves the merged config.json with auto-regeneration via
  `pio -t compiledb`, and optionally proxies /api + /ws to a board IP. Open
  the root URL. The old python halmet-dev.py is superseded; a plain
  python http.server cannot load the custom_js bundle at all.
- Next frontend step per plan item 7: a standalone hosted app (halmet-owned)
  reusing ble-transport.js, with config definitions served by the board over a
  local BLE command (embed config.json in the halmet-ble profile).

BLE N2K streaming (Dec 18, second pass)
---------------------------------------

- One NimBLE server, one connection, two services on the halmet-ble profile:
  the JSON API (f1b7c6d0/...c801) and the NAVLink Blue stream (ABF0/ABF2,
  PDGY format - navlinkBLE app compatible). Device advertises as
  NAVLinkBlue-XXXX (MAC-derived) carrying both service UUIDs.
- halmetBleApitask owns the server and exposes halmetBleApiGetServer() +
  halmetBleApiAddConnListener(); halmetNavlinkBLEtask attaches in
  HALMET_BLE_ONLY mode (init order 206, after the API's 205) - no config
  gate, no BT teardown in this profile. Standalone halmet-profile behaviour
  is unchanged.
- Web: ble-transport.js subscribes ABF2 and reassembles PDGY lines. The
  stack is PDGY-native end to end: canboatjs parses !PDGY lines directly
  (FromPgn.parseString) and serializes control messages via toPgn, so
  ble-stream-bridge.js is a pass-through hub with no format translation.
  The WebSocket path, Actisense conversion and PGN 65280 subscription
  control were scrapped from the web code (the WS firmware task remains
  for the WiFi profile's other clients). npm test covers the whole path.

BLE OTA firmware upload (Dec 18, third pass)
--------------------------------------------

- halmetBleOtatask (init order 207, attaches to the shared NimBLE server):
  service f1b7c6d2 with CTRL f1b7c6d3 (write+notify, JSON: otaBegin /
  otaStatus / otaEnd / otaAbort, admin _hash auth via the same checkPass as
  setConfig) and DATA f1b7c6d4 (write-only, raw chunks up to 512 B). The
  service is deliberately NOT advertised (the 31-byte adv payload is full);
  clients discover it post-connect via Web Bluetooth optionalServices.
- Upload flow: client checks status.version, otaBegin (Arduino Update.begin
  on the free OTA partition - same code path as the HTTP Update tab), raw
  DATA chunks (write-with-response = ATT-level flow control), otaStatus
  polling, otaEnd (Update.end verifies the image, esp_ota_set_boot_partition,
  then esp_restart after an 800 ms one-shot timer so the response flushes
  first). A corrupted/truncated image can never switch the boot partition.
- partitions_custom.csv already carries dual 1.97 MB app partitions - no
  migration needed. Proven over 3 end-to-end cycles (ota_1 -> ota_0 ->
  ota_1) with serial proof (RestartMon reason=software) and post-reboot
  verification.
- Gotcha learned: GwUserCode::userTaskStart deletes the TaskApi wrapper
  right after init functions return - never store the init-time GwApi*;
  resolve the persistent GwConfigHandler/GwLog during init (the
  halmetADCtask pattern). Storing it caused a use-after-free crash on the
  first runtime getConfig() once the heap block was recycled.
- Clients: lib/halmetBleOtatask/tools/halmet_flash.py (USB-or-BLE CLI with
  auto-detect: pio upload when a serial port exists, BLE OTA otherwise) and
  lib/halmetWeb/web/ble-ota.js (web client: Update-tab interception in BLE
  mode, firmware.json static-host flow, disconnect-tolerant otaEnd,
  post-reboot verification on reconnect).

OTA throughput investigation (write-without-response)
-----------------------------------------------------

Measured ~3.5-5 KiB/s on the bench (macOS CoreBluetooth, congested 2.4 GHz
band). The bottleneck is the per-chunk write-with-response round trip
(~30-50 ms each on macOS; typically ~10-20 ms on Android/iOS/Windows), not
the BLE radio or the ESP32 flash.

- Can verification happen after the upload, with hashes? Yes - and it is
  REQUIRED for write-without-response: that mode has no per-write ack, so
  chunks can drop silently. Design: the client streams without response and
  computes SHA-256 (or CRC32) of the image; the firmware accumulates the
  same hash over received bytes; otaEnd carries the client hash; the boot
  partition is switched ONLY on a match (mismatch -> Update.abort, keep
  running the old image). With write-with-response the ATT ack already
  guarantees delivery - which is why the current protocol is safe without
  this; the end-hash gate is what makes the fast mode safe.
- The real constraint is flow control: flooding write-without-response
  overruns NimBLE's ATT buffers and drops packets. Practical options, in
  order of effort:
  1. Periodic otaStatus polling (every ~32-64 KB) + client-side pacing -
     ~30-60x fewer round trips, trivial change on both sides.
  2. Sector ACKs (the Espressif ble_ota / NimBLEOta model): 4 KB sectors
     acked + CRC-checked, retransmit on sector error - proven, ~22x fewer
     round trips than per-chunk.
  3. Sequence numbers + gap detection + selective retransmit - fastest but
     the most protocol work.
- Expected gain: options 1/2 should land around 20-60 KiB/s on macOS (the
  round-trip cost amortizes), i.e. a 1.3 MB image in ~25-60 s instead of
  ~4-6 min. Worth doing only after the web flow is proven end to end; the
  current speed is a technical limit of the safe protocol, not a bug.

Measured results (Dec 19, option 1 implemented: 16-chunk bursts + otaStatus
polling + SHA-256 imgHash boot-switch gate; hardware-proven over 2 full
BLE OTA cycles incl. reason=software serial proof):

- Burst sizing matters: the board's NimBLE rx pool holds ~50 packets and its
  flash-write rate (~1.5-2 ms/chunk + page erases) is comparable to the
  client's no-response send rate - a 90-chunk (16 KB) burst overflowed the
  pool and deterministically dropped the tail (stall at exactly 51 chunks).
  16-chunk bursts (~2.9 KB) stream clean; the poll-wait between bursts is the
  flow control and the imgHash gate is the backstop.
- macOS bench ceiling: ~9.5 KiB/s (~2.3 min/image), 2x the slow mode.
  Tightening the catch-up poll sleep (100 ms -> 15 ms) changed nothing, which
  pinpoints macOS CoreBluetooth's write-without-response send rate (~16 ms/
  write) as the limiter - platform-specific, not board/protocol bound.
- Boat expectation (phone): WNR writes are ~1-5 ms there, so fast mode should
  become board-flash-limited (~2-4 ms/chunk -> ~45-90 KiB/s, i.e. ~15-30 s
  per image). Verify on the real setup before trusting the number.
- Future options if more speed is ever needed: bigger bursts (stall-risk
  trade-off), or credit-based flow control (firmware notifies every N chunks).

Browser field report (Dec 19, Chrome/macOS, via the built-in Update tab):

- Chrome's write-without-response is MUCH faster than bleak's: 16-chunk
  bursts completed in ~5 ms (~0.3 ms/chunk) and the board kept up perfectly
  (first poll: written == sent). If CTRL polls stay reliable, Chrome fast
  mode has ~50 KiB/s potential - ~30-60 s per image.
- Failure mode found: a single lost CTRL poll reply killed fast mode
  (poll 1 answered, poll 2 lost after 10 s). Notifications are not ACKed at
  the ATT layer (the API characteristic's INDICATE replies are - which is
  why API requests never time out). Fix: one poll retry before giving up on
  fast mode; two failures fall back to slow mode (which completed the full
  image at 4.2 KiB/s in 309 s, hash-gated otaEnd, clean reboot).
- Post-reboot "OTA is not available" on verification: the platform serves a
  stale/partial GATT view (or the board was still attaching OTA
  characteristics) right after the reboot. Fix: verification retries with
  OTA reattachment (transport reattachOta()), same spirit as the CLI's
  retry. Upload start also retries the attachment once (init-order race).
- Candidate future hardening: serve CTRL replies as INDICATE instead of
  NOTIFY (ATT-acked -> no lost polls). Needs care: Web Bluetooth CCCD
  behaviour for indicate-capable characteristics must be verified in both
  Chrome and bleak before switching.

Dev-container environment report (Dec 19, dockerised vscode-server on an
Ubuntu host — first session in the new environment):

- Toolchain: code-server's bundled Node v24 at `/app/code-server/lib/node`;
  NO npm/python/pio on PATH. The dev server and smoke suites run on this node
  directly — `.vscode/tasks.json` prepends `/app/code-server/lib` to PATH.
  PlatformIO is not installed yet: firmware builds from this container need a
  bootstrap (standalone python + pio venv) before `pio run` works here. The
  dev server tolerates missing pio (serves `web/config.json` as the
  `lib/generated/config.json` fallback; regen prints a hint instead of dying).
- Serial: `/dev/ttyESP32` exists (chr 188:2, root:dialout 0660) but container
  user `abc` (uid 1000) is not in `dialout` and sudo needs a password →
  open() gives EACCES. Host-side fix required (docker `--group-add dialout`,
  or add `abc` to `dialout` in the image, or a host udev rule). Until then
  USB flashing/monitoring from the container is blocked; browser BLE OTA and
  the dev server are unaffected.
- Bluetooth via dbus: `/var/run/dbus/system_bus_socket` is a shared-tmpfs
  socket whose listener lives on the host (it is absent from the container's
  `/proc/net/unix`, yet connect() succeeds cross-netns). As of Dec 19 every
  connection is accepted but the first write gets ECONNRESET — the host-side
  bridge/backend is down or refusing this container's credentials. Re-check
  after a host-side fix with `lib/halmettask/tools/dbus-bt-verify.js` (raw
  D-Bus wire protocol: AUTH EXTERNAL / Hello / ListNames / org.bluez /
  hci0 Adapter1.Powered; exit 0 = healthy).
- Adapter hardware seen via sysfs: hci0 = Intel 8087:a2b on btusb;
  rfkill0 (bluetooth) soft=0 hard=0 → unblocked at the kernel level.
- Smoke suite green in this container: adapter-smoke + ota-smoke, 64 checks
  (including the redesigned T11 tail-drop resume).
- Dev server verified end-to-end: banner on 4174, `/` 200, `/index.js`
  assembled with all 10 custom_js files (4 BLE modules included),
  `/config.json` 200 via the web/ fallback.

Serial group follow-up (Dec 19, after compose `group_add: dialout`):

- `group_add` IS applied at the container level: PID 1 shows
  `Groups: 0 20` (dialout). But user processes still lack it: the image is
  linuxserver.io-style, and `svc-code-server/run` drops into `s6-setuidgid
  abc`; the spawned process's supplementary groups come from
  `initgroups("abc")` over /etc/group (signature: exactly {100=users,
  1000=abc} — abc is a member of `users`). So docker group_add alone cannot
  reach the session; membership must exist in /etc/group BEFORE the service
  starts.
- The image's `init-device-perms` one-shot (runs as root at boot, before
  services) is the native fix: with `ATTACHED_DEVICES_PERMS=/dev/ttyESP32`
  in the compose env it stats the device, finds gid 20 (dialout), and runs
  `usermod -aG dialout abc`. After recreate, initgroups should hand the
  session {20, 100, 1000} and /dev/ttyESP32 (0660 root:dialout) opens.
- `sg`/`newgrp dialout` is NOT a workaround here: dialout has a protected
  gshadow entry, so `sg dialout -c ...` prompts for a password (verified —
  it hangs on the prompt).
- `group_add: dialout` can stay (harmless, and covers any future root-level
  tooling), but `ATTACHED_DEVICES_PERMS` is what actually fixes the session.

Serial VERIFIED working (Dec 19, after compose `ATTACHED_DEVICES_PERMS=/dev/
ttyESP32` + recreate): session groups now {20 dialout, 100 users, 1000 abc};
/dev/ttyESP32 opens; `stty -F /dev/ttyESP32 115200 cs8 -cstopb -parenb raw
-echo -hupcl -crtscts` accepted; 3 s passive read captured live board output
(`GWSERIAL:31134000:Heap free=1242...`) - board up, UART line good. Port
map on the host: /dev/ttyESP32 = chr 188:2 = ttyUSB2 = CH340 (1a86:7523) at
USB 1-2.1 behind hub 1-2; a second CH340 sits at 1-4 (ttyUSB1) and an FT232R
at 3-1.2 - don't grab the wrong one when wiring.

dbus bluetooth follow-up (still broken, evidence refined):

- /run/dbus is a SEPARATE tmpfs mount (dev 26) from /run (dev 1048646) —
  i.e. a bind of a host tmpfs dir, not docker's fresh tmpfs (the socket's
  birth time Nov 5 08:49 predates the container by weeks; a docker tmpfs
  mount would be empty). Socket: inode 1711, 0666 root:root.
- The listener is outside the container's netns (socket absent from
  /proc/net/unix) yet accepts connections; every first write gets
  ECONNRESET at any delay (0-1500 ms) with zero bytes ever received —
  classic "accept then immediately close" of a proxy whose upstream is
  dead, or systemd socket-activation with a failing dbus.service/dbus-broker
  spawn. Host-side diagnosis required (see session instructions).

Host diag results (Dec 20, dbus-host-diag.sh run on host "skutter", kernel
6.8.0-138):

- HOST BUS IS HEALTHY: dbus.socket active since Nov 5 08:49:05 (matches the
  shared socket's birth time); full bus name list via root busctl; bluetoothd
  connected (:1.16); org.bluez tree has /org/bluez/hci0 with Adapter1.Powered
  = b true; rfkill: Bluetooth soft/hard not blocked. So bluetoothd itself is
  fine - the break is purely in the container's path to it.
- PATH/LISTENER INODE MISMATCH (the smoking gun): stat of
  /run/dbus/system_bus_socket on the HOST shows inode 1711 (same file the
  container sees), but ss/lsof show the live LISTEN socket on that path held
  by systemd(pid 1, fd 372) + dbus-daemon(pid 820, fd 3) as inode 1853. The
  directory entry and the running listener are DIFFERENT sockets. Root on the
  host still reaches the real bus via the path (busctl worked), while the
  container gets accept-then-RST from the path's file - so whatever owns
  inode 1711 treats host-root and container connections differently.
- SECOND DBUS-DAEMON SPOTTED: pid 4618 LISTENs on /var/run/dbus/system_bus
  _socket, inode 26103, backlog 128 (dbus-daemon's own default, not
  systemd's 4096). Its socket IS visible in the host's ss => that process
  shares the host netns (a network_mode:host container running its own
  dbus-daemon?). Identity pending (ps + cgroup probe).
- diag script section 9 (non-root bus test) had a bug - "$S -u user cmd"
  degenerates to "-u: command not found" when run under sudo ($S empty).
  Fixed to runuser-based. The decisive ben-vs-root test still needs running.
- Container-side exposure note: /sys is shared (ro, unnamespaced) so the
  container can read host USB device METADATA (product names, VID:PID via
  /sys/bus/usb/devices) - used only to map ttyESP32 -> CH340 @ 1-2.1. No
  device access beyond explicitly mapped /dev nodes. Can be masked via
  compose tmpfs over /sys/bus/usb if the metadata visibility is unwanted.
- Compose confirmed: the container mounts `/var/run/dbus:/var/run/dbus`
  (direct bind of the host's live bus dir) - the coexistence model is
  correct as-is; the failure is purely the host-side decoy at the path.
- Decision (Dec 20): fix the path in place (option C). Steps: probe who
  holds decoy socket inode 1711 on the host -> remove/disable that owner
  (watch for auto-restart policies) -> clean rebind (stop dbus.socket +
  dbus.service, rm the path file, start dbus.socket). Key supporting
  evidence: the section-6 log shows cockpit-bridge (uid=1000, host netns)
  reaching the real bus through the SAME path file - the container differs
  only by netns, so removing the decoy + rebinding should restore the
  direct-mount model with zero compose changes. Acceptance gate:
  container-side dbus-bt-verify.js exits 0 (5/5). Alternatives if C fails:
  host networking (A), host-side bus relay as ben (B), spare-dongle
  sidecar bluez (D), or browser-only BLE (E).

Acceptor-hunt findings (Dec 21, container-side experiments - option C probe
came back "nobody holds inode 1711", refuting the stale-decoy-listener idea):

- Host probe results: NO process anywhere on the host holds fd to socket
  inode 1711 (lsof -U + /proc fd scan both empty). Real daemon confirmed:
  /proc/820/fd/3 and /proc/1/fd/372 = socket:[1853]; all mount namespaces
  identical (mnt:[4026531841]) - dbus-daemon 820 is the genuine host daemon.
- Container-side diff experiments (hold connection, diff /proc/net/unix,
  fd-scan holders): connecting to the bus path yields exactly TWO new entries
  in the CONTAINER netns table: (a) client socket, st=03, no path, held by
  our process; (b) peer-side socket, st=03, path=/run/dbus/system_bus_socket,
  NO holder visible in the container. Reference test with an in-container
  listener produced the same shape with BOTH holders visible (accepted socket
  shows the listener's path). Control: connecting to a plain file gives
  ECONNREFUSED - so "connect succeeds" implies a real listener answered.
- The container's 10 unreadable fd-dirs (blind spot for abc) are all root
  s6 infrastructure (s6-svscan, 5x s6-supervise, shutdownd, cron bash, sleep)
  - none plausibly a dbus acceptor. So the acceptor is OUTSIDE the container's
  pid ns while its accepted-socket entry lands in the container's netns table:
  the signature of a cross-netns connect to a listener registered as
  "/run/dbus/system_bus_socket" - i.e. the real host dbus-daemon 820 (1853),
  or possibly stray pid 4618 ("/var/run/..." string, inode 26103, host-netns
  visible in ss => some host-netns process/container).
- UNRESOLVED: why the write RSTs. A healthy dbus-daemon replies to AUTH (or
  sends REJECTED); it does not close-with-unread-data. Candidates: 4618 is a
  stuck/broken standalone dbus-daemon (accepts into backlog, never reads,
  some component resets); or the cross-netns connection is half-broken at the
  data path. Decisive host-side hunt script added:
  lib/halmettask/tools/dbus-acceptor-hunt.sh (identifies 4618, scans every
  container netns for system_bus listeners, triggers docker-exec connects
  from inside the container while diffing the host unix table + root-level
  holder scan of new entries).

Decision (Dec 21, user): NO host networking - too much exposure; also no
SYS_ADMIN/NET_ADMIN (the failure is not capability-gated: connect succeeds,
the peer RSTs; caps would be dead weight). Chosen architecture: option B, a
host-side bus relay (lib/halmettask/tools/halmet-dbus-relay.py +
halmet-dbus-relay.service):

- Relay runs ON THE HOST as the dev user (ben, uid 1000 = the container's
  uid), listening on /var/lib/halmet-dbus/system_bus.sock (dir 0700 ben,
  socket 0600 - owner-only), forwarding each connection byte-for-byte to
  /run/dbus/system_bus_socket (the string the real dbus-daemon 820 owns -
  sidesteps the stray 4618's /var/run/... registration entirely).
- D-Bus EXTERNAL auth lines up: container client claims uid 1000, real bus
  verifies against the relay's SO_PEERCRED (1000) - the container gets
  exactly the bus identity it would have via the direct mount, no more.
- Container side: one compose volume (- /var/lib/halmet-dbus:/var/lib/
  halmet-dbus, replacing the /var/run/dbus bind) + tools pointed at
  unix:path=/var/lib/halmet-dbus/system_bus.sock (DBUS_SYSTEM_BUS_ADDRESS
  for libdbus tools; DBUS_SYSTEM_BUS for dbus-bt-verify.js, which now
  auto-detects the relay socket when present).
- Rationale: fresh, healthy, dedicated cross-netns rendezvous (the
  docker.sock pattern) with no stale file and no squatted string; no caps,
  no host networking, no TCP exposure. Residual risk: if cross-netns unix
  data paths misbehave for this container in general, the relay hop would
  RST too - test is 5 seconds (verifier), fallback is a TCP byte-pump on
  the docker bridge (worse isolation, still no host networking).
- The stray 4618 becomes irrelevant to the container either way; identifying
  and removing it (dbus-acceptor-hunt.sh) remains optional host hygiene.

Pivot (Dec 21, user suggested xdg-dbus-proxy): adopted Flatpak's
xdg-dbus-proxy as the relay implementation instead of the hand-rolled byte
pump. Verified against the packaged man page (Debian 0.1.9, read from the
source clone) - CLI is `xdg-dbus-proxy [OPTION...] [ADDRESS PATH [OPTION
...]...]` with NO --system/--session flag (the ADDRESS argument selects the
bus); it unlinks stale listen sockets on restart (flatpak-proxy.c). Our
invocation: `xdg-dbus-proxy unix:path=/run/dbus/system_bus_socket
/var/lib/halmet-dbus/system_bus.sock --filter --log --talk=org.bluez`.
Why it beats the byte pump: --filter restricts the container to org.bluez
ONLY (default policy allows just the bus itself + own unique id; TALK implies
SEE and covers the broadcast signals BLE notifications need) - the byte pump
handed over the FULL bus as uid 1000. Battle-tested vs ~90 lines of untested
local code. Identity model unchanged: the proxy runs as ben (uid 1000 = the
container uid), so the forwarded EXTERNAL auth matches the proxy's
SO_PEERCRED. halmet-dbus-relay.py is kept only as a zero-dependency fallback
(full bus access - use only if xdg-dbus-proxy is unavailable).
halmet-dbus-relay.service now runs xdg-dbus-proxy. Container side is
unchanged: one compose volume (- /var/lib/halmet-dbus:/var/lib/halmet-dbus) +
tools pointed at unix:path=/var/lib/halmet-dbus/system_bus.sock. Host needs
`sudo apt install xdg-dbus-proxy` (packaged in Debian/Ubuntu; verify with
`which xdg-dbus-proxy`, fix ExecStart path if it differs from /usr/bin).

Sidecar variant (Dec 21, user preference - keep the host untouched): the same
xdg-dbus-proxy packaged as a minimal sidecar container instead of a host
systemd unit - lib/halmettask/tools/dbus-proxy-sidecar/ (Dockerfile + README).
Key design fact: the sidecar MUST use network_mode: host, because a container
in its own netns + bind-mounted /run/dbus hits the unresolved cross-netns RST
(the dev container's original failure). The sidecar's host-netns exposure is
NOT comparable to host-networking the dev container: it binds zero tcp ports,
runs one process, connects only to the bus socket, listens only on the shared
volume socket, uid 1000, org.bluez-only filter - its security profile equals
the host systemd unit (same proxy/uid/filter/netns), minus the host
modification and plus filesystem isolation. Host prerequisite is one directory
(sudo mkdir/chown /var/lib/halmet-dbus, uid 1000) - no apt, no systemd unit.
esp32-cline-env compose change is unchanged (swap /var/run/dbus bind for
/var/lib/halmet-dbus). A zero-host-networking sidecar variant (own netns +
/run/dbus mount) is documented but UNTESTED - it only works if the cross-netns
RST is first root-caused and the stray daemon (4618) removed (acceptor hunt);
do not use until then. The host systemd unit (halmet-dbus-relay.service)
remains as the alternative packaging; both produce the same socket the
verifier auto-detects.
