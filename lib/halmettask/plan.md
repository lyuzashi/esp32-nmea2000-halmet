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
