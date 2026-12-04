"""Compile C files in parallel (clang-cl has no /MP).

Usage: python ccpar.py <compiler> <obj dir> <flags...> -- <file.c ...>
Runs one compiler process per file, as many at once as there are CPUs;
skips files whose .obj is newer than the source.
"""
import concurrent.futures
import glob
import os
import subprocess
import sys


def main():
    args = sys.argv[1:]
    sep = args.index('--')
    cc, objdir, flags = args[0], args[1], args[2:sep]
    files = sorted(f for pat in args[sep + 1:] for f in (glob.glob(pat) or [pat]))
    os.makedirs(objdir, exist_ok=True)

    def one(src):
        obj = os.path.join(objdir, os.path.splitext(os.path.basename(src))[0] + '.obj')
        if os.path.exists(obj) and os.path.getmtime(obj) >= os.path.getmtime(src):
            return src, 0, ''
        r = subprocess.run([cc, '/nologo', '/c'] + flags + [f'/Fo{obj}', src],
                           capture_output=True, text=True)
        return src, r.returncode, (r.stdout + r.stderr).strip()

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 4) as ex:
        for src, rc, out in ex.map(one, files):
            if rc:
                failed += 1
                print(f'{src}: FAILED\n{out}')
    if failed:
        sys.exit(f'{failed} file(s) failed')
    print(f'compiled {len(files)} files')


if __name__ == '__main__':
    main()
