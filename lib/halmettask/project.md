All context is gathered and verified. Here's the complete state summary.

---

# Session Restoration Summary — HALMET on esp32-nmea2000

**Source:** `lib/halmettask/chat.json` (196 MB GitHub Copilot export, **659 requests**, ~Mar 6 2026 → Dec 16–17 2026). System prompts, thinking blocks, and tool schemas were ignored; only user prompts, decisions, and code changes were extracted. Cross-checked against the git history and working tree. Working extracts are in `/tmp/chat_user_prompts.txt`, `/tmp/chat_prompts_short.txt`, `/tmp/chat_edits.txt`, `/tmp/chat_answers.txt` (temporary).

**Why this summary exists:** request #636 was a `/compact` that failed ("Summarization request failed"), and #637–658 were just terminal notifications. This is the replacement context.

---

## 1. Project arc (phases from the chat)

1. **Build cleanup (early Mar 2026):** NimBLE heap release/disable research (`NimBLEDevice::deinit`, `esp_bt_controller_mem_release`), per-language build flags (`cxx_flags.py` for `-fpermissive`), `platformio.ini` tidying, `_GWIIC` redefinition fix.
2. **BLE NavLink channel task:** NimBLE GATT characteristic streaming PDGY/Actisense notifications; connection-count pause; several boot-panic fixes (task startup timing, stack sizes).
3. **VEDirect task:** polling-cycle over 2–3 Victron serial devices, heap leak hunts (48 h stability achieved), later migrated to a microtask.
4. **Sensors:** AM2320 → **BME280** (I2C, with bus-health/recovery centralized in `GwIicTask`), **1-Wire** multi-probe temps (config.json addresses, PGN 127489 oil temp, dynamic address discovery in status panel).
5. **Streaming:** SSE attempt → **WebSocket stream task** (`websocat` verified), shared stream-channel refactor, per-interface counters, **write path** (PDGY in via WS/BLE), echo suppression, **halmetMessagetask** PGN-callback channel (used for GPS time sync PGN 126992 → ESP32 RTC via **halmetTimetask**).
6. **Microtask system** in `halmetTask` (`halmetRegisterMicroTask`, `halmetdefer` 1 ms timer); 1-Wire/I2C/VEDirect migrated (crashes fixed via init-order/API-pointer refresh).
7. **Web dashboard:** preact/htm mounted into the existing `dashboardPage` tab, **canboatjs `parseString`** for N2K decoding (bundled with esbuild via `bundle_esm_deps.py`, Buffer polyfill), unit conversions (°C, knots, degrees, hPa, meters), offline caching attempts (service worker failed on plain HTTP; 300 KB bundle split into 8 chunks), heap chart in the status tab, **`tools/halmet-dev.py`** dev proxy (build + serve + WS proxy).
8. **Channel library replacement:** `lib/halmettask/channel` with own `GwChannel.cpp/.h` (NMEA0183 stubbed, optional counters), symlinks for the rest, `lib_ignore` on the original. Long TCP heap-leak investigation traced to channel flags interaction; ultimately the core TCP server was **replaced by `halmetTCPActisensetask`** (Actisense format on port 10110, backpressure, client counter, large-message/fast-packet support preserved).
9. **Hardware features:** ADS1115 **tank task** (non-linear tank curve), **MCP23017 digital switching** (bank 0: 4 relay outputs A1–A4, 4 indicator inputs GPIO 23/25/27/26, no code pull-ups, `halmetdefer` for instant response), **SSD1306 OLED** status task, restart counter, **watchdog task**, AsyncTCP stability build flags.
10. **Current phase (Dec 16–17, 2026):** BLE-only profile + JSON BLE API (details below).

## 2. Key standing decisions

- **Never modify core files outside `lib/halmet*`** — use build-time patch scripts (`patch_main_allocs.py`, `patch_webserver_cache.py`, `bundle_esm_deps.py`) or the lib-replacement pattern (`lib_ignore` + symlinks). This was reinforced repeatedly (e.g., "sorry there's no 'one time' or any time ever allowed changes to core").
- **BLE is the primary transport** for the personal deployment; `halmet-ble` profile disables WiFi/MDNS/HTTP and embedded web assets.
- **JSON only at the transport boundary** — BLE API reuses existing `GwRequestMessage` classes via `GwRequestQueue`; no JSON inside core `GwApi`.
- **WS streaming stays PDGY/Actisense** — no JSON in the streaming protocol; PGN subscriptions use a proprietary/user PGN, per-PGN throttling, ~73 PGNs max before "just subscribe to all".
- **Paging is an app-level choice, not an MTU limit** — framing supports up to 65,532 bytes; 24-item config pages measured 170–185 ms each.
- **Auth reuses the existing salt + MD5-hash mechanism** — BLE status now exposes `salt` so the web UI's `lastSalt + password` hash works over BLE; writes need the admin password hash.
- **Scheduling (newest plan.md decision):** periodic hardware/display/sensor work stays in the microtask loop; the request-driven BLE API runs as a long-lived user task; don't convert microtasks to tasks until each is audited.

## 3. Committed state (branch `halmet`, fork `halmet/halmet`)

