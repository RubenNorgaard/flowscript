#!/usr/bin/env python3
"""Conformance test: C VM (c/fsrun) vs. reference Python VM (flowscript/runner.py).

For every examples/*.fs and tests/programs/*.fs the program is compiled to .fsb
(in a temp dir) and run with its scenario (same basename, .scenario; none =
empty scenario) by both runners.  The traces must be byte-identical.

    python3 tests/conformance.py [--no-asan] [-v] [PATTERN...]

By default the ASan/UBSan build (c/fsrun-asan) is checked as well, plus the
reduced builds (FS_NO_FLOAT / FS_NO_TIME / FS_NO_STR, see c/Makefile): a program
runs on each one whose left-out features it does not need (identical trace) and
must be refused at load by the others.

Recordings (SPEC 10): every run is also recorded; each C runner's recording must be
byte-identical to the Python one, and replaying it (flowscript replay) must reproduce
the run: the same trace lines from the program and the same final globals.
Observation streams (SPEC 10.5, monitor mode) likewise: byte-identical to Python's, and
shown by flowscript replay as the run's trace (less timer lines, which it does not carry).
Exit status is non-zero on any mismatch.
"""

import argparse
import difflib
import glob
import os
import subprocess
import sys
import struct
import tempfile

# reduced runner -> feature flags (bytecode.FLAG_*) it leaves out
VARIANTS = {"fsrun-nofloat": 2, "fsrun-notime-nostr": 4 | 8, "fsrun-notext": 16,
            "fsrun-min": 2 | 4 | 8 | 16, "fsrun-nojson": 32}
# runners built with another string memory (FS_MEM_BYTES) -> the same for the Python runner
STR_VARIANTS = {"fsrun-tinystr": 256, "fsrun-bigmem": 16384}

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CDIR = os.path.join(ROOT, "c")


def build(targets):
    r = subprocess.run(["make", "-s", "-C", CDIR] + targets)
    if r.returncode != 0:
        sys.exit("conformance: building %s failed" % " ".join(targets))


def programs(patterns):
    files = sorted(glob.glob(os.path.join(ROOT, "examples", "*.fs")))
    files += sorted(glob.glob(os.path.join(ROOT, "tests", "programs", "*.fs")))
    if patterns:
        files = [f for f in files if any(p in os.path.basename(f) for p in patterns)]
    return files


def run(cmd):
    r = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    return r.returncode, r.stdout.decode("utf-8", "replace"), r.stderr.decode("utf-8", "replace")


HOST_LINES = ("global[", "snapshot ", "restored", "fire ", "params rejected ")   # the host's own trace lines


def check_recording(name, tag, fsb, crec, precording, pout):
    """The C recording equals Python's, and replaying it reproduces the run."""
    with open(crec, "rb") as f:
        crecording = f.read()
    if crecording != precording:
        print("FAIL %s [%s]: the recording differs from Python's (%d vs %d bytes)"
              % (name, tag, len(crecording), len(precording)))
        return False
    rrc, rout, rerr = run([sys.executable, "-m", "flowscript", "replay", fsb, crec])
    live = pout.splitlines()
    got = rout.splitlines()
    n = len(got) - len([l for l in got if not l.startswith("global[")])    # the replay's final globals
    final = live[len(live) - n:] if n else []
    want = [l for l in live[:len(live) - n] if not l.startswith(HOST_LINES)] + final
    if rrc != 0 or got != want:
        print("FAIL %s [%s]: the replay does not reproduce the run" % (name, tag))
        sys.stdout.writelines(difflib.unified_diff([l + "\n" for l in want], [l + "\n" for l in got],
                                                   "run", "replay", n=2))
        if rerr:
            print(rerr)
        return False
    return True


