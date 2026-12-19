#!/usr/bin/env python3
"""
halmet_flash - HALMET firmware upload tool (USB or BLE).

Auto-detects the link: if a USB serial port is present it does a fast
platformio/esptool upload; otherwise it falls back to BLE OTA using the
halmetBleOtatask protocol (CTRL f1b7c6d3 JSON commands + DATA f1b7c6d4 raw
chunks). The BLE flow is the same one proven end-to-end over multiple
update cycles: capabilities check, salt-based admin hash auth, chunked
write-with-response streaming, image verification on the board, reboot,
reconnect and post-reboot verification.

Usage:
  halmet_flash.py [firmware.bin]        # auto: USB if a port exists, else BLE
  halmet_flash.py --ble [firmware.bin]  # force BLE OTA
  halmet_flash.py --usb [firmware.bin]  # force USB upload (fails if no port)
  halmet_flash.py --scan-only           # BLE: discover + report, no upload

Options:
  --pass PASSWORD   admin password (default: $HALMET_PASS, else 'esp32admin')
  --serial          also capture the serial console during a BLE upload
                    (proves the reboot reason; needs a free USB serial port)
  --no-verify       skip post-upload reconnect verification (BLE)
  --project DIR     repo root (default: derived from this file's location)

Requires: python3 + `bleak` for BLE mode (USB mode needs platformio).
Example:
  /tmp/bletest/bin/python lib/halmetBleOtatask/tools/halmet_flash.py
"""
import argparse
import asyncio
import glob
import hashlib
import json
import os
import struct
import subprocess
import sys
import threading
import time

from bleak import BleakClient, BleakScanner, BleakError

API_SERVICE = "f1b7c6d0-4e77-4d32-9a5d-6de7a1b4c801"
API_CHAR = "f1b7c6d1-4e77-4d32-9a5d-6de7a1b4c801"
# OTA characteristics live under the API service (no separate service)
OTA_CTRL = "f1b7c6d3-4e77-4d32-9a5d-6de7a1b4c801"
OTA_DATA = "f1b7c6d4-4e77-4d32-9a5d-6de7a1b4c801"

DEFAULT_PASS = "esp32admin"


def repo_root():
    # .../lib/halmetBleOtatask/tools/halmet_flash.py -> repo root
    return os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))


def default_firmware(root):
    return os.path.join(root, ".pio", "build", "halmet-ble", "firmware.bin")


def find_usb_port():
    for pattern in ("/dev/cu.usbserial*", "/dev/cu.usbmodem*"):
        ports = sorted(glob.glob(pattern))
        if ports:
            return ports[0]
    return None


def frame(payload: bytes) -> bytes:
    """3-byte framing used by halmetBleApitask: [0][len lo][len hi][json]."""
    return b"\x00" + struct.pack("<H", len(payload)) + payload


class FrameParser:
    """Reassembles chunked, framed API responses (mirrors ble-transport.js)."""

    def __init__(self, loop):
        self.loop = loop
        self.buf = bytearray()
        self.header = False
        self.expected = 0
        self.pending = {}
        self.n = 0

    def feed(self, chunk: bytes):
        self.buf.extend(chunk)
        while True:
            if not self.header:
                if len(self.buf) < 3:
                    return
                if self.buf[0] != 0:
                    self.buf.clear()
                    return
                self.expected = self.buf[1] | (self.buf[2] << 8)
                del self.buf[:3]
                self.header = True
            if len(self.buf) < self.expected:
                return
            payload = bytes(self.buf[:self.expected])
            del self.buf[:self.expected]
            self.header = False
            self.expected = 0
            try:
                env = json.loads(payload.decode())
            except Exception as e:
                print("[api] bad response:", e)
                continue
            fut = self.pending.pop(env.get("id"), None)
            if fut and not fut.done():
                self.loop.call_soon_threadsafe(fut.set_result, env)


class SerialCapture:
    def __init__(self, port):
        import serial
        self.ser = serial.Serial(port, 115200, timeout=0.4)
        self.buf = bytearray()
        self._stop = False
        self._t = threading.Thread(target=self._run, daemon=True)
        self._t.start()

    def _run(self):
        while not self._stop:
            try:
                data = self.ser.read(2048)
                if data:
                    self.buf.extend(data)
            except Exception:
                break

    def text(self):
        return self.buf.decode("utf-8", errors="replace")

    def close(self):
        self._stop = True
        self._t.join(timeout=2)
        self.ser.close()


def match(d, ad):
    # key on the API service UUID (stable); names can be NAVLinkBlue-XXXX or HALMET-API
    if API_SERVICE in [str(u).lower() for u in (ad.service_uuids or [])]:
        return True
    name = (ad.local_name or d.name or "") or ""
    return name.startswith("NAVLinkBlue") or name.startswith("HALMET")


