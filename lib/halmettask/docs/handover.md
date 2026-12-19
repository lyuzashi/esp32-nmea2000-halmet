# HALMET BLE Transport Layer — Session Handover

> **Location**: `lib/halmettask/docs/handover.md` — HALMET-owned docs live under
> `lib/halmet*` directories (ground rule §2.1); core files stay pristine.
>
> **Purpose of this file**: resume work on the BLE-primary transport layer with zero
> prior context. Read sections 1–3 first, then jump to **Section 7 (Current State)**
> and **Section 8 (Next Steps)** — everything else is reference.
>
> Companion documents: `lib/halmettask/plan.md` (architecture decisions, measurements,
> field reports — append findings there), `lib/halmetWeb/README.md`,
> `lib/halmetBleOtatask/tasks/README.md`.

---

## 1. Project Background

**Upstream project**: `esp32-nmea2000` (wellenvogel) — NMEA2000 gateway firmware for
ESP32 (M5 Atom CAN and variants). PlatformIO + Arduino framework, a task-lib architecture
(`lib/*task` directories, each with its own `platformio.ini` and `Gw*Task.cpp`), a JS web
dashboard, and a JSON config API.

**Our fork's goal**: make **BLE the primary transport** for a small, personal HALMET
deployment — config API, N2K/PDGY streaming, switch control, and firmware OTA over a
**single BLE connection from the browser**, with **no WiFi/IP stack required** and,
critically, **core files untouched** (so rebases against upstream stay clean).

**Hardware**: ESP32 with OLED display, buttons, ADC, TWAI (CAN). Board advertises as
`NAVLinkBlue-XXXX` (MAC-derived). Dual 1.97 MB OTA partitions (`partitions_custom.csv`).

**Build profiles** (in `lib/halmettask/platformio.ini`):
- `halmet` — standard profile (WiFi + web server), unchanged behaviour.
- `halmet-ble` — BLE-only profile (WiFi/HTTP/embedded web assets disabled). This is the
  profile under active development. Baseline: 134 KB free heap / 129 KB min-ever-free.

---

## 2. Ground Rules (non-negotiable)

1. **Core files stay pristine**: `web/`, `src/`, `lib/config/`, and all upstream task
   dirs. All HALMET work lives in `lib/halmet*` directories and `lib/halmetWeb/`.
2. **BLE tasks are pure transport**: every API command is dispatched through
   `GwApi::createApiRequest()` — the same factory the HTTP handler uses. Generic
   `arg1/arg2/argValue` JSON fields pass through, so any route added upstream is
   automatically available over BLE with no firmware changes.
3. **One NimBLE server, one connection, multiple services.** `halmetBleApitask` owns the
   server (init order 205); `halmetNavlinkBLEtask` attaches (206); `halmetBleOtatask`
   attaches (207). Attaching tasks get the server via `halmetBleApiGetServer()` +
   `halmetBleApiAddConnListener()`.
4. **OTA safety invariant**: the boot partition switches ONLY on a SHA-256 `imgHash`
   match at `otaEnd` (mismatch → `Update.abort`, keep old image). A corrupted/truncated
   image can never become bootable. Never weaken this gate.
5. **NimBLE-Arduino 2.6 lifetime gotcha**: `GwUserCode::userTaskStart` deletes the
   `TaskApi` wrapper right after init functions return. **Never store the init-time
   `GwApi*`** — resolve the persistent `GwConfigHandler*`/`GwLog*` during init
   (the `halmetADCtask` pattern). Storing it caused a use-after-free crash.
6. **Admin auth**: config writes and OTA use the existing time-windowed `_hash` /
   `adminPassword` mechanism (`GwConfigHandler::checkPass()`), same as the HTTP API.
   Fresh salt+hash on retry (32 s `checkPass` window).
7. **The OTA service is deliberately NOT advertised** (the 31-byte adv payload is full);
   clients discover it post-connect via Web Bluetooth `optionalServices`.
