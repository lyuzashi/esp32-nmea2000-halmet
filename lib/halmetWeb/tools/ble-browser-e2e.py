#!/usr/bin/env python3
"""
Automated browser E2E for the HALMET web UI over REAL BLE (dev-only).

Why this exists
---------------
Web Bluetooth normally requires a user gesture + an OS device chooser, which a
headless browser cannot show. For internal development we circumvent that: this
harness injects a `navigator.bluetooth` shim into a real (headless) Chromium and
backs every GATT operation with the real ESP32 through Bleak. The browser runs
the *actual* halmetWeb JS (ble-transport / ble-adapter / ble-ota) against the
real board, so the whole hosted-update flow can be driven end-to-end without a
human in the loop.

Flow
----
1. Start the halmetWeb dev server (same origin, localhost = secure context).
2. Launch headless Chromium (Playwright) with the shim injected.
3. Click "Connect BLE"  -> shim scans + connects the real board via Bleak.
4. Read status, open the Update tab, check the hosted firmware (firmware.json).
5. Optional --install: click "Install from web" -> the browser downloads the
   .bin and streams it over BLE (real OTA). The board reboots; the shim
   propagates the dropped link as gattserverdisconnected, the harness
   reconnects and verifies the new version.

Usage:
  /config/.venv/bin/python lib/halmetWeb/tools/ble-browser-e2e.py --name NAVLinkBlue
  /config/.venv/bin/python lib/halmetWeb/tools/ble-browser-e2e.py --name NAVLinkBlue --install --pass esp32admin
"""
import argparse, asyncio, os, subprocess, sys, threading, time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
DEVSERVER = os.path.join(ROOT, 'lib', 'halmetWeb', 'halmet-dev-server.js')
# Headless Chromium + the extracted system libs it needs (this container has
# no root to apt-install them). Override via HALMET_CHROME / HALMET_CHROME_ROOT
# if your paths differ.
CHROME = os.environ.get('HALMET_CHROME',
                        '/config/.cache/ms-playwright/chromium-1260/chrome-linux64/chrome')
_CHROME_ROOT = os.environ.get('HALMET_CHROME_ROOT', '/tmp/opencode/rootfs')
LIBPATH = os.path.join(_CHROME_ROOT, 'usr', 'lib', 'x86_64-linux-gnu')
FONTCONF = os.path.join(_CHROME_ROOT, 'etc', 'fonts')