async def find_device(timeout=12):
    devices = await BleakScanner.discover(timeout=timeout, return_adv=True)
    for d, ad in devices.values():
        if match(d, ad):
            return d
    return None


class Api:
    """Framed JSON API over the f1b7c6d1 characteristic."""

    def __init__(self, client, loop):
        self.client = client
        self.loop = loop
        self.parser = FrameParser(loop)
        self.chunk = 20  # safe for any MTU until status reports the real one

    async def start(self):
        await self.client.start_notify(API_CHAR, self._on_notify)

    def _on_notify(self, _char, data: bytearray):
        self.parser.feed(bytes(data))

    async def request(self, cmd, args=None, timeout=15):
        self.parser.n += 1
        rid = "py-%d" % self.parser.n
        payload = json.dumps(dict({"cmd": cmd, "id": rid}, **(args or {}))).encode()
        f = frame(payload)
        fut = self.loop.create_future()
        self.parser.pending[rid] = fut
        for off in range(0, len(f), self.chunk):
            await self.client.write_gatt_char(API_CHAR, f[off:off + self.chunk], response=True)
        return await asyncio.wait_for(fut, timeout)


class OtaCtrl:
    """JSON control channel over the OTA CTRL characteristic (notify = reply)."""

    def __init__(self, client, loop):
        self.client = client
        self.loop = loop
        self.pending = None

    async def start(self):
        await self.client.start_notify(OTA_CTRL, self._on_notify)

    def _on_notify(self, _char, data: bytearray):
        try:
            env = json.loads(bytes(data).decode())
        except Exception:
            return
        fut, self.pending = self.pending, None
        if fut and not fut.done():
            self.loop.call_soon_threadsafe(fut.set_result, env)

    async def command(self, cmd, args=None, timeout=90):
        payload = json.dumps(dict({"cmd": cmd}, **(args or {}))).encode()
        fut = self.loop.create_future()
        self.pending = fut
        await self.client.write_gatt_char(OTA_CTRL, payload, response=True)
        return await asyncio.wait_for(fut, timeout)


def as_obj(value):
    if isinstance(value, str):
        try:
            return json.loads(value)
        except Exception:
            return {}
    return value or {}


