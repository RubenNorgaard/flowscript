"""Images of the previous format (5, before bool) still load and run as they did.

tests/format5/*.fsb were compiled by flowscript 0.9.2, and *.trace is what 0.9.2's runner
printed for them with the scenario next to them.  The Python VM and the C VM of this
version must print the same trace: format 5 has no bool, so comparisons and logic give
int 0/1 there, as before.  A *.trace7 is what to expect instead where SPEC v7 changed the
result: strings share one string memory, so text longer than 64 bytes or more than 16
strings no longer fault.
"""

import glob
import os
import subprocess
import sys
import unittest

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
DIR = os.path.join(ROOT, "tests", "format5")
FSRUN = os.path.join(ROOT, "c", "fsrun")


def cases():
    for fsb in sorted(glob.glob(os.path.join(DIR, "*.fsb"))):
        base = fsb[:-4]
        scen = base + ".scenario"
        extra = [scen] if os.path.exists(scen) and os.path.getsize(scen) else []
        trace = base + ".trace7" if os.path.exists(base + ".trace7") else base + ".trace"
        with open(trace) as f:
            yield os.path.basename(base), fsb, extra, f.read()


class Format5(unittest.TestCase):
    def test_images_are_format_5(self):
        for name, fsb, _extra, _want in cases():
            with open(fsb, "rb") as f:
                self.assertEqual(f.read(6)[4:], b"\x05\x00", name)

    def test_python_vm_runs_them_as_before(self):
        for name, fsb, extra, want in cases():
            with self.subTest(name):
                out = subprocess.run([sys.executable, "-m", "flowscript", "run", fsb] + extra, cwd=ROOT,
                                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True).stdout
                self.assertEqual(out, want)

    def test_c_vm_runs_them_as_before(self):
        subprocess.run(["make", "-s", "fsrun"], cwd=os.path.join(ROOT, "c"), check=True)
        for name, fsb, extra, want in cases():
            with self.subTest(name):
                out = subprocess.run([FSRUN, fsb] + extra, cwd=ROOT,
                                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True).stdout
                self.assertEqual(out, want)

    def test_round_trip_keeps_format_5(self):
        from flowscript.bytecode import Program
        for name, fsb, _extra, _want in cases():
            with open(fsb, "rb") as f:
                data = f.read()
            self.assertEqual(Program.from_bytes(data).to_bytes(), data, name)


if __name__ == "__main__":
    unittest.main()