8. **Dev server races firmware builds** (its auto-regen rewrites `lib/generated/`).
   Stop `npm run dev` before any PlatformIO build; restart it after.
9. **`python3 -m http.server` cannot load `custom_js`** — the Node dev server
   (`npm run dev` from `lib/halmetWeb`) is the ONLY correct way to serve the
   BLE-enabled bundle.
10. **Commit style**: `HALMET: <what and why>` (firmware/web), or `<topic>: <note>` for
    docs. Commit working tree state promptly — this session's history is the audit trail.

---

## 3. Architecture (GATT layout)

Device: `NAVLinkBlue-XXXX`, advertising both service UUIDs.

| Service | UUID | Char | Props | Purpose |
|---|---|---|---|---|
| HALMET API | `f1b7c6d0-4e77-4d32-9a5d-6de7a1b4c801` | `…c801` | WRITE + **INDICATE** | JSON API, 3-byte framing (flag + 16-bit LE length, max 4096 B request / 65532 B response), MTU-sized chunked indications. INDICATE = ATT-acked → replies never lost. |
| NAVLink Blue | `ABF0…` / `ABF2…` | ABF2 | NOTIFY | PDGY N2K stream, bidirectional, connection-gated. navlinkBLE-app compatible; canboatjs parses `!PDGY` natively. |
| HALMET OTA | `f1b7c6d2-…` (NOT advertised) | CTRL `…c8d3` | WRITE + NOTIFY | JSON commands: `otaBegin` / `otaStatus` / `otaEnd` / `otaAbort`, `_hash` auth. |
| | | DATA `…c8d4` | WRITE (WNR) | Raw firmware chunks, ≤ 512 B. |

**OTA flow**: `otaStatus` (version check) → `otaBegin` (admin `_hash`, `Update.begin` on
free OTA partition) → raw DATA chunks (slow = write-with-response; fast = WNR bursts,
see §6) → `otaEnd` (carries `imgHash`; verifies image, sets boot partition on hash
match, `esp_restart` after an 800 ms one-shot timer so the response flushes) → client
reconnects and verifies `status.version`.

**Web stack** (`lib/halmetWeb/web/`, appended to `custom_js` after core files):
- `ble-transport.js` — `window.halmetBle`: connection, 3-byte framing, serialised
  request queue, PDGY reassembly, OTA attach (`reattachOta()`), envelope decoding.
- `ble-adapter.js` — intercepts `window.fetch` to route `/api/*` over BLE; injects the
  **Connect BLE** button; holds the initial `api/capabilities` request until connect.
- `ble-stream-bridge.js` — PDGY-native pass-through hub (no format translation;
  canboatjs `FromPgn.parseString` / `toPgn` handle `!PDGY` directly). WebSocket/
  Actisense machinery was scrapped from the web code.
- `ble-ota.js` — Update-tab interception in BLE mode, firmware.json static-host flow,
  slow + fast upload modes, post-reboot verification with OTA reattachment.

---

## 4. Environment & Commands

```bash
# Firmware builds (run from repo root; STOP the dev server first)
pio run -e halmet-ble -d lib/halmettask     # BLE-only profile
pio run -e halmet      -d lib/halmettask     # standard profile

# Web dev server (Node-only, no deps) — the ONLY way to serve the BLE bundle
cd lib/halmetWeb && npm run dev              # serves merged bundle at root URL
cd lib/halmetWeb && npm test                 # adapter-smoke.js + ota-smoke.js (64 checks)

# CLI firmware uploader (USB-or-BLE auto-detect)
python3 lib/halmetBleOtatask/tasks/halmet_flash.py <image.bin>
#   -> pio upload when a serial port exists, BLE OTA otherwise

# Browser test flow
# 1. npm run dev  2. Chrome -> open served root URL
# 3. "Connect BLE" -> pick NAVLinkBlue-XXXX  4. Update tab -> select .bin -> Upload
```