async def ble_upload(fw_path, password, verify=True, serial_capture=False):
    """Full BLE OTA flow. Returns True on success."""
    with open(fw_path, "rb") as fh:
        fw = fh.read()
    print("firmware: %s (%d bytes)" % (fw_path, len(fw)))

    ser = None
    if serial_capture:
        port = find_usb_port()
        if port:
            ser = SerialCapture(port)
            print("serial capture on %s" % port)
        else:
            print("--serial requested but no USB serial port - skipping")

    loop = asyncio.get_running_loop()
    print("scanning for device ...")
    device = await find_device()
    if not device:
        print("FAIL: no HALMET/NAVLinkBlue device found")
        return False
    print("found device %s (%s)" % (device.address, device.name or "?"))

    async with BleakClient(device) as client:
        mtu = getattr(client, "mtu_size", 0) or 0
        print("connected (mtu=%d)" % mtu)

        # OTA characteristics live under the API service; macOS CoreBluetooth
        # can serve a stale GATT cache - retry discovery once.
        ctrl = data = None
        for attempt in range(2):
            ctrl = client.services.get_characteristic(OTA_CTRL)
            data = client.services.get_characteristic(OTA_DATA)
            if ctrl is not None and data is not None:
                break
            print("OTA characteristics not visible (attempt %d) - reconnecting to refresh cache"
                  % (attempt + 1))
            await client.disconnect()
            await asyncio.sleep(1)
            await client.connect()
        if ctrl is None or data is None:
            print("FAIL: OTA CTRL/DATA characteristics not found - board runs "
                  "OLD firmware without halmetBleOtatask.")
            return False
        print("OTA characteristics discovered (CTRL+DATA on API service)")

        api = Api(client, loop)
        ota = OtaCtrl(client, loop)
        await api.start()
        await ota.start()

        env = await api.request("capabilities")
        caps = as_obj(env.get("data"))
        if caps.get("bleOta") != "true":
            print("FAIL: bleOta capability missing (caps=%r)" % caps)
            return False
        print("capabilities.bleOta = 'true'")

        env = await api.request("status")
        status = as_obj(env.get("data"))
        salt = status.get("salt") or ""
        board_mtu = status.get("mtu") or env.get("mtu") or mtu or 185
        api.chunk = max(20, min(board_mtu - 3, 512))
        print("version before: %r (mtu=%d, salt=%r)"
              % (status.get("version"), board_mtu, salt))

        # same algorithm as web/index.js verifyPass: MD5(salt + password);
        # the board retries the 8-second time window 5x, so latency is fine
        admin_hash = hashlib.md5((salt + password).encode()).hexdigest() if salt else ""
        env = await ota.command("otaBegin", {"size": len(fw), "_hash": admin_hash})
        print("otaBegin:", env)
        if not env.get("ok"):
            print("FAIL otaBegin:", env)
            return False

        # 4. stream with bounded retries. Fast mode (bleOtaFast capability):
        # write-without-response bursts paced by otaStatus polls (the CTRL
        # write serialises against queued DATA writes, so each poll is an
        # accurate checkpoint); slow mode: write-with-response per chunk.
        chunk = max(20, min(board_mtu - 3, 512))
        total = len(fw)
        fast = caps.get("bleOtaFast") == "true"
        img_hash = hashlib.sha256(fw).hexdigest() if fast else None
        # bursts of ~16 chunks: the board's NimBLE rx pool holds ~50 packets
        # and its flash-write rate is comparable to the client's send rate -
        # much bigger bursts overflow the pool and drop the tail. The otaStatus
        # wait between bursts paces the board; the imgHash gate is the backstop.
        burst = chunk * 16
        print("streaming mode: %s" % ("fast (burst+poll+hash)" if fast
                                       else "slow (write-with-response)"))

        streamed = False
        for attempt in range(1, 4):
            try:
                if fast:
                    sent = 0
                    resumes = 0
                    t0 = time.time()
                    while sent < total:
                        end = min(sent + burst, total)
                        for off in range(sent, end, chunk):
                            await client.write_gatt_char(OTA_DATA, fw[off:off + chunk],
                                                         response=False)
                        sent = end
                        env = await ota.command("otaStatus")
                        waited = 0.0
                        # tight catch-up polling: the board is typically a
                        # burst behind (flash writes); a long sleep here
                        # dominated the per-burst cost
                        while env.get("written", 0) < sent and waited < 5.0:
                            await asyncio.sleep(0.015)
                            env = await ota.command("otaStatus")
                            waited += 0.015
                        written = env.get("written", 0)
                        if env.get("error"):
                            raise RuntimeError("otaStatus error: %s" % env.get("error"))
                        if written < sent:
                            # tail drops (rx-pool overflow): the board's
                            # written offset is intact - rewind and resend
                            # the dropped tail (bounded; a false resume can
                            # only duplicate bytes, which the imgHash gate
                            # rejects at otaEnd)
                            if resumes >= 5 or written % chunk != 0 or written > sent:
                                raise RuntimeError("board stalled at %s/%s"
                                                   % (written, sent))
                            resumes += 1
                            print("  tail drop - resuming from %d/%d" % (written, sent))
                            sent = written
                        el = time.time() - t0
                        print("  %6.1f%%  %8d/%d  %.1f KiB/s"
                              % (sent * 100.0 / total, sent, total,
                                 sent / 1024.0 / el if el else 0))
                else:
                    t0 = time.time()
                    last = t0
                    for off in range(0, total, chunk):
                        await client.write_gatt_char(OTA_DATA, fw[off:off + chunk],
                                                     response=True)
                        done = min(off + chunk, total)
                        now = time.time()
                        if done >= total or now - last >= 5.0:
                            last = now
                            el = now - t0
                            print("  %6.1f%%  %8d/%d  %.1f KiB/s"
                                  % (done * 100.0 / total, done, total,
                                     done / 1024.0 / el if el else 0))
                streamed = True
                break
            except Exception as e:
                if attempt == 3:
                    print("FAIL: streaming failed:", e)
                    return False
                print("stream attempt %d failed (%s) - restarting" % (attempt, e))
                await ota.command("otaAbort")
                # refresh the salt: the board's checkPass window (~32 s) has
                # expired by now
                st = as_obj((await api.request("status")).get("data"))
                retry_salt = st.get("salt") or ""
                retry_hash = (hashlib.md5((retry_salt + password).encode()).hexdigest()
                              if retry_salt else "")
                env = await ota.command("otaBegin", {"size": len(fw), "_hash": retry_hash})
                if not env.get("ok"):
                    print("FAIL otaBegin on retry:", env)
                    return False

        env = await ota.command("otaStatus")
        print("otaStatus:", env)
        if env.get("written") != total or not env.get("active") or env.get("error"):
            print("FAIL: upload state mismatch")
            return False

        # a disconnect right after otaEnd is the EXPECTED outcome (the board
        # reboots ~800ms later, once the response had time to flush)
        end_args = {"imgHash": img_hash} if img_hash else {}
        try:
            env = await ota.command("otaEnd", end_args, timeout=120)
        except BleakError as e:
            print("otaEnd write ended with: %s - treating as reboot signal" % e)
            env = {"ok": True, "cmd": "otaEnd", "note": "disconnect (board rebooting)"}
        print("otaEnd:", env)
        if not env.get("ok"):
            print("FAIL otaEnd:", env)
            return False

    if not verify:
        print("RESULT: PASS (upload done, verification skipped)")
        return True

    print("upload verified - waiting for board to reboot ...")
    await asyncio.sleep(6)
    device2 = None
    for attempt in range(12):
        device2 = await find_device(timeout=8)
        if device2:
            break
        print("  still waiting for reboot ... (%d)" % (attempt + 1))
        await asyncio.sleep(4)
    if not device2:
        print("FAIL: device did not come back after OTA reboot")
        return False
    print("device is back: %s" % (device2.name or "?"))

    ok = False
    for attempt in range(3):
        try:
            async with BleakClient(device2) as client2:
                api2 = Api(client2, loop)
                ota2 = OtaCtrl(client2, loop)
                await api2.start()
                await ota2.start()
                env = await api2.request("status")
                print("version after: %r" % as_obj(env.get("data")).get("version"))
                env = await ota2.command("otaStatus")
                print("otaStatus after reboot:", env)
                ok = (not env.get("active")) and not env.get("error")
            break
        except (BleakError, asyncio.TimeoutError) as e:
            print("verification attempt %d failed: %s - retrying in 4s"
                  % (attempt + 1, e))
            await asyncio.sleep(4)
            device2 = await find_device(timeout=8) or device2

    if ser:
        time.sleep(1)
        text = ser.text()
        ser.close()
        for line in text.splitlines():
            if "RestartMon" in line or "reason=" in line:
                print("[serial] %s" % line.strip())
        if "reason=software" in text:
            print("serial proof: esp_restart (reason=software) confirmed")

    print("RESULT:", "PASS" if ok else "FAIL")
    return ok


