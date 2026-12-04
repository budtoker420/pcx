"""Prepare a build from the user's own disc image.

Checks that the disc is the release the game profile supports, extracts the
boot executable and the overlay entries the recompiler needs into the build
folder (never part of the project), and records the disc location in the
runtime's ini file.

Usage: python prepare_disc.py <profiles/ID> <image.cue|image.bin> <build/ID>
"""
import configparser
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from disc import Disc  # noqa: E402


def load_profile(game_dir):
    cfg = configparser.ConfigParser(inline_comment_prefixes=(';', '#'))
    path = os.path.join(game_dir, 'profile.ini')
    if not cfg.read(path):
        sys.exit(f'error: no profile.ini in {game_dir}')
    return cfg


def recorded_disc(build_root, gid):
    """Disc path from an earlier build: build/pcx.ini, or the older
    per-game build/<id>/<id>.ini."""
    for ini, sec, key in ((os.path.join(build_root, 'pcx.ini'), 'game.' + gid, 'disc'),
                          (os.path.join(build_root, gid, gid + '.ini'), 'disc', 'path')):
        cfg = configparser.ConfigParser(interpolation=None, delimiters=('=',))
        cfg.optionxform = str
        if cfg.read(ini) and cfg.has_option(sec, key):
            return cfg[sec][key]
    return ''


def main():
    game_dir, image, out_dir = sys.argv[1:4]
    prof = load_profile(game_dir)
    g = prof['game']
    build_root = os.path.dirname(os.path.abspath(out_dir))
    if not image:
        image = recorded_disc(build_root, g['id'])
        if not image:
            sys.exit(f'error: no disc image given for {g["id"]}. Usage: build.bat {g["id"]} "path\\to\\disc.cue"')
    print(f'Disc: {image}')
    disc = Disc(image)
    ext = os.path.join(out_dir, 'extracted')
    os.makedirs(ext, exist_ok=True)

    # Boot executable: named in SYSTEM.CNF, must match the profile's hash.
    cnf = disc.read_file('SYSTEM.CNF').decode('ascii', 'replace')
    boot = None
    for line in cnf.splitlines():
        if line.strip().upper().startswith('BOOT'):
            boot = line.split('\\')[-1].split(';')[0].strip()
    if not boot:
        sys.exit('error: SYSTEM.CNF has no BOOT line')
    exe = disc.read_file(boot)
    digest = hashlib.sha1(exe).hexdigest()
    if boot.upper() != g['exe'].upper() or digest != g['exe_sha1'].lower():
        sys.exit(f'error: unsupported disc ({boot}, sha1 {digest}).\n'
                 f'This build supports: {g["title"]} ({g["release"]})')
    with open(os.path.join(ext, 'exe.bin'), 'wb') as o:
        o.write(exe)
    print(f'disc OK: {g["title"]} ({g["release"]})')

    if g.getboolean('require_sbi', False):
        sbi = os.path.splitext(disc.bin_path)[0] + '.sbi'
        if not os.path.exists(sbi):
            sys.exit('error: ' + os.path.basename(sbi) + ' not found.\n'
                     'This disc uses LibCrypt protection data stored in the subchannel, which a\n'
                     '.bin does not contain. Dump it from your own disc as a .sbi file (same name\n'
                     'as the .bin) and put it next to the image. None is included with this project.')
        print('LibCrypt: using ' + os.path.basename(sbi) + ' from your disc dump')

    # Overlay entries (only the small ones can be code).
    if prof.has_section('overlays'):
        o = prof['overlays']
        if o['format'] != 'offset_size_table':
            sys.exit(f'error: unknown overlay format {o["format"]}')
        lba, size = disc.find(o['source'])
        limit = int(o.get('max_entry_size', '40000'), 16)
        head = disc.read(lba, size, 0, 0x800)
        ov_dir = os.path.join(ext, 'overlays')
        os.makedirs(ov_dir, exist_ok=True)
        n = 0
        for k in range(len(head) // 8):
            off, sz = struct.unpack_from('<II', head, k * 8)
            if sz == 0:
                break
            if sz <= limit:
                with open(os.path.join(ov_dir, f'{k:03d}.bin'), 'wb') as f:
                    f.write(disc.read(lba, size, off, sz))
                n += 1
        print(f'overlays: {n} candidate entries from {o["source"]}')

    # Remember the disc for the exe (and later builds): build/pcx.ini
    ini_path = os.path.join(build_root, 'pcx.ini')
    cfg = configparser.ConfigParser(interpolation=None, delimiters=('=',))
    cfg.optionxform = str
    if os.path.exists(ini_path):
        cfg.read(ini_path)
    sec = 'game.' + g['id']
    if sec not in cfg:
        cfg[sec] = {}
    cfg[sec]['disc'] = os.path.abspath(image)
    with open(ini_path, 'w') as f:
        cfg.write(f, space_around_delimiters=False)


if __name__ == '__main__':
    main()
