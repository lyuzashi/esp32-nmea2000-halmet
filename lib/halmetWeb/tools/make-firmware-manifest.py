#!/usr/bin/env python3
"""Generate firmware.json metadata next to a built HALMET update binary.

Usage:
  python3 lib/halmetWeb/tools/make-firmware-manifest.py \
    --bin .pio/build/halmet-ble/halmet-ble-dev20261222-update.bin \
    --out .pio/build/halmet-ble/firmware.json

The web UI fetches firmware.json (same origin) and uses `version` for comparison
(board version comes from the BLE status API) and `url` as the firmware image to
download before BLE OTA upload.
"""
import argparse, json, os, re, sys

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--bin', required=True, help='firmware update .bin path')
    ap.add_argument('--out', help='output firmware.json path (default: alongside bin)')
    ap.add_argument('--url', help='url/filename to publish in manifest (default: basename of bin)')
    ap.add_argument('--version', help='version string (default: parsed from filename)')
    ap.add_argument('--fwtype', default='halmet-ble')
    ap.add_argument('--base-url', default='', help='optional base URL prefix for url')
    args = ap.parse_args()

    bin_path = args.bin
    if not os.path.isfile(bin_path):
        print('bin not found: %s' % bin_path, file=sys.stderr)
        return 2
    name = os.path.basename(bin_path)
    m = re.search(r'(dev\d{8,})', name)
    version = args.version or (m.group(1) if m else None)
    url = args.url or name
    if args.base_url:
        url = args.base_url.rstrip('/') + '/' + url.lstrip('/')
    meta = {
        'version': version,
        'url': url,
        'file': name,
        'fwtype': args.fwtype,
        'size': os.path.getsize(bin_path),
    }
    out = args.out or os.path.join(os.path.dirname(bin_path), 'firmware.json')
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, 'w') as f:
        json.dump(meta, f, indent=2)
        f.write('\n')
    print(out)
    print(json.dumps(meta))
    return 0

if __name__ == '__main__':
    sys.exit(main())
