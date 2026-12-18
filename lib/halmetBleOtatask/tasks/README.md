# halmetBleOtatask tasks

Dev tooling for the HALMET BLE OTA stack. Nothing in here is built into the
firmware - these run on the dev machine / boat laptop.

## halmet_flash.py - firmware upload (USB or BLE)

Auto-detects the link: if a USB serial port exists it runs a platformio
upload (the fast dev loop); otherwise it falls back to BLE OTA using the
proven halmetBleOtatask protocol (salt+password auth, fast-mode burst+poll
streaming with an imgHash boot-switch gate, disconnect-tolerant otaEnd,
reboot wait, reconnect verification).

```
# auto (USB if a port exists, else BLE)
python3 halmet_flash.py [firmware.bin]

# force one transport
python3 halmet_flash.py --ble [firmware.bin]
python3 halmet_flash.py --usb [firmware.bin]

# discover the board only
python3 halmet_flash.py --scan-only

# options: --pass PASSWORD (or $HALMET_PASS), --serial (capture console,
# proves reason=software), --no-verify, --project DIR
```

Default firmware: `<repo>/.pio/build/halmet-ble/firmware.bin`.

### Python deps (BLE mode)

```
python3 -m venv ~/venvs/halmet
~/venvs/halmet/bin/pip install -r requirements.txt
~/venvs/halmet/bin/python halmet_flash.py --scan-only
```

USB mode needs platformio (`pio`) on PATH and runs from the repo root
(auto-detected from this file's location).

## gatt_dump.py (lives in lib/halmetBleApitask/tasks/)

Dumps the board's GATT tree - use when verifying service/characteristic
layout after firmware changes.