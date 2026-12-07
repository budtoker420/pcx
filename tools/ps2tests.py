"""Run the ps2autotests programs (github.com/unknownbrackets/ps2autotests,
ISC licence) in PCX and compare their text output with the .expected files
recorded on a real PlayStation 2.

    python -I tools\\ps2tests.py <ps2autotests folder> <scratch folder> [--exe build\\pcx.exe]
                                 [--only cpu/ee] [--frames N] [--timeout S]

<ps2autotests folder> is a checkout of the repository (it holds tests\\<area>\\<test>.elf
and <test>.expected). Each program runs headless in <scratch folder>\\<area>\\<test>\\
(a copy of pcx.exe goes there) with --ps2-elf and --tty; the program only ever
runs inside PCX. IOP tests (.irx) are not run. The result is one line per test:
how many lines of output match the expected file."""
import argparse, os, shutil, subprocess, sys


def norm(text):
    return [l.rstrip() for l in text.replace("\r\n", "\n").replace("\r", "\n").split("\n")]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("suite"); ap.add_argument("scratch")
    ap.add_argument("--exe", default=os.path.join("build", "pcx.exe"))
    ap.add_argument("--only", default="", help="only tests whose path starts with this (cpu/ee)")
    ap.add_argument("--frames", type=int, default=900, help="frame limit (a finished program stops earlier)")
    ap.add_argument("--timeout", type=int, default=120)
    a = ap.parse_args()
    root = os.path.join(a.suite, "tests")
    tests = []
    for d, _, files in os.walk(root):
        for f in sorted(files):
            if f.endswith(".elf") and os.path.exists(os.path.join(d, f[:-4] + ".expected")):
                tests.append(os.path.join(d, f))
    rows, passed = [], 0
    for t in sorted(tests):
        name = os.path.relpath(t, root)[:-4].replace("\\", "/")
        if not name.startswith(a.only): continue
        out = os.path.join(a.scratch, *name.split("/"))
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(out)
        exe = os.path.join(out, "pcx.exe")
        shutil.copy(a.exe, exe)
        tty = os.path.join(out, "tty.txt")
        cmd = [exe, "--ps2-elf", os.path.abspath(t), "--fast", "--frames", str(a.frames), "--tty", tty]
        try:
            code = subprocess.run(cmd, cwd=out, timeout=a.timeout, capture_output=True).returncode
            note = "" if code == 0 else "exit %s" % code
        except subprocess.TimeoutExpired:
            note = "timeout"
        got = norm(open(tty, errors="replace").read()) if os.path.exists(tty) else []
        ref = norm(open(t[:-4] + ".expected", errors="replace").read())
        while ref and not ref[-1]: ref.pop()
        while got and not got[-1]: got.pop()
        same = sum(1 for i, l in enumerate(ref) if i < len(got) and got[i] == l)
        ok = got == ref
        passed += ok
        with open(os.path.join(out, "diff.txt"), "w") as o:
            for i in range(max(len(ref), len(got))):
                r, g = ref[i] if i < len(ref) else "", got[i] if i < len(got) else ""
                o.write(("  " if r == g else "! ") + g + ("" if r == g else "   <<< expected: " + r) + "\n")
        rows.append((name, "PASS" if ok else "FAIL", "%d/%d lines" % (same, len(ref)), note))
        print("%-36s %-5s %-14s %s" % rows[-1], flush=True)
    print("\n%d of %d pass" % (passed, len(rows)))
    with open(os.path.join(a.scratch, "results.txt"), "w") as o:
        for r in rows: o.write("%s | %s | %s | %s\n" % r)


if __name__ == "__main__":
    sys.exit(main())
