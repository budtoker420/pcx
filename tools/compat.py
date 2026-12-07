r"""Compatibility run over every disc in the library.

Runs each disc in build\games\ps1 without a window (in a scratch folder, so
the user's own exe, settings and saves are never touched), and reports per
game: boot, errors, frames reached, game speed, interpreter speed, and
whether its screenshots changed since the previous run.

Usage: python compat.py [--exe obj\test\pcx.exe] [--frames 3000] [--every 500]
                        [--work obj\compat] [--only NAME-SUBSTRING]
Per-game scripted input: tests\inputs.txt, lines "<serial> <script>" where the
script uses pcx.exe's --input syntax, e.g. "SLES-12345 400:cross,600:start".
"""
import argparse
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read_inputs():
    m = {}
    p = os.path.join(ROOT, 'tests', 'inputs.txt')
    if os.path.exists(p):
        for ln in open(p):
            ln = ln.split('#')[0].strip()
            if ln:
                k, _, v = ln.partition(' ')
                m[k] = v.strip()
    return m


def digest(path):
    return hashlib.sha1(open(path, 'rb').read()).hexdigest()[:12]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exe', default=os.path.join(ROOT, 'obj', 'test', 'pcx.exe'))
    ap.add_argument('--frames', type=int, default=3000)
    ap.add_argument('--every', type=int, default=500)
    ap.add_argument('--work', default=os.path.join(ROOT, 'obj', 'compat'))
    ap.add_argument('--only')
    ap.add_argument('--args', default='')
    a = ap.parse_args()
    if not os.path.exists(a.exe):
        sys.exit(f'no exe at {a.exe}: build one with  set PSX_EXE=obj\\test\\pcx.exe  &  build.bat')
    discs = sorted(glob.glob(os.path.join(ROOT, 'build', 'games', 'ps1', '**', '*.cue'), recursive=True))
    inputs = read_inputs()
    last_dir = os.path.join(a.work, 'last')
    rows = []
    for cue in discs:
        name = os.path.basename(os.path.dirname(cue))
        if a.only and a.only.lower() not in name.lower():
            continue
        d = os.path.join(a.work, 'run', re.sub(r'[^A-Za-z0-9]+', '_', name))
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        shutil.copy(a.exe, os.path.join(d, 'pcx.exe'))
        args = [os.path.join(d, 'pcx.exe'), cue, '--fast', '--frames', str(a.frames), '--shot', str(a.every), '--scale', '1']
        t = time.time()
        # the serial is only known after the run; pass input by trying each known serial
        log_glob = os.path.join(d, 'logs', '*', '*.log')
        script = None
        for serial, s in inputs.items():
            if serial.lower() in cue.lower() or serial.lower() == name.lower():
                script = s
        if script:
            args += ['--input', script]
        args += a.args.split()
        try:
            rc = subprocess.call(args, cwd=d, timeout=900)
        except subprocess.TimeoutExpired:
            rc = 'timeout'
        secs = time.time() - t
        logs = glob.glob(log_glob)
        text = open(logs[0], errors='replace').read() if logs else ''
        serial = os.path.basename(os.path.dirname(logs[0])) if logs else '?'
        if not script and serial in inputs:     # rerun not needed: note only
            pass
        fatal = re.search(r'(FATAL: .*|NATIVE CRASH.*)', text)
        frames = re.findall(r'^frame (\d+): game fps = ([\d.]+)', text, re.M)
        fps = [float(f) for _, f in frames]
        insns = re.findall(r'interp (\d+) insns', text)
        mips = (int(insns[-1]) / max(1, a.frames / 50.0) / 1e6) if insns else 0
        shots = sorted(glob.glob(os.path.join(d, 'logs', serial, 'shot_*.bmp')))
        changed = []
        for s in shots:
            prev = os.path.join(last_dir, serial, os.path.basename(s))
            if os.path.exists(prev) and digest(prev) != digest(s):
                changed.append(os.path.basename(s)[5:10])
        os.makedirs(os.path.join(last_dir, serial), exist_ok=True)
        for s in shots:
            shutil.copy(s, os.path.join(last_dir, serial))
        rows.append((name, serial, rc, fatal.group(1)[:70] if fatal else '', frames[-1][0] if frames else '0',
                     f'{(sum(fps) / len(fps)) if fps else 0:.1f}', f'{mips:.1f}', f'{secs:.0f}s',
                     ('changed ' + ','.join(changed)) if changed else ('new' if not changed and not os.path.exists(os.path.join(last_dir, serial)) else 'same')))
    print(f'{"game":32s} {"serial":11s} {"rc":>7s} {"frames":>6s} {"fps":>5s} {"Minsn/s":>7s} {"time":>5s}  screens  problem')
    for r in rows:
        print(f'{r[0][:32]:32s} {r[1]:11s} {str(r[2]):>7s} {r[4]:>6s} {r[5]:>5s} {r[6]:>7s} {r[7]:>5s}  {r[8]:8s} {r[3]}')
    print(f'screenshots: {os.path.join(a.work, "run")}')


if __name__ == '__main__':
    main()