**54 commits ahead, 7 behind** the fork. Recent commits (newest first):

```
86de3e9 Decouple BLE API responses from NimBLE callbacks
f2f67a5 Integrate existing API requests over BLE
de7b954 Add HALMET BLE Web Bluetooth test page
6eca27b Prototype HALMET JSON BLE API
87493d4 Record BLE heap and transport audit
b196ec0 Add HALMET BLE-only build profile
36ee53c Restore GwChannel APIs after upstream rebase
54bb687 HALMET stability and BLE preparation updates
```

`halmet-ble` measurements (from plan.md): 63,084 B linked RAM / 1,252,513 B flash vs 71,580 / 1,729,133 for `halmet`; runtime free heap ~134 KB, min-ever ~129 KB; TWAI stable.

## 4. Uncommitted working-tree changes (9 files, +578/−102) — the very latest work

| File | Change |
|---|---|
| `lib/halmetBleApitask/GwHalmetBleApiTask.cpp` (354 lines) | **Replaced NimBLE-DataPipe with a hand-rolled thin layer**: 3-byte header framing (flag + 16-bit LE length), `BLE_API_MAX_REQUEST_SIZE` 4096, FreeRTOS rx mutex + `xTaskNotifyGive` event loop, MTU-sized chunked TX, all commands dispatched via `GwRequestQueue::sendAndForget` + result polling; `config` accepts `offset`/`all`/`limit` |
| `lib/halmetBleApitask/platformio.ini` | Removed `dmachard/NimBLE-DataPipe@^0.5.0` dep and `-DDATAPIPE_SILENT` (this **answers the open plan.md question** — a thin request/response layer was built instead) |
| `lib/config/GWConfig.{h,cpp}` | New `toJsonPage(offset, limit)`: paged config JSON with `total/offset/limit/nextOffset`, secrets blanked |
| `src/main.cpp` | `ConfigRequest(offset, limit)` uses `toJsonPage`; `createApiRequest("config", arg1, arg2)` parses offset/limit (default 24) |
| `web/index.html` / `web/index.js` (2,591 lines) | **BLE transport adapter**: "Connect BLE" button + status indicator, `fetch` wrapper routing `/api/*` through BLE when connected, endpoint→command map (status, config w/ `all:true`, capabilities, converterInfo, boatDataString, n2kDeviceList, xdrUnmapped/Example, checkPass, reset, resetConfig, setConfig changed-values-only), OTA explicitly blocked over BLE, status parsing fixed to unwrap the `data` JSON-string envelope |
| `tools/halmet-ble-test.html` (417 lines) | Test console updated: paging, timings (Ping 32 ms, Status 36 ms, Capabilities 77 ms) |
| `lib/halmettask/plan.md` | +1 line: the microtask-vs-task scheduling decision |

**Housekeeping:** untracked `lib/halmettask/chat.json` (196 MB — do **not** commit; consider gitignoring) and a stray 5-byte `nohup` file at the repo root (safe to delete).

## 5. Where testing left off (last live session)

- Board flashed with `halmet-ble`, **heap stable ~124–127 KB free**, BLE API answering (serial shows `capabilities user=1, config=1`).
- A **use-after-free crash** was found and fixed: the BLE task cached the short-lived init `GwApi*`; it now refreshes the pointer from the live microtask argument (commit `86de3e9`).
- Status reads **work** after the web-UI fix for the `data`-wrapped response (version, heap, n2kstate, n2knode, salt, MTU all populate — user confirmed "ooooh it's working!" at #618).
- **Writes (`setConfig`) are implemented on both sides but NOT yet verified end-to-end** — Web Bluetooth's OS device chooser can't be automated, so the final round-trip needs a manual browser click: Config tab → change value → Save → password prompt → expect `{"status":"OK"}` / "Board reset triggered".
- Test surfaces: `http://localhost:4173/halmet-ble-test.html` (standalone) and `http://localhost:4174/web/index.html` (built-in UI with Connect BLE).

## 6. Suggested next steps (matching plan.md)

1. **Commit the uncommitted BLE API work** (custom framing, config paging, web adapter) — it's cohesive and tested at the firmware level.
2. **Manual browser verification** of the write path (setConfig with password hash) on both test pages.
3. **Rebase against origin** — branch is 7 commits behind (`halmet/halmet`); plan step 2 only partially done.
4. **Auth pass:** MD5 hash computation in the test page + BLE pairing/passcode UI (writes currently rely on the existing time-windowed `_hash`).
5. **Subscriptions/streaming over BLE** (map PGN subscriptions to BLE notifications), then the internet-hosted frontend + Beacio/iPhone workflow.
6. Optional cleanup: remove the lingering HTTP library dependency from `halmet-ble` once `GwApi.h`'s `ESPAsyncWebServer.h` coupling is guarded; delete the stray `nohup` file and gitignore `chat.json`.

---

**Note on tooling:** the interactive terminal kept corrupting heredoc scripts, so extraction was done with `jq` one-liners — that worked cleanly and the extracts remain in `/tmp` if you want to dig into any specific request (indices above match the chat's request numbers). Ready to continue whenever you switch to Act mode — the natural first action is committing the working-tree changes.