"""Summarise a PSX_PROFILE=1 run: profile.txt resolved against the .map file.

Usage: python profile.py <build/ID or folder with the exe> [--top N]
(the folder must contain <ID>.map -- or pass --map -- and profile.txt)
"""
import argparse
import bisect
import collections
import glob
import os
import re

CATEGORIES = [
    ('game code (compiled)', re.compile(r'^(f_|ov\d{3}_)[0-9A-F]{8}$')),
    ('interpreter', re.compile(r'^(interp_|exec_one|jump_addr|call_addr|func_lookup|ov_)')),
    ('GTE', re.compile(r'^gte_')),
    ('GPU', re.compile(r'^(gpu_|cmd_|raster|draw_|plot|put|texel|shade|modulate|blend|hv_|run_ops|block_rows|new_op|xfer_|exec_cmd|line_)')),
    ('SPU / audio', re.compile(r'^(spu_|audio_|voice|adsr|xa_)')),
    ('CD-ROM / disc i/o', re.compile(r'^(cdrom_|read_event|cmd_event|_fread|fread|_fseek|_read|__acrt_stdio)')),
    ('memory / DMA / io', re.compile(r'^(io_read|io_write|dma_|mem_|ram_)')),
    ('events / irq / bios', re.compile(r'^(run_events|sched_|bios_|irq_|timers_|vblank_)')),
    ('generated code', re.compile(r'^\(generated code(: \w+)?\)$')),
        ('host / present / pacing', re.compile(r'^(host_|paint|pump_messages|StretchDIBits|wndproc)')),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir')
    ap.add_argument('--map')
    ap.add_argument('--top', type=int, default=25)
    a = ap.parse_args()
    mp = a.map or (glob.glob(os.path.join(a.dir, '*.map')) or [None])[0]
    if not mp:
        raise SystemExit('no .map file; pass --map build/ID/ID.map')
    syms = []
    for ln in open(mp, errors='replace'):
        m = re.match(r'\s*[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s', ln)
        if m:
            syms.append((int(m.group(2), 16) - 0x140000000, m.group(1)))
    syms.sort()
    keys = [s[0] for s in syms]
    per_sym = collections.Counter()
    outside = total = 0
    for ln in open(os.path.join(a.dir, 'profile.txt')):
        off, n = ln.split()
        if off.startswith('code'):   # generated code: 'code' (the VU recompiler's buffer) or 'code:name'
            total += int(n)
            per_sym['(generated code)' if off == 'code' else '(generated code: ' + off[5:] + ')'] += int(n)
            continue
        off, n = int(off, 16), int(n)
        total += n
        if off == 0:
            outside += n
            continue
        i = bisect.bisect_right(keys, off) - 1
        per_sym[syms[i][1] if i >= 0 else '?'] += n
    per_cat = collections.Counter()
    for s, n in per_sym.items():
        for cat, rx in CATEGORIES:
            if rx.search(s):
                per_cat[cat] += n
                break
        else:
            per_cat['other'] += n
    per_cat['outside the exe (OS, drivers, waiting)'] = outside
    print(f'{total} samples (main thread, 1 ms)')
    for cat, n in per_cat.most_common():
        print(f'  {100.0 * n / total:5.1f}%  {cat}')
    print('top symbols:')
    for s, n in per_sym.most_common(a.top):
        print(f'  {100.0 * n / total:5.1f}%  {s}')


if __name__ == '__main__':
    main()
