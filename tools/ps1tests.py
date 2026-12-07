"""Run the ps1-tests suite (github.com/JaCzekanski/ps1-tests, MIT) in PCX and
compare with the suite's real-hardware results.

    python -I tools\\ps1tests.py <suite folder> <scratch folder> [--exe build\\pcx.exe]
                                 [--only gpu/lines] [--frames N] [--renderer software]
                                 [--cd <disc image>]

<suite folder> is the unpacked release (tests.zip): one folder per test with
its .exe and, where the suite has them, psx.log (console output on a real
console) and vram.png (VRAM after the test). Each test runs headless in
<scratch folder>\\<area>\\<test>\\ (a copy of pcx.exe goes there, so no logs
land next to the build) with --tty and, if there is a vram.png, one --shot
at the last frame. The CD-ROM tests read a disc: give one of your own with
--cd (it is only read); cdrom/disc-swap opens and closes the lid on it
(PSX_SWAP_TEST, same drive as the scratch folder). The test programs only
ever run inside PCX.

Results: text tests count matching lines (and "pass -"/"fail -" lines);
VRAM tests count pixels that differ at 5 bits per channel."""
import argparse, os, shutil, struct, subprocess, sys, zlib

FRAMES = {"timers": 3000, "timer-dump": 3000, "dma/chopping": 1500, "cpu/access-time": 1500, "gte-fuzz": 20000}
INPUT = {"gte-fuzz": "60:start+1"}   # Start: fuzz the valid commands (reference: gte_valid_*.log)
SWAP = {"cdrom/disc-swap": 60}       # open the lid at this frame (PSX_SWAP_TEST); it closes 60 frames later


