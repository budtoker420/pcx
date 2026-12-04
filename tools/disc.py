"""Read files from a PlayStation disc image (.cue/.bin, raw 2352-byte sectors).

Only used on the user's own disc at build time; nothing read here is stored in
the project.
"""
import os
import struct
import sys

SECTOR = 2352


def resolve_bin(path):
    """Path of the .bin for a .cue (first FILE entry) or the .bin itself."""
    if path.lower().endswith('.cue'):
        base = os.path.dirname(os.path.abspath(path))
        with open(path, 'r', errors='replace') as f:
            for line in f:
                line = line.strip()
                if line.upper().startswith('FILE') and '"' in line:
                    return os.path.join(base, line.split('"')[1])
        sys.exit('error: no FILE entry in the .cue sheet')
    return os.path.abspath(path)


class Disc:
    def __init__(self, image):
        self.bin_path = resolve_bin(image)
        if not os.path.exists(self.bin_path):
            sys.exit(f'error: disc image not found: {self.bin_path}')
        self.f = open(self.bin_path, 'rb')

    def user(self, lba):
        """2048 user bytes of a sector (mode 1 or mode 2 form 1)."""
        self.f.seek(lba * SECTOR)
        raw = self.f.read(SECTOR)
        if len(raw) != SECTOR:
            sys.exit('error: disc image is truncated or not a raw 2352-byte BIN')
        return raw[24:24 + 2048] if raw[15] == 2 else raw[16:16 + 2048]

    def _dir(self, lba, size):
        out = {}
        for s in range((size + 2047) // 2048):
            d = self.user(lba + s)
            i = 0
            while i < 2048 and d[i]:
                ln = d[i]
                nm = d[i + 33:i + 33 + d[i + 32]].decode('ascii', 'replace').split(';')[0]
                if nm not in ('\x00', '\x01'):
                    out[nm.upper()] = (struct.unpack_from('<I', d, i + 2)[0],
                                       struct.unpack_from('<I', d, i + 10)[0],
                                       bool(d[i + 25] & 2))
                i += ln
        return out

    def find(self, name):
        """(lba, size) of a file; `name` may contain \\ or / separated folders."""
        pvd = self.user(16)
        if pvd[1:6] != b'CD001':
            sys.exit('error: not a PlayStation data disc (no ISO9660 volume)')
        lba, size = struct.unpack_from('<I', pvd, 158)[0], struct.unpack_from('<I', pvd, 166)[0]
        parts = [p for p in name.replace('/', '\\').split('\\') if p]
        for n, part in enumerate(parts):
            ent = self._dir(lba, size).get(part.upper())
            if ent is None:
                sys.exit(f'error: {name} not found on the disc')
            lba, size, is_dir = ent
            if n < len(parts) - 1 and not is_dir:
                sys.exit(f'error: {name}: {part} is not a folder')
        return lba, size

    def read(self, lba, size, offset=0, length=None):
        """Bytes [offset, offset+length) of the file at (lba, size)."""
        if length is None:
            length = size - offset
        length = max(0, min(length, size - offset))
        out = bytearray()
        s = lba + offset // 2048
        skip = offset % 2048
        while len(out) < skip + length:
            out += self.user(s)
            s += 1
        return bytes(out[skip:skip + length])

    def read_file(self, name):
        lba, size = self.find(name)
        return self.read(lba, size)
