"""Append main-executable addresses that fell back to the interpreter (from
the runtime log) to extra_funcs.txt so the next build recompiles them.

Usage: python collect_interp.py <spyro2.log> <extra_funcs.txt> <psx.exe>
"""
import re
import struct
import sys

log, extra, exe = sys.argv[1:4]
d = open(exe, 'rb').read()
base, size = struct.unpack_from('<II', d, 0x18)
known = set()
try:
    for ln in open(extra):
        ln = ln.split('#')[0].strip()
        if ln:
            known.add(int(ln, 16))
except FileNotFoundError:
    pass
new = []
for ln in open(log):
    m = re.match(r'interp: enter ([0-9A-F]{8})', ln)
    if m:
        a = int(m.group(1), 16)
        if base <= a < base + size and a not in known:
            known.add(a)
            new.append(a)
with open(extra, 'a') as o:
    for a in new:
        o.write(f'{a:08X}\n')
print(f'added {len(new)} new function entries')