def check_observations(name, tag, fsb, cobs, pobservations, pout):
    """The C observation stream equals Python's, and it shows the run's trace."""
    with open(cobs, "rb") as f:
        cobservations = f.read()
    if cobservations != pobservations:
        print("FAIL %s [%s]: the observation stream differs from Python's (%d vs %d bytes)"
              % (name, tag, len(cobservations), len(pobservations)))
        return False
    rrc, rout, rerr = run([sys.executable, "-m", "flowscript", "replay", fsb, cobs])
    live = pout.splitlines()
    got = rout.splitlines()
    n = len([l for l in got if l.startswith("global[")])
    want = [l for l in live[:len(live) - n] if not l.startswith(HOST_LINES + ("timer ",))] + live[len(live) - n:]
    if rrc != 0 or got != want:
        print("FAIL %s [%s]: the observation stream does not show the run" % (name, tag))
        sys.stdout.writelines(difflib.unified_diff([l + "\n" for l in want], [l + "\n" for l in got],
                                                   "run", "monitor", n=2))
        if rerr:
            print(rerr)
        return False
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-asan", action="store_true", help="skip the sanitizer build")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("patterns", nargs="*")
    args = ap.parse_args()

    runners = [os.path.join(CDIR, "fsrun")]
    if not args.no_asan:
        runners.append(os.path.join(CDIR, "fsrun-asan"))
    variants = [] if args.no_asan else list(VARIANTS)
    str_variants = [] if args.no_asan else list(STR_VARIANTS)
    build([os.path.basename(r) for r in runners] + variants + str_variants)

    passed, failed = [], []
    with tempfile.TemporaryDirectory() as tmp:
        for src in programs(args.patterns):
            base = os.path.splitext(src)[0]
            name = os.path.relpath(src, ROOT)
            fsb = os.path.join(tmp, os.path.basename(base) + ".fsb")
            rc, out, err = run([sys.executable, "-m", "flowscript", "compile", src, "-o", fsb])
            if rc != 0:
                failed.append(name)
                print("FAIL %s: compile error\n%s" % (name, err))
                continue
            scen = base + ".scenario"
            extra = [scen] if os.path.exists(scen) else []
            prec, pobs = os.path.join(tmp, "py.rec"), os.path.join(tmp, "py.obs")
            prc, pout, perr = run([sys.executable, "-m", "flowscript", "run", fsb] + extra +
                                  ["--record", prec, "--observe", pobs])
            with open(prec, "rb") as f:
                precording = f.read()
            with open(pobs, "rb") as f:
                pobservations = f.read()
            ok = True
            for runner in runners:
                crec, cobs = os.path.join(tmp, "c.rec"), os.path.join(tmp, "c.obs")
                crc, cout, cerr = run([runner, "-r", crec, "-o", cobs, fsb] + extra)
                tag = os.path.basename(runner)
                if crc == 0 and not check_recording(name, tag, fsb, crec, precording, pout):
                    ok = False
                if crc == 0 and not check_observations(name, tag, fsb, cobs, pobservations, pout):
                    ok = False
                if cout != pout or (prc == 0) != (crc == 0):
                    ok = False
                    print("FAIL %s [%s] (python rc=%d, c rc=%d)" % (name, tag, prc, crc))
                    sys.stdout.writelines(difflib.unified_diff(
                        pout.splitlines(True), cout.splitlines(True), "python", tag, n=2))
                    if cerr:
                        print(cerr)
            with open(fsb, "rb") as f:
                (flags,) = struct.unpack_from("<H", f.read(8), 6)
            for var in variants:
                crc, cout, cerr = run([os.path.join(CDIR, var), fsb] + extra)
                if flags & VARIANTS[var]:
                    if crc == 0 or "needs a feature" not in cerr:
                        ok = False
                        print("FAIL %s [%s]: should be refused (flags %#x), rc=%d %s"
                              % (name, var, flags, crc, cerr.strip()))
                elif cout != pout or (prc == 0) != (crc == 0):
                    ok = False
                    print("FAIL %s [%s] (python rc=%d, c rc=%d)" % (name, var, prc, crc))
                    sys.stdout.writelines(difflib.unified_diff(
                        pout.splitlines(True), cout.splitlines(True), "python", var, n=2))
                    if cerr:
                        print(cerr)
            for var in str_variants:
                n = STR_VARIANTS[var]
                trc, tout, _ = run([sys.executable, "-m", "flowscript", "run", fsb] + extra +
                                   ["--mem-bytes", str(n)])
                crc, cout, cerr = run([os.path.join(CDIR, var), fsb] + extra)
                if cout != tout or (trc == 0) != (crc == 0):
                    ok = False
                    print("FAIL %s [%s] (python --mem-bytes %d rc=%d, c rc=%d)" % (name, var, n, trc, crc))
                    sys.stdout.writelines(difflib.unified_diff(
                        tout.splitlines(True), cout.splitlines(True), "python", var, n=2))
                    if cerr:
                        print(cerr)
            if prc != 0:
                print("note %s: python runner exited with %d: %s" % (name, prc, perr.strip().splitlines()[-1:]))
            if ok:
                passed.append(name)
                if args.verbose:
                    print("ok   %s (%d trace lines)" % (name, pout.count("\n")))
            else:
                failed.append(name)

    print("conformance: %d passed, %d failed (%d programs, runners: %s)"
          % (len(passed), len(failed), len(passed) + len(failed),
             ", ".join([os.path.basename(r) for r in runners] + variants + str_variants)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
