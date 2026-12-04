"""Differential test: compiled code against the interpreter.

Runs a game twice without a window, once normally and once with every
function in the interpreter (PSX_INTERP_ONLY=1), saving screenshots every N
frames, and compares them byte for byte. Identical screenshots mean the
compiled code behaved exactly like the reference over that run.

Each run happens in its own scratch folder (copies of the exe, pcx.ini
and the game's memory card), so a game being played from the build folder is
never touched.

Usage: python difftest.py <build dir> <work dir> --game ID [--frames N] [--every N]
           [--input SCRIPT] [--only compiled|interp] [--env K=V ...] [--args "..."]
<build dir> holds pcx.exe (build, or a test build folder via PSX_EXE).
"""
import argparse
import glob
import os
import shutil
import subprocess
import sys
import time


EXE = None   # --exe: test another exe (e.g. obj\test\pcx.exe) with the build's games


def run(build, work, name, gid, frames, every, script, env_extra, more=()):
    d = os.path.join(work, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    exe = EXE or os.path.join(build, 'pcx.exe')
    shutil.copy(exe, os.path.join(d, 'pcx.exe'))
    ini = os.path.join(build, 'pcx.ini')
    if not os.path.exists(ini):
        ini = os.path.join(os.path.dirname(os.path.abspath(build)), 'pcx.ini')
    if os.path.exists(ini):
        shutil.copy(ini, d)
    # the scratch folder has no games\ of its own: look in the build's
    import configparser
    cfg = configparser.ConfigParser(interpolation=None, delimiters=('=',))
    cfg.optionxform = str
    cfg.read(os.path.join(d, 'pcx.ini'))
    if 'library' not in cfg:
        cfg['library'] = {}
    cfg['library']['folders'] = os.path.abspath(os.path.join(build, 'games', 'ps1'))
    with open(os.path.join(d, 'pcx.ini'), 'w') as f:
        cfg.write(f, space_around_delimiters=False)
    if os.path.isdir(os.path.join(build, 'profiles')):
        shutil.copytree(os.path.join(build, 'profiles'), os.path.join(d, 'profiles'))
    card = os.path.join(build, 'saves', gid, 'memcard1.mcd')
    if os.path.exists(card):
        os.makedirs(os.path.join(d, 'saves', gid))
        shutil.copy(card, os.path.join(d, 'saves', gid))
    env = dict(os.environ)
    env.update(env_extra)
    args = [os.path.join(d, 'pcx.exe'), '--game', gid, '--fast', '--frames', str(frames),
            '--shot', str(every), '--scale', '1']
    if script:
        args += ['--input', script]
    args += list(more)
    t = time.time()
    rc = subprocess.call(args, cwd=d, env=env)
    secs = time.time() - t
    out = os.path.join(d, 'logs', gid)               # per-title output folder
    log = os.path.join(out, gid + '.log')
    text = open(log, errors='replace').read() if os.path.exists(log) else ''
    crashed = 'FATAL' in text or 'NATIVE CRASH' in text
    disc = os.path.join(out, 'discovered.txt')
    ndisc = len(set(open(disc).read().split('\n')) - {''}) if os.path.exists(disc) else 0
    status = [ln for ln in text.splitlines() if ln.startswith('status:')]
    print(f'{name:9s} rc={rc} {secs:6.1f} s  crash={crashed}  new entry points={ndisc}')
    if status:
        print('          ' + status[-1].split('|')[-1].strip())
    return out, crashed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('work')
    ap.add_argument('--game', required=True)
    ap.add_argument('--frames', type=int, default=15000)
    ap.add_argument('--every', type=int, default=1000)
    ap.add_argument('--input')
    ap.add_argument('--only', choices=('compiled', 'interp'))
    ap.add_argument('--env', nargs='*', action='extend', default=[])
    ap.add_argument('--args', default='', help='extra exe arguments in one string, e.g. --args="--renderer software"')
    ap.add_argument('--exe', help='exe to test instead of <build dir>\\pcx.exe')
    a = ap.parse_args()
    global EXE
    EXE = a.exe
    extra = dict(kv.split('=', 1) for kv in a.env)
    dirs = {}
    for name, env in (('compiled', extra), ('interp', dict(extra, PSX_INTERP_ONLY='1'))):
        if a.only and a.only != name:
            continue
        dirs[name] = run(a.build, a.work, name, a.game, a.frames, a.every, a.input, env, a.args.split())[0]
    # Entry points the compiled run met in the interpreter go to the game's
    # build folder (build/<id>/discovered.txt), so the next build compiles them.
    root = a.build if os.path.isdir(os.path.join(a.build, a.game, 'gen')) else os.path.dirname(os.path.abspath(a.build))
    if 'compiled' in dirs and os.path.isdir(os.path.join(root, a.game, 'gen')):   # only with generated code
        src = os.path.join(dirs['compiled'], 'discovered.txt')
        dst = os.path.join(root, a.game, 'discovered.txt')
        have = set(open(dst).read().split('\n')) if os.path.exists(dst) else set()
        new = sorted(set(open(src).read().split('\n')) - have - {''}) if os.path.exists(src) else []
        if new:
            with open(dst, 'a') as f:
                f.write(''.join(n + '\n' for n in new))
        print(f'discovered: {len(new)} new entry points added to {dst} (rebuild to compile them)')
    if len(dirs) < 2:
        return 0
    shots = sorted(os.path.basename(p) for p in glob.glob(os.path.join(dirs['compiled'], 'shot_*.bmp')))
    if not shots:
        print('no screenshots')
        return 1
    first_diff = None
    for s in shots:
        p, q = os.path.join(dirs['compiled'], s), os.path.join(dirs['interp'], s)
        if not os.path.exists(q) or open(p, 'rb').read() != open(q, 'rb').read():
            first_diff = s
            break
    if first_diff:
        print(f'DIFFERENT from {first_diff} on ({len(shots)} screenshots)')
        return 1
    print(f'IDENTICAL: {len(shots)} screenshots')
    return 0


if __name__ == '__main__':
    sys.exit(main())
