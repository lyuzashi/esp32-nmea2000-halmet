# HALMET iOS shell app

A **thin native shell** for the HALMET web UI: a `WKWebView` that loads the
interface from a remote URL, plus a native Web Bluetooth bridge
(`navigator.bluetooth` polyfill → CoreBluetooth). The app's own icon opens
the app directly — no browser, no default-browser politics, no beacio.

The architecture (message-handler bridge, document-start polyfill injection,
native device-picker sheet, Xcode project skeleton) is adapted from
[joshmcarthur/yhk-mini-printer](https://github.com/joshmcarthur/yhk-mini-printer)
(MIT License). The GATT manager and polyfill were rewritten/extended for the
full surface `lib/halmetWeb/web/ble-transport.js` uses.

## The update model (why this is a one-off build)

| Layer | Where it lives | How it updates |
|---|---|---|
| UI + features | remote URL (Pages deploy or dev proxy) | **web hosting** — nothing to rebuild |
| BLE bridge | this app | only when the Web Bluetooth surface changes |

Point the app at your **https dev proxy** (`…/halmet/`) from the in-app gear
menu while iterating on the web UI: every JS/CSS change shows up on the next
app reload, no rebuild, no App Store, no signing. The shipped default URL is
the GitHub Pages deploy of this repo.

The app only needs rebuilding if you add a Web Bluetooth call the bridge
doesn't cover yet. The bridge currently covers (the complete
`ble-transport.js`/`ble-ota.js` contract):

- `requestDevice` with `filters` (services / namePrefix) + `optionalServices`
- `gatt.connect` / `gatt.disconnect` / `gatt.connected`
- `getPrimaryService` / `getCharacteristic` — **rejecting when missing**
  (the UI's try/catch fallbacks for the NAVLink stream + OTA services depend
  on this)
- `startNotifications` / `stopNotifications` — with a notification buffer
  that flushes when the first listener attaches (closes the connect-time
  race where the board streams before `addEventListener` runs)
- `readValue`, `writeValueWithResponse`, `writeValueWithoutResponse`
  (chunked to the iOS maximum write length — OTA-safe)
- `characteristicvaluechanged` events (`event.target.value` = DataView) and
  `gattserverdisconnected`

Two deliberate improvements over real Web Bluetooth: `gatt.connect()`
resolves only after **full GATT discovery** (services + characteristics),
which closes the attach race that `reattachOta()` works around in the
browser; and an already-connected `requestDevice` returns the live
connection instead of re-showing the chooser.

## Build & run (the Mac ritual)

Requirements: a Mac on macOS 13+ with **Xcode 15 or newer** (free Apple ID
suffices — no paid developer account).

1. Clone this repo on the Mac, open `ios/HALMETShell.xcodeproj`.
2. Select the **HALMETShell** target → *Signing & Capabilities* → set
   *Team* to your Apple ID (Xcode offers your personal team when signed in
   with a free account). Bundle id `com.lyuzashi.HALMETShell` — change it if
   it collides with anything (it won't).
3. Plug in the iPhone, select it as the run destination, **Run**.
   - First time: *Settings → General → VPN & Device Management* on the
     phone → trust the developer profile.
4. Launch HALMET → allow the **Bluetooth** permission prompt.
5. Tap the floating gear (top-right) → set the Web UI URL → *Save & Reload*.
   - Dev loop: your https proxy URL, e.g. `https://<host>/halmet/`
   - Shipped: `https://lyuzashi.github.io/esp32-nmea2000-halmet/` (default)
6. Connect: the native picker lists the board (filtered to the HALMET API /
   NAVLink services, plus any device named `NAVLink…`) → tap → done. The
   web UI behaves exactly as in Safari+beacio, OTA included.

### The 7-day rule (free signing)

Free Apple ID provisioning signs the app for **7 days**. After that it won't
launch until refreshed. Options, in order of laziness:

1. **SideStore** (recommended): install [SideStore](https://sidestore.io),
   add your Apple ID in its settings, then it re-signs and refreshes the app
   over Wi-Fi automatically — no computer after the initial setup. You can
   feed it the app from an Xcode *Product → Archive → Distribute App* export
   (development/unsigned IPA) or rebuild-and-sideload.
2. **Re-run from Xcode** whenever it expires (cable + Mac, ~1 minute).

We'll walk through the exact SideStore flow together on first run — the
details shift a little between iOS versions.

## Notes & limitations

- **Deployment target iOS 16.0**, Swift 5, no third-party dependencies —
  deliberately conservative for Xcode 15 on macOS 13/14.
- **No app icon yet** (default iOS icon). Adding one later = an
  `AppIcon.appiconset` with a 1024×1024 master (we can generate it from the
  web bundle's icons).
- **Foreground only** — no background BLE mode (would need the
  `bluetooth-central` background mode + entitlement; not worth it for a
  gauge UI you watch while looking at it).
- The Pages bundle ships a service worker; inside the app it behaves as it
  does on the web (per-build cache busting on each Pages deploy keeps the
  UI fresh). If the app ever shows a stale UI after a deploy, the WKWebView
  cache is the suspect — gear → Save & Reload forces a fresh load.
- The polyfill only activates inside this app (it checks for the native
  message handler), so the Safari/beacio flow is untouched.

## Troubleshooting

| Symptom | Fix |
|---|---|
| Picker empty | Board powered? Within range? Power-cycle the board; the `NAVLink…` name fallback should catch it even if advertisement UUIDs are hidden. |
| "Timed out connecting" | Board's GATT server still attaching — power-cycle, retry. The 15 s watchdog surfaces this instead of hanging. |
| "Bluetooth permission denied" | iPhone Settings → HALMET → Bluetooth → On. |
| Web UI won't load | URL must be `https://`. Check the proxy/Pages is up (open it in Safari too). |
| App won't open after 7 days | Signature expired — see the 7-day rule above. |