Board flashing (USB): `pio run -e halmet-ble -d lib/halmettask -t upload`.
Serial proof of OTA reboot: look for `RestartMon reason=software`.

---

## 5. Development Phases (completed)

| Phase | What landed | Key commits |
|---|---|---|
| 0. Prep | BLE-only build profile, heap/transport audit, core cleanup (`GwChannel` restore) | `b196ec0`, `87493d4`, `36ee53c` |
| 1. BLE JSON API | Prototype → 3-byte framing layer (NimBLE-DataPipe removed), full `createApiRequest` dispatch, responses decoupled from NimBLE callbacks | `6eca27b`…`86de3e9` |
| 2. halmetWeb lib | `ble-transport.js` + `ble-adapter.js`, Node dev server, config capability gating (`halmet: "true"` on all task items) | within `b74d389` |
| 3. PDGY streaming | NAVLink BLE task attaches to shared server, `ble-stream-bridge.js`, canboatjs PDGY-native (WS/Actisense scrapped) | `b74d389` |
| 4. BLE OTA | `halmetBleOtatask` (CTRL/DATA), `halmet_flash.py` CLI, `ble-ota.js` web client, 25-check OTA smoke suite, switch control via PDGY `toPgn` | `26e4f8d`, `b74d389` |
| 5. Fast OTA | WNR bursts + `otaStatus` polling + SHA-256 `imgHash` boot gate; 16-chunk burst sizing (NimBLE rx pool ~50 pkts); **2 full CLI BLE OTA cycles proven** (`ota_1→ota_0→ota_1`, `reason=software`); OLED `showMessage` hook | `6bdfbae`, `b029673` |
| 6. Browser hardening | Field-report fixes: fresh salt+hash retry, resume-from-written, masked password modal, navlink pause during upload, per-write WNR timeout (10 s), burst budget, poll-retry, post-reboot verification with `reattachOta()`, slow-mode fallback | `ed1c0cc`, `2a02b41`, `b26f001`, `00c4e69` |

**Milestone**: `b74d389` — "HALMET BLE-primary milestone: config/status API, PDGY
streaming, switch control, BLE OTA firmware upload".

**Browser proven end-to-end**: slow-mode OTA completed the full image (~4.2 KiB/s,
309 s), hash-gated `otaEnd`, clean reboot + hash verification.

---

## 6. The Browser Fast-Mode Problem (why phase 7 exists)

Chrome/macOS CoreBluetooth field findings (Chrome, macOS, congested 2.4 GHz):

- Chrome's WNR writes are **~10× faster than bleak's Python path**: 16-chunk bursts in
  ~5 ms (~0.3 ms/chunk). The board kept up perfectly (`written == sent` on every poll).
- **Failure mode**: CTRL replies are **NOTIFY** — not ACKed at the ATT layer. While the
  link is busy with WNR traffic, notify replies get lost (~20–30% of polls under load).
  Each loss cost a 10 s timeout → an upload projected at 15–23 min (worse than slow
  mode). The API characteristic never has this problem because it uses **INDICATE**
  (ATT-acked).
- Post-reboot "OTA is not available": stale/partial GATT view right after reboot →
  fixed with verification retries + `reattachOta()`.

**The fix (phase 7, commit `6cbf482`)**: stop polling under load entirely.

- **Blind pacing**: 65 ms pause per 16-chunk burst (~45 KiB/s) — deliberately below the
  board's demonstrated ≥53 KiB/s rate, so the NimBLE rx pool never fills and drops
  become a non-event. No mid-stream polling.
- **One verification at the end**, on a quiet link (where notifies are reliable — same
  reason `otaBegin`/`otaEnd` always worked).