class BleWorker:
    """Owns the Bleak connection in a dedicated asyncio thread."""

    def __init__(self, name_filter="NAVLink"):
        self.name_filter = name_filter
        self.loop = asyncio.new_event_loop()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()
        self.client = None
        self.device = None
        self._notify = {}   # char_uuid(lower) -> list[list[int]]

    def _run(self):
        asyncio.set_event_loop(self.loop)
        self.loop.run_forever()

    def call(self, coro, timeout=30):
        return asyncio.run_coroutine_threadsafe(coro, self.loop).result(timeout=timeout)

    async def _find(self):
        from bleak import BleakScanner
        devs = await BleakScanner.discover(timeout=8.0)
        for d in devs:
            if self.name_filter.lower() in (d.name or '').lower():
                return d
        try:
            devs = await BleakScanner.discover(timeout=5.0, return_adv=True)
            if isinstance(devs, dict):
                for d, _adv in devs.values():
                    if self.name_filter.lower() in (d.name or '').lower():
                        return d
        except Exception:
            pass
        return None

    def scan_and_connect(self):
        return self.call(self._scan_and_connect(), timeout=45)

    async def _scan_and_connect(self):
        from bleak import BleakClient
        # clean up any previous session (reconnect after a reboot)
        if self.client is not None:
            try:
                await self.client.disconnect()
            except Exception:
                pass
            self.client = None
        self._notify.clear()

        self.device = await self._find()
        if not self.device:
            raise RuntimeError('no BLE device matching %r' % self.name_filter)
        self.client = BleakClient(self.device, timeout=20.0)
        await self.client.connect()
        b = getattr(self.client, '_backend', None)
        if b and hasattr(b, '_acquire_mtu'):
            try:
                await b._acquire_mtu()
            except Exception:
                pass
        svcs = []
        for svc in self.client.services:
            chars = []
            for ch in svc.characteristics:
                chars.append({'uuid': str(ch.uuid), 'properties': list(ch.properties)})
            svcs.append({'uuid': str(svc.uuid), 'characteristics': chars})
        mtu = getattr(b, '_mtu_size', None) or getattr(self.client, 'mtu_size', None)
        return {'id': self.device.address, 'name': self.device.name or self.device.address,
                'services': svcs, 'mtu': mtu}

    def is_connected(self):
        try:
            return bool(self.client and self.client.is_connected)
        except Exception:
            return False

    def write(self, char_uuid, data, response=True):
        return self.call(self.client.write_gatt_char(char_uuid, bytes(data), response=response), timeout=30)

    def read(self, char_uuid):
        v = self.call(self.client.read_gatt_char(char_uuid), timeout=15)
        return list(bytes(v))

    def start_notify(self, char_uuid):
        return self.call(self._start_notify(char_uuid), timeout=15)

    async def _start_notify(self, char_uuid):
        key = char_uuid.lower()
        self._notify.setdefault(key, [])

        def cb(_sender, data: bytearray):
            q = self._notify.setdefault(key, [])
            q.append(list(bytes(data)))
            if len(q) > 2000:
                del q[:len(q) - 2000]
        await self.client.start_notify(char_uuid, cb)
        return True

    def drain_notifications(self, char_uuid):
        q = self._notify.get(char_uuid.lower(), [])
        if not q:
            return []
        out = q[:]
        del q[:]
        return out

    def disconnect(self):
        if not self.client:
            return False
        try:
            return self.call(self.client.disconnect(), timeout=10)
        except Exception:
            return False


