"""Extract the ISO9660 filesystem from a PS1 MODE2/2352 BIN image.

Usage: python extract_disc.py <image.bin> <out_dir>
"""
import os
import struct
import sys

SECTOR = 2352


def read_sector(f, lba):
    f.seek(lba * SECTOR)
    raw = f.read(SECTOR)
    mode = raw[15]
    if mode == 1:
        return raw[16:16 + 2048], raw
    # Mode 2: subheader at 16..23, submode bit 5 = form 2
    submode = raw[18]
    if submode & 0x20:
        return raw[24:24 + 2324], raw
    return raw[24:24 + 2048], raw


def read_extent(f, lba, size):
    out = bytearray()
    while len(out) < size:
        data, _ = read_sector(f, lba)
        out += data[:2048]
        lba += 1
    return bytes(out[:size])


def parse_dir(f, lba, size, path, out, listing):
    data = read_extent(f, lba, size)
    i = 0
    while i < len(data):
        ln = data[i]
        if ln == 0:
            i = (i // 2048 + 1) * 2048
            continue
        rec = data[i:i + ln]
        ext_lba = struct.unpack_from('<I', rec, 2)[0]
        ext_size = struct.unpack_from('<I', rec, 10)[0]
        flags = rec[25]
        nlen = rec[32]
        name = rec[33:33 + nlen]
        i += ln
        if name in (b'\x00', b'\x01'):
            continue
        name = name.decode('ascii').split(';')[0]
        full = os.path.join(path, name)
        if flags & 2:
            os.makedirs(os.path.join(out, full), exist_ok=True)
            parse_dir(f, ext_lba, ext_size, full, out, listing)
        else:
            listing.append((full, ext_lba, ext_size))
            with open(os.path.join(out, full), 'wb') as o:
                o.write(read_extent(f, ext_lba, ext_size))


def main():
    img, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    with open(img, 'rb') as f:
        pvd, _ = read_sector(f, 16)
        assert pvd[1:6] == b'CD001', 'no ISO9660 PVD'
        root = pvd[156:156 + 34]
        rlba = struct.unpack_from('<I', root, 2)[0]
        rsize = struct.unpack_from('<I', root, 10)[0]
        listing = []
        parse_dir(f, rlba, rsize, '', out, listing)
    with open(os.path.join(out, '_listing.txt'), 'w') as o:
        for name, lba, size in listing:
            line = f'{name:40s} lba={lba:7d} size={size:10d}'
            print(line)
            o.write(line + '\n')


if __name__ == '__main__':
    main()