- **Stuck-detection resume**: if `written` freezes across 3 polls → tail drop → resume
  from the board's chunk-aligned offset (≤10 rounds). A mid-stream hole (non-aligned
  offset) → session restart. Slow-mode fallback remains the last resort.
- `BURST_PAUSE_MS` (65) and `BURST_CHUNKS` (16) are tuning constants at the top of
  `lib/halmetWeb/web/ble-ota.js` — adjust with data if needed.
- T11 smoke test redesigned to simulate a realistic **tail drop** (queue-overflow
  semantics) and verify in-session resume with no duplicates/gaps.

**Deferred option**: serve CTRL replies as INDICATE instead of NOTIFY (would make
per-burst polling reliable). Blind pacing makes this unnecessary; if ever revisited,
verify Web Bluetooth CCCD behaviour for indicate-capable characteristics in Chrome and
bleak first.

---

## 7. Current State (as of this handover)

- **Git**: branch `halmet`, tracking `halmet/halmet`. HEAD = `bfa7821` (handover +
  plan.md notes on top of the last firmware commit `6cbf482`); **working tree clean**,
  2 unpushed doc commits (push when convenient). Full history is the audit trail —
  don't squash it.
- **Last action**: committed the blind-paced fast-mode redesign (`6cbf482`) + redesigned
  T11. Full smoke suite green (adapter + OTA, 64 checks).
- **Awaiting**: **user verification of blind-paced fast mode in Chrome**. Instructions
  given: close the crawling upload tab (stale board session self-heals on next
  `otaBegin`), hard refresh (Cmd+Shift+R), Connect BLE → Update tab → Upload.
  Expected console trace: `mode = fast` → `fast stream start … pause 65 ms` → burst log
  every 25 bursts → `stream verified: 1313712 bytes on the board` → `otaEnd` → reboot
  alert → reconnect → `Update complete — now running: <version>`.
  **Expected duration: ~30–60 s per image** (vs 5 min slow mode).
- **Build status**: both `halmet` and `halmet-ble` profiles built SUCCESS at last build.
  Remember: stop the dev server before building (it races `lib/generated/`).
- **Proven to date**: 2 full CLI BLE OTA cycles (serial `reason=software` proof);
  browser slow-mode OTA end-to-end; browser fast-mode reached ~13% (60 bursts) under the
  OLD per-burst-poll design — superseded by `6cbf482`, re-verification pending.

---

## 8. Next Steps (in priority order)

1. **Verify blind-paced fast mode in Chrome** (user action — see §7). If the console
   shows `stream verified` + clean reboot + `Update complete`, fast mode is done.
   If it still misbehaves: every layer is instrumented (resume → session restart →
   slow-mode fallback); the console says exactly which layer fired. Tuning knobs:
   `BURST_PAUSE_MS` (raise if drops), `BURST_CHUNKS`.
2. **BLE PIN + pairing enforcement**:
   - `blePin` secret config item (stored like `adminPassword`, web-editable).
   - NimBLE passkey via `setSecurityAuth` / `setSecurityPasskey`.
   - Display the PIN during pairing via the existing `halmetOledShowMessage` hook
     (`GwHalmetOLEDTask` — already landed).
   - Locks down the whole GATT surface (API + stream + OTA).
3. **Hosted frontend** (plan.md item 7): standalone app reusing `ble-transport.js`,
   `firmware.json` on a static HTTPS host, board serves config definitions over BLE
   (embed `config.json` in the `halmet-ble` profile; local BLE command for definitions).
4. **Housekeeping**:
   - ~~gitignore `chat.json`~~ (done).
   - Rebase against **upstream** origin if it has moved (branch is currently in sync
     with the *fork* remote `halmet/halmet`; check upstream separately).
   - Delete superseded `lib/halmettask/halmet-dev.py` (replaced by the Node dev server).
5. **Future hardening (optional)**: CTRL INDICATE instead of NOTIFY (see §6).

---

## 9. Known Gotchas (quick reference)

