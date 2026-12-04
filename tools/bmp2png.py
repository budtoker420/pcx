"""Convert the 32-bit top-down BMP dumps written by the runtime into PNG.

Usage: python bmp2png.py file.bmp [...]
"""
import struct
import sys
import zlib


def convert(path):
    d = open(path, 'rb').read()
    w, h = struct.unpack_from('<ii', d, 18)
    off = struct.unpack_from('<I', d, 10)[0]
    flip = h > 0
    h = abs(h)
    rows = []
    for y in range(h):
        sy = (h - 1 - y) if flip else y
        row = d[off + sy * w * 4: off + (sy + 1) * w * 4]
        out = bytearray(b'\x00')
        for x in range(w):
            b, g, r = row[x * 4], row[x * 4 + 1], row[x * 4 + 2]
            out += bytes((r, g, b))
        rows.append(bytes(out))
    raw = b''.join(rows)

    def chunk(t, data):
        c = struct.pack('>I', len(data)) + t + data
        return c + struct.pack('>I', zlib.crc32(t + data) & 0xFFFFFFFF)

    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b'')
    out = path[:-4] + '.png'
    open(out, 'wb').write(png)
    return out


for p in sys.argv[1:]:
    print(convert(p))