# --- WebBluetooth shim injected into the page -------------------------------
INIT_SCRIPT = r"""
(() => {
  const _notifyHandlers = new Map(); // uuid(lower) -> Set<fn>
  const _notifyPolling = new Set();  // uuid(lower) currently being polled
  let _currentDevice = null;
  let _gen = 0;                      // connection generation (invalidates loops)

  function bytesFrom(v) {
    if (v instanceof ArrayBuffer) return Array.from(new Uint8Array(v));
    if (ArrayBuffer.isView(v)) return Array.from(new Uint8Array(v.buffer, v.byteOffset, v.byteLength));
    if (Array.isArray(v)) return v;
    return Array.from(new Uint8Array(v));
  }
  function toDataView(arr) {
    const u = new Uint8Array(arr);
    return new DataView(u.buffer, u.byteOffset, u.byteLength);
  }
  function resetShimState() {
    _notifyHandlers.clear();
    _notifyPolling.clear();
  }

  async function pollNotifications(uuid, gen) {
    const key = uuid.toLowerCase();
    if (_notifyPolling.has(key)) return;
    _notifyPolling.add(key);
    while (_notifyPolling.has(key) && gen === _gen) {
      try {
        const batches = await window.__bleDrain(key);
        if (batches && batches.length) {
          const handlers = _notifyHandlers.get(key) || new Set();
          for (const payload of batches) {
            const ev = { target: { value: toDataView(payload) } };
            for (const fn of Array.from(handlers)) {
              try { fn(ev); } catch (e) { console.error('notify handler error', e); }
            }
          }
        }
      } catch (e) { /* ignore during teardown */ }
      await new Promise(r => setTimeout(r, 55));
    }
  }

  class FakeCharacteristic {
    constructor(info) {
      this.uuid = info.uuid;
      this.properties = info.properties || [];
      this.value = null;
    }
    async startNotifications() {
      await window.__bleStartNotify(this.uuid);
      pollNotifications(this.uuid, _gen);
      return this;
    }
    addEventListener(type, fn) {
      if (type !== 'characteristicvaluechanged') return;
      const key = this.uuid.toLowerCase();
      if (!_notifyHandlers.has(key)) _notifyHandlers.set(key, new Set());
      _notifyHandlers.get(key).add(fn);
    }
    removeEventListener(type, fn) {
      if (type !== 'characteristicvaluechanged') return;
      const s = _notifyHandlers.get(this.uuid.toLowerCase());
      if (s) s.delete(fn);
    }
    async writeValue(value) { await window.__bleWrite(this.uuid, bytesFrom(value), true); }
    async writeValueWithResponse(value) { await window.__bleWrite(this.uuid, bytesFrom(value), true); }
    async writeValueWithoutResponse(value) { await window.__bleWrite(this.uuid, bytesFrom(value), false); }
    async readValue() {
      const arr = await window.__bleRead(this.uuid);
      const dv = toDataView(arr);
      this.value = dv;
      return dv;
    }
  }

  class FakeService {
    constructor(info) {
      this.uuid = info.uuid;
      this._chars = new Map();
      for (const c of (info.characteristics || [])) {
        this._chars.set(c.uuid.toLowerCase(), new FakeCharacteristic(c));
      }
    }
    async getCharacteristic(uuid) {
      const c = this._chars.get(String(uuid).toLowerCase());
      if (!c) throw new Error('Characteristic not found: ' + uuid);
      return c;
    }
  }

  class FakeServer {
    constructor(info) {
      this.connected = true;
      this._services = new Map();
      for (const s of (info.services || [])) {
        this._services.set(s.uuid.toLowerCase(), new FakeService(s));
      }
    }
    async getPrimaryService(uuid) {
      const s = this._services.get(String(uuid).toLowerCase());
      if (!s) throw new Error('Service not found: ' + uuid);
      return s;
    }
    disconnect() {
      this.connected = false;
      if (_currentDevice) _currentDevice.gatt.connected = false;
      try { window.__bleDisconnect(); } catch (e) {}
      if (_currentDevice && _currentDevice._ongattdisconnected) _currentDevice._ongattdisconnected();
    }
  }

  class FakeDevice {
    constructor(info) {
      this.id = info.id;
      this.name = info.name;
      this.gatt = {
        connected: false,
        connect: async () => { this._server = new FakeServer(info); this.gatt.connected = true; return this._server; },
        disconnect: () => { if (this._server) this._server.disconnect(); }
      };
      this._ongattdisconnected = null;
    }
    addEventListener(type, fn) { if (type === 'gattserverdisconnected') this._ongattdisconnected = fn; }
    removeEventListener(type, fn) { if (type === 'gattserverdisconnected' && this._ongattdisconnected === fn) this._ongattdisconnected = null; }
  }

  // Watch the real link: when Bleak drops (e.g. board reboot mid-OTA), fire
  // gattserverdisconnected so the UI's reconnect logic behaves for real.
  (function monitor() {
    let wasConnected = false;
    setInterval(async () => {
      try {
        const up = await window.__bleIsConnected();
        if (wasConnected && !up && _currentDevice && _currentDevice.gatt.connected) {
          _currentDevice.gatt.connected = false;
          if (_currentDevice._ongattdisconnected) _currentDevice._ongattdisconnected();
        }
        wasConnected = !!up;
      } catch (e) { /* ignore */ }
    }, 700);
  })();

  navigator.bluetooth = {
    getAvailability: async () => true,
    requestDevice: async (opts) => {
      _gen++;                    // invalidate old polling loops
      resetShimState();
      const info = await window.__bleScanConnect(JSON.stringify(opts || {}));
      _currentDevice = new FakeDevice(info);
      return _currentDevice;
    }
  };
  console.log('[ble-shim] navigator.bluetooth shim installed');
})();
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--name', default='NAVLink')
    ap.add_argument('--port', type=int, default=4178)
    ap.add_argument('--url', default=None)
    ap.add_argument('--pass', dest='password', default='esp32admin',
                    help='admin password to seed into localStorage (default: esp32admin)')
    ap.add_argument('--install', action='store_true', help='run the hosted firmware update over BLE')
    ap.add_argument('--headed', action='store_true')
    ap.add_argument('--timeout', type=int, default=900)
    ap.add_argument('--screenshot', default='/tmp/opencode/halmet-e2e.png')
    args = ap.parse_args()

    # --- dev server ---
    server = subprocess.Popen(['node', DEVSERVER, 'none', str(args.port)],
                              cwd=os.path.join(ROOT, 'lib', 'halmetWeb'),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def _drain():
        for line in server.stdout:
            sys.stdout.write('[dev] ' + line)
    threading.Thread(target=_drain, daemon=True).start()

    url = args.url or f'http://localhost:{args.port}/'
    ready = False
    t0 = time.time()
    while time.time() - t0 < 15:
        try:
            import urllib.request
            urllib.request.urlopen(url, timeout=1).read()
            ready = True
            break
        except Exception:
            time.sleep(0.3)
    if not ready:
        print('dev server not ready', file=sys.stderr)
        server.kill()
        sys.exit(2)

    worker = BleWorker(args.name)

    from playwright.sync_api import sync_playwright
    os.environ['LD_LIBRARY_PATH'] = LIBPATH + ':' + os.environ.get('LD_LIBRARY_PATH', '')
    os.environ.setdefault('FONTCONFIG_PATH', FONTCONF)
    os.environ.setdefault('FONTCONFIG_SYSROOT', _CHROME_ROOT)

    with sync_playwright() as p:
        browser = p.chromium.launch(executable_path=CHROME, headless=not args.headed,
                                    args=['--no-sandbox', '--disable-gpu', '--disable-dev-shm-usage',
                                          '--single-process', '--no-zygote'])
        context = browser.new_context(ignore_https_errors=True)
        page = context.new_page()

        page.on('console', lambda msg: print(f'[browser:{msg.type}] {msg.text}'))
        page.on('pageerror', lambda err: print(f'[pageerror] {err}'))
        page.on('dialog', lambda d: (print('[dialog]', d.type, repr(d.message[:120])), d.accept()))

        # --- expose Bleak-backed functions ---
        def ble_scan_connect(_opts_json):
            print('[bridge] scanning+connecting to BLE device...')
            info = worker.scan_and_connect()
            print('[bridge] connected:', info['name'], info['id'],
                  'mtu=', info.get('mtu'), 'services=', len(info['services']))
            return info
        def ble_write(uuid, data, response=True):
            worker.write(uuid, data, response=response)
            return True
        def ble_read(uuid):
            return worker.read(uuid)
        def ble_start_notify(uuid):
            worker.start_notify(uuid)
            return True
        def ble_drain(uuid):
            return worker.drain_notifications(uuid)
        def ble_is_connected():
            return worker.is_connected()
        def ble_disconnect():
            worker.disconnect()
            return True

        page.expose_function('__bleScanConnect', ble_scan_connect)
        page.expose_function('__bleWrite', ble_write)
        page.expose_function('__bleRead', ble_read)
        page.expose_function('__bleStartNotify', ble_start_notify)
        page.expose_function('__bleDrain', ble_drain)
        page.expose_function('__bleIsConnected', ble_is_connected)
        page.expose_function('__bleDisconnect', ble_disconnect)

        page.add_init_script(INIT_SCRIPT)
        print('[e2e] opening', url)
        page.goto(url, wait_until='load', timeout=30000)
        page.wait_for_timeout(800)

        # seed the admin password so OTA auth doesn't need the modal
        if args.password:
            page.evaluate("pw => { try { localStorage.setItem('adminPass', pw); } catch (e) {} }",
                          args.password)

        # --- connect ---
        print('[e2e] clicking Connect BLE')
        page.locator('button:has-text("Connect BLE")').first.click()
        try:
            page.wait_for_function("""() => {
                const el = document.querySelector('.status-version');
                return el && el.textContent && el.textContent.trim() !== '---';
            }""", timeout=30000)
        except Exception as e:
            print('[e2e] status not ready:', e)

        version = page.evaluate("() => { const el = document.querySelector('.status-version'); return el ? el.textContent : null; }")
        fwtype = page.evaluate("() => { const el = document.querySelector('.status-fwtype'); return el ? el.textContent : null; }")
        ble_status = page.evaluate("() => { const el = document.getElementById('bleStatus'); return el ? el.textContent : null; }")
        print('[e2e] bleStatus=', ble_status, '| version=', version, '| fwtype=', fwtype)

        # --- update tab: check hosted firmware ---
        page.locator('.tab[data-page="updatePage"]').click()
        page.wait_for_timeout(400)
        if page.locator('#hostedCheckBtn').count() > 0:
            page.locator('#hostedCheckBtn').click()
            page.wait_for_timeout(1500)
        latest = page.evaluate("() => { const el=document.getElementById('hostedLatestVersion'); return el?el.textContent:null; }")
        hstatus = page.evaluate("() => { const el=document.getElementById('hostedUpdateStatus'); return el?el.textContent:null; }")
        print('[e2e] latest=', latest)
        print('[e2e] hosted status=', hstatus)

        # --- optional: run the real OTA ---
        if args.install:
            print('[e2e] clicking Install from web (real BLE OTA via browser JS)...')
            page.locator('#hostedUpdateBtn').click()
            t0 = time.time()
            last = None
            reconnected = False
            while time.time() - t0 < args.timeout:
                hstatus = page.evaluate("() => { const el=document.getElementById('hostedUpdateStatus'); return el?el.textContent:null; }")
                if hstatus != last:
                    print('[e2e] status:', hstatus)
                    last = hstatus
                # board rebooted -> link dropped -> reconnect (with retries; the
                # board needs a few seconds to reboot and resume advertising)
                if not reconnected and hstatus and ('Upload accepted' in hstatus or 'rebooting' in hstatus.lower()):
                    print('[e2e] upload accepted - waiting for board reboot, then reconnecting...')
                    for attempt in range(12):
                        time.sleep(4)
                        if page.evaluate("() => !!(window.halmetBle && window.halmetBle.isConnected())"):
                            continue  # disconnect event not seen yet (or already back)
                        try:
                            print('[e2e] reconnect attempt %d ...' % (attempt + 1))
                            page.locator('button:has-text("Connect BLE")').first.click(timeout=5000)
                            page.wait_for_function(
                                "() => !!(window.halmetBle && window.halmetBle.isConnected())",
                                timeout=14000)
                            reconnected = True
                            print('[e2e] reconnected')
                            break
                        except Exception as e:
                            print('[e2e] reconnect attempt %d failed: %s' % (attempt + 1, e))
                if reconnected:
                    try:
                        page.wait_for_function("""() => {
                            const el = document.querySelector('.status-version');
                            return el && el.textContent && el.textContent.trim() !== '---';
                        }""", timeout=30000)
                    except Exception:
                        pass
                    version = page.evaluate("() => { const el = document.querySelector('.status-version'); return el ? el.textContent : null; }")
                    print('[e2e] version after reconnect:', version)
                    break
                if hstatus and hstatus.startswith('Update failed'):
                    break
                page.wait_for_timeout(1500)

            print('[e2e] final status:', page.evaluate("() => { const el=document.getElementById('hostedUpdateStatus'); return el?el.textContent:null; }"))
            print('[e2e] final version:', page.evaluate("() => { const el = document.querySelector('.status-version'); return el ? el.textContent : null; }"))

        page.screenshot(path=args.screenshot, full_page=True)
        print('[e2e] screenshot:', args.screenshot)
        browser.close()

    server.terminate()
    try:
        server.wait(timeout=3)
    except Exception:
        server.kill()
    print('[e2e] done')


if __name__ == '__main__':
    main()