def read_png(path):
    d = open(path, "rb").read()
    assert d[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat, pal = 8, b"", None
    while pos < len(d):
        n, typ = struct.unpack(">I4s", d[pos:pos + 8])
        body = d[pos + 8:pos + 8 + n]
        if typ == b"IHDR":
            w, h, depth, ctype, _, _, inter = struct.unpack(">IIBBBBB", body)
        elif typ == b"PLTE":
            pal = [tuple(body[i:i + 3]) for i in range(0, n, 3)]
        elif typ == b"IDAT":
            idat += body
        pos += 12 + n
    if inter or ctype not in (0, 2, 3, 6) or (depth != 8 and ctype != 3):
        raise ValueError("unsupported PNG %s" % path)
    bpp = {0: 1, 2: 3, 3: 1, 6: 4}[ctype]
    stride = (w * depth + 7) // 8 if ctype == 3 else w * bpp
    raw, prev, out = zlib.decompress(idat), bytearray(stride), []
    for y in range(h):
        f, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b, c = prev[i], prev[i - bpp] if i >= bpp else 0
            if f == 1: line[i] = (line[i] + a) & 255
            elif f == 2: line[i] = (line[i] + b) & 255
            elif f == 3: line[i] = (line[i] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        prev = line
        if ctype == 3 and depth < 8:
            per = 8 // depth
            out.extend(pal[(line[x // per] >> (8 - depth * (x % per + 1))) & ((1 << depth) - 1)] for x in range(w))
            continue
        for x in range(w):
            px = line[x * bpp:x * bpp + bpp]
            out.append(pal[px[0]] if ctype == 3 else (px[0],) * 3 if ctype == 0 else tuple(px[:3]))
    return w, h, out


def read_bmp(path):
    d = open(path, "rb").read()
    off, w, h = struct.unpack("<I", d[10:14])[0], *struct.unpack("<ii", d[18:26])
    h = abs(h)   # PCX writes top-down 32-bit BMPs
    return w, h, [(d[off + i * 4 + 2], d[off + i * 4 + 1], d[off + i * 4]) for i in range(w * h)]


def norm(lines):
    out = []
    for l in lines:
        l = l.rstrip()
        if l.startswith("%"): l = l[1:].lstrip()
        if l and not l.startswith("ResetGraph:"): out.append(l)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("suite"); ap.add_argument("scratch")
    ap.add_argument("--exe", default=os.path.join("build", "pcx.exe"))
    ap.add_argument("--only"); ap.add_argument("--frames", type=int, default=900)
    ap.add_argument("--renderer", default="software")
    ap.add_argument("--cd", help="disc image in the drive for the cdrom/ tests")
    a = ap.parse_args()
    tests = []
    for root, _, files in os.walk(a.suite):
        for f in sorted(files):
            # only PS-X EXEs (the suite's tools/ folder holds host programs: never run)
            if f.lower().endswith(".exe") and open(os.path.join(root, f), "rb").read(8) == b"PS-X EXE":
                tests.append(os.path.join(root, f))
    rows = []
    for t in sorted(tests):
        d = os.path.dirname(t)
        rel = os.path.relpath(d, a.suite).replace("\\", "/")
        name = rel if sum(os.path.dirname(x) == d for x in tests) == 1 else rel + "/" + os.path.basename(t)[:-4]
        if a.only and not name.startswith(a.only): continue
        frames = FRAMES.get(name, a.frames)
        out = os.path.join(a.scratch, *name.split("/"))
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(out)
        shutil.copy(a.exe, os.path.join(out, "pcx.exe"))
        base = os.path.basename(t)[:-4]
        pngs = [p for p in os.listdir(d) if p.startswith("vram") and p.endswith(".png")]
        png = next((p for p in pngs if p[5:-4] and p[5:-4] in base), pngs[0] if pngs else None)
        tty = os.path.join(out, "tty.txt")
        cmd = [os.path.join(out, "pcx.exe"), os.path.abspath(t), "--fast", "--frames", str(frames),
               "--renderer", a.renderer, "--tty", tty] + (["--shot", str(frames)] if png else [])             + (["--input", INPUT[name]] if name in INPUT else [])             + (["--cd", os.path.abspath(a.cd)] if a.cd and name.startswith("cdrom/") else [])
        env = None
        if name in SWAP and a.cd and os.path.splitdrive(os.path.abspath(a.cd))[0].lower() == os.path.splitdrive(os.path.abspath(out))[0].lower():
            # The lid is opened and closed with the same disc: a copy of the cue
            # sheet in the scratch folder whose FILE lines point back at the
            # image, so the swap sees it as another disc.
            src = os.path.abspath(a.cd)
            cue = os.path.join(out, "disc2.cue")
            with open(src, errors="replace") as f, open(cue, "w") as o:
                for line in f:
                    q = line.split('"')
                    if line.lstrip().upper().startswith("FILE") and len(q) >= 3:
                        q[1] = os.path.relpath(os.path.join(os.path.dirname(src), q[1]), out)
                        line = '"'.join(q)
                    o.write(line)
            cmd += ["--disc2", cue]
            env = dict(os.environ, PSX_SWAP_TEST=str(SWAP[name]))
        try:
            code = subprocess.run(cmd, cwd=out, timeout=300, capture_output=True, env=env).returncode
        except subprocess.TimeoutExpired:
            code = "timeout"
        notes = []
        logdir = next((os.path.join(out, "logs", s) for s in os.listdir(os.path.join(out, "logs"))), None) \
            if os.path.isdir(os.path.join(out, "logs")) else None
        log = open(os.path.join(logdir, os.path.basename(logdir) + ".log"), errors="replace").read() if logdir else ""
        fatal = next((l.split("FATAL: ", 1)[1] for l in log.splitlines() if "FATAL: " in l), None)
        if fatal: notes.append("FATAL " + fatal)
        elif code not in (0,): notes.append("exit %s" % code)
        got = norm(open(tty, errors="replace").read().splitlines()) if os.path.exists(tty) else []
        ref_log = next((os.path.join(d, f) for f in sorted(os.listdir(d)) if f.endswith(".log")), "")
        status = "no reference"
        if os.path.exists(ref_log):
            ref = norm(open(ref_log, errors="replace").read().splitlines())
            if ref and ref[0] in got: got = got[got.index(ref[0]):]
            same = sum(1 for i, l in enumerate(ref) if i < len(got) and got[i] == l)
            p, f = sum(l.startswith("pass") for l in got), sum(l.startswith("fail") for l in got)
            status = "text %d/%d lines" % (same, len(ref)) + (", %d pass %d fail" % (p, f) if p + f else "")
            with open(os.path.join(out, "diff.txt"), "w") as o:
                for i in range(max(len(ref), len(got))):
                    r, g = ref[i] if i < len(ref) else "", got[i] if i < len(got) else ""
                    o.write(("  " if r == g else "! ") + g + ("" if r == g else "   <<< ref: " + r) + "\n")
        if png:
            bmp = os.path.join(logdir, "vram_%05d.bmp" % frames) if logdir else ""
            if os.path.exists(bmp):
                w, h, ref = read_png(os.path.join(d, png))
                _, _, mine = read_bmp(bmp)
                bad = sum(1 for p, q in zip(ref, mine) if (p[0] >> 3, p[1] >> 3, p[2] >> 3) != (q[0] >> 3, q[1] >> 3, q[2] >> 3))
                status = (status + "; " if status != "no reference" else "") + "vram %d px differ" % bad
            else:
                notes.append("no VRAM dump")
        rows.append((name, status, "; ".join(notes)))
        print("%-32s %-40s %s" % rows[-1], flush=True)
    with open(os.path.join(a.scratch, "results.txt"), "w") as o:
        for r in rows: o.write("%s | %s | %s\n" % r)


if __name__ == "__main__":
    sys.exit(main())
