#!/usr/bin/env python3
"""Generate the HALMET PWA / home-screen icons.

Design: brand-blue (#1f6feb) rounded square with a white 'H' from a 5x7
bitmap - simple, recognizable, no font dependencies. iOS rounds the corners
of apple-touch-icon itself, so the square is drawn crisply.

Outputs (into lib/halmetWeb/assets/):
  apple-touch-icon.png  180x180  (iOS Add-to-Home-Screen icon)
  icon-192.png          192x192  (manifest)
  icon-512.png          512x512  (manifest)

Run:  python3 lib/halmetWeb/tools/make-icons.py
"""
import os
import struct
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
OUT = os.path.join(ROOT, 'lib', 'halmetWeb', 'assets')

GLYPH = [
    '10001',
    '10001',
    '10001',
    '11111',
    '10001',
    '10001',
    '10001',
]
BG = (31, 111, 235, 255)   # #1f6feb brand blue
FG = (255, 255, 255, 255)
TRANS = (0, 0, 0, 0)


def inside_rounded(x, y, size, radius):
    """True when the pixel is inside a rounded-corner square."""
    cx = radius if x < radius else (size - 1 - radius if x >= size - radius else None)
    cy = radius if y < radius else (size - 1 - radius if y >= size - radius else None)
    if cx is not None and cy is not None:
        return (x - cx) ** 2 + (y - cy) ** 2 <= radius * radius
    return True


def render(size):
    radius = int(size * 0.18)
    cell = max(1, int(round(size * 0.11)))
    gw, gh = 5 * cell, 7 * cell
    ox, oy = (size - gw) // 2, (size - gh) // 2

    rows = []
    for y in range(size):
        row = bytearray()
        for x in range(size):
            if not inside_rounded(x, y, size, radius):
                row += bytes(TRANS)
                continue
            if ox <= x < ox + gw and oy <= y < oy + gh:
                col = (x - ox) // cell
                r = (y - oy) // cell
                px = FG if GLYPH[r][col] == '1' else BG
            else:
                px = BG
            row += bytes(px)
        rows.append(bytes(row))
    return rows


def write_png(path, size, rows):
    def chunk(typ, data):
        c = struct.pack('>I', len(data)) + typ + data
        c += struct.pack('>I', zlib.crc32(typ + data) & 0xffffffff)
        return c

    raw = b''.join(b'\x00' + r for r in rows)   # filter type 0 per scanline
    png = b'\x89PNG\r\n\x1a\n'
    png += chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 6, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(raw, 9))
    png += chunk(b'IEND', b'')
    with open(path, 'wb') as f:
        f.write(png)


def main():
    os.makedirs(OUT, exist_ok=True)
    targets = [
        ('apple-touch-icon.png', 180),
        ('icon-192.png', 192),
        ('icon-512.png', 512),
    ]
    for name, size in targets:
        path = os.path.join(OUT, name)
        write_png(path, size, render(size))
        print('wrote %s (%dx%d)' % (path, size, size))


if __name__ == '__main__':
    main()