def usb_upload(fw_path, project):
    """Flash over USB via platformio (the fast dev loop)."""
    port = find_usb_port()
    if not port:
        print("FAIL: no USB serial port found (use --ble for BLE OTA)")
        return False
    print("USB port: %s - running platformio upload ..." % port)
    cmd = ["pio", "run", "-e", "halmet-ble", "-t", "upload", "--upload-port", port]
    print("cmd: %s (in %s)" % (" ".join(cmd), project))
    rc = subprocess.call(cmd, cwd=project)
    print("RESULT:", "PASS" if rc == 0 else "FAIL (pio exit %d)" % rc)
    return rc == 0


def main():
    ap = argparse.ArgumentParser(description="HALMET firmware upload (USB or BLE)")
    ap.add_argument("firmware", nargs="?", default=None,
                    help="firmware.bin (default: .pio/build/halmet-ble/firmware.bin)")
    ap.add_argument("--ble", action="store_true", help="force BLE OTA")
    ap.add_argument("--usb", action="store_true", help="force USB upload")
    ap.add_argument("--scan-only", action="store_true",
                    help="BLE: discover + report the board, no upload")
    ap.add_argument("--pass", dest="password",
                    default=os.environ.get("HALMET_PASS", DEFAULT_PASS),
                    help="admin password (default: $HALMET_PASS or 'esp32admin')")
    ap.add_argument("--serial", action="store_true",
                    help="capture serial console during BLE upload")
    ap.add_argument("--no-verify", action="store_true",
                    help="skip post-upload reconnect verification (BLE)")
    ap.add_argument("--project", default=repo_root(), help="repo root")
    args = ap.parse_args()

    root = os.path.abspath(args.project)
    fw_path = args.firmware or default_firmware(root)
    if not os.path.exists(fw_path):
        print("FAIL: firmware not found: %s (build it first: pio run -e halmet-ble)" % fw_path)
        return 2

    if args.scan_only:
        async def scan():
            dev = await find_device()
            if not dev:
                print("no HALMET device found")
                return 1
            print("found: %s (%s)" % (dev.address, dev.name or "?"))
            return 0
        return asyncio.run(scan())

    use_ble = args.ble
    use_usb = args.usb
    if not use_ble and not use_usb:
        # auto: prefer USB when a port exists, fall back to BLE
        if find_usb_port():
            use_usb = True
            print("(USB port detected - using USB; use --ble to force BLE OTA)")
        else:
            use_ble = True
            print("(no USB port - falling back to BLE OTA)")

    if use_usb:
        return 0 if usb_upload(fw_path, root) else 1
    return 0 if asyncio.run(ble_upload(fw_path, args.password,
                                       verify=not args.no_verify,
                                       serial_capture=args.serial)) else 1


if __name__ == "__main__":
    sys.exit(main())