| Gotcha | Detail |
|---|---|
| NimBLE 2.6 lifetime | `TaskApi` wrapper deleted after init — never store init-time `GwApi*`; resolve `GwConfigHandler*`/`GwLog*` during init. |
| Notify vs Indicate | NOTIFY replies (OTA CTRL) are not ATT-acked → lost under WNR load. INDICATE (API char) never times out. Blind pacing sidesteps this for OTA. |
| NimBLE rx pool | ~50 packets. Bursts > ~50 chunks overflow and drop the tail deterministically. 16-chunk bursts stream clean. |
| Drops are tail-drops | Queue overflow drops the *newest* packets → received bytes are a contiguous prefix → resume-from-`written` is valid for tail drops. A mid-stream hole (non-aligned `written`) means corruption → restart the session, never resume. |
| Dev server vs build | `npm run dev` auto-regen rewrites `lib/generated/` → stop before `pio run`, restart after. |
| http.server | Cannot load `custom_js` bundle — always `npm run dev`. |
| Post-reboot GATT | Stale/partial GATT view right after OTA reboot → use `reattachOta()` + verification retries. |
| Adv payload | 31 bytes full — OTA service intentionally not advertised; discover via `optionalServices`. |
| Reboot timing | `otaEnd` schedules `esp_restart` via an 800 ms one-shot timer so the response flushes first. |
| macOS WNR rate | ~16 ms/write via bleak; Chrome ~0.3 ms/chunk. Platform-specific — don't trust bench numbers for the boat. |

---

## 10. Key Files Map

**Firmware (all HALMET-owned, core untouched)**
- `lib/halmetBleApitask/GwHalmetBleApiTask.{h,cpp}` — NimBLE server owner, 3-byte
  framing API, `halmetBleApiGetServer()` / `halmetBleApiAddConnListener()`.
- `lib/halmetNavlinkBLEtask/GwHalmetNavlinkBLEtask.{h,cpp}` — PDGY stream, attaches
  to shared server (init 206).
- `lib/halmetBleOtatask/GwHalmetBleOtaTask.{h,cpp}` — OTA CTRL/DATA, imgHash gate
  (init 207).
- `lib/halmetBleOtatask/tasks/halmet_flash.py` — CLI USB-or-BLE uploader (auto-detect).
- `lib/halmetOLEDtask/GwHalmetOLEDTask.{h,cpp}` — `showMessage` hook (PIN display).
- `lib/halmettask/plan.md` — living design/measurements doc (append findings here).
- `lib/halmettask/docs/handover.md` — this file (session handover).
- `lib/halmettask/platformio.ini` — `halmet` + `halmet-ble` profiles; `custom_js` list.

**Web (`lib/halmetWeb/`)**
- `web/ble-transport.js`, `web/ble-adapter.js`, `web/ble-stream-bridge.js`,
  `web/ble-ota.js` — the four HALMET web modules.
- `halmet-dev-server.js` — Node dev server (`npm run dev`).
- `test/adapter-smoke.js`, `test/ota-smoke.js` — 64-check smoke suite (`npm test`).
- `package.json`, `README.md`, `platformio.ini`.

**Dashboard (halmet extensions appended to core JS)**
- `halmet-dashboard-core.js`, `halmet-dashboard-components.js`,
  `halmet-switch-panel.js` — switch control via PDGY `toPgn`.

---

## 11. Session Resumption Checklist

1. `git status` → expect clean tree at `6cbf482` (or newer).
2. Read `lib/halmettask/plan.md` tail (field reports) for the latest hardware notes.
3. Ask the user for the Chrome fast-mode verification result (§7) before starting
   phase-8 work — if fast mode is confirmed, move to BLE PIN; if not, debug from the
   console trace (§7 expected trace).
4. Run `cd lib/halmetWeb && npm test` to confirm the suite is still green.
5. Stop the dev server before any firmware build; restart it after.