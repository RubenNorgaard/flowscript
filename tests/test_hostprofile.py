"""Host profiles (SPEC 11) and `flowscript check`."""
import io
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import flowscript
from flowscript import HostProfile, FlowError
from flowscript.cli import main

ROOT = os.path.join(os.path.dirname(__file__), "..")

HOST = """flow shop

# The fair price.  @read
extern fair() -> float
# Place a quote.
extern quote(int side, float price)
# @pure
extern clamp(float x, float lo, float hi) -> float
extern mem(int i) -> float
# A fill of one of our quotes.
event fill(int side, float price)
event tick
"""

SCRIPT = """flow s
extern fair() -> float
extern quote(int side, float px)
event tick
event fill(int side, float price)
timer poll
event mine
state a:
    on tick:
        quote(1, fair())
        raise_event mine
"""


class Profile(unittest.TestCase):
    def test_parse(self):
        h = HostProfile(HOST)
        self.assertEqual(h.name, "shop")
        self.assertEqual(h.interface(), {"externs": {"fair": "read", "quote": "action", "clamp": "pure",
                                                     "mem": "read"}, "events": ["fill", "tick"]})
        self.assertEqual(h.externs["fair"].doc, "The fair price.")
        self.assertEqual(h.externs["quote"].params, [("int", "side"), ("float", "price")])
        self.assertIsNone(h.externs["clamp"].doc)
        self.assertEqual(h.events["fill"].doc, "A fill of one of our quotes.")

    def test_bad_profiles(self):
        for src, why in [
            ("extern f() -> int\nstate a:\n    on boot:\n        pass\n", "only externs and events"),
            ("const X = 1\n", "only externs and events"),
            ("# @action\nextern f() -> int\n", "returns nothing"),
            ("# @read\nextern f()\n", "returns a value"),
            ("# @pure\nextern f()\n", "returns a value"),
            ("# @read @pure\nextern f() -> int\n", "one of"),
            ("# @reed\nextern f() -> int\n", "unknown tag @reed"),
            ("# @read\nevent e\n", "for externs"),
            ("extern f(\n", "host profile"),
        ]:
            with self.subTest(src=src), self.assertRaises(FlowError) as cm:
                HostProfile(src)
            self.assertIn(why, str(cm.exception))

    def test_store(self):
        h = HostProfile("# @store\nextern mem(int i) -> float\n# @store\nextern set_mem(int i, float v)\n")
        self.assertEqual(h.interface()["externs"], {"mem": "store", "set_mem": "store"})
        for src, why in [
            ("# @store\nextern mem(int i) -> float\n", "needs its setter @store set_mem(int i, float value)"),
            ("# @store\nextern mem(int i) -> float\n# @store\nextern set_mem(int i, int v)\n",
             "expected set_mem(int i, float value)"),
            ("# @store\nextern set_mem(int i, float v)\n", "the getter returns its value"),
            ("# @store\nextern mem(int i) -> float\nextern set_mem(int i, float v)\n", "needs its setter"),
        ]:
            with self.subTest(src=src), self.assertRaises(FlowError) as cm:
                HostProfile(src)
            self.assertIn(why, str(cm.exception))

    def test_email_like_text_is_not_a_tag(self):
        h = HostProfile("# ask ops@example.com\nextern f() -> int\n")
        self.assertEqual(h.externs["f"].kind, "read")
        self.assertEqual(h.externs["f"].doc, "ask ops@example.com")

    def test_check_fits(self):
        h = HostProfile(HOST)
        p = flowscript.compile(SCRIPT)
        self.assertEqual(h.check(p), [])                    # parameter names don't matter; timers are the script's
        self.assertEqual(h.check(SCRIPT), [])               # source works too
        self.assertEqual(h.check(flowscript.load(p.to_bytes())), [])        # and bytecode

    def test_check_problems(self):
        h = HostProfile(HOST)
        src = SCRIPT.replace("extern fair() -> float", "extern fiar() -> float") \
                    .replace("quote(1, fair())", "quote(1, fiar())") \
                    .replace("extern quote(int side, float px)", "extern quote(int side, int px) -> int") \
                    .replace("quote(1, fiar())", "int x = quote(1, 2)") \
                    .replace("event fill(int side, float price)", "event fill(int side)\nevent ping")
        probs = h.check(flowscript.compile(src))
        text = [str(p) for p in probs]
        self.assertEqual(text, [
            "line 2: the host has no extern fiar (did you mean fair?)",
            "line 3: extern quote(int side, int px) -> int: the host has quote(int side, float price)",
            "line 5: event fill(int side): the host has fill(int side, float price)",
            "line 6: the host has no event ping",
        ])
        # bytecode: the same problems, without lines or parameter names
        b = [str(p) for p in h.check(flowscript.load(flowscript.compile(src).to_bytes()))]
        self.assertIn("extern quote(int, int) -> int: the host has quote(int side, float price)", b)

    def test_examples_fit_their_hosts(self):
        h = HostProfile.load(os.path.join(ROOT, "examples", "hosts", "tracker.fsh"))
        p = flowscript.compile(open(os.path.join(ROOT, "examples", "gps_tracker.fs")).read())
        self.assertEqual(h.check(p), [])


class Cli(unittest.TestCase):
    def run_cli(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = main(list(argv))
        return code, out.getvalue(), err.getvalue()

    def test_check(self):
        with tempfile.TemporaryDirectory() as d:
            host = os.path.join(d, "shop.fsh")
            open(host, "w").write(HOST)
            good = os.path.join(d, "good.fs")
            open(good, "w").write(SCRIPT)
            bad = os.path.join(d, "bad.fs")
            open(bad, "w").write(SCRIPT.replace("event tick", "event tock").replace("on tick", "on tock"))
            code, out, _ = self.run_cli("check", good, "--host", host)
            self.assertEqual((code, out.strip()), (0, good + " fits shop"))
            code, _, err = self.run_cli("check", bad, "--host", host)
            self.assertEqual(code, 1)
            self.assertIn("line 4: the host has no event tock (did you mean tick?)", err)
            open(host, "w").write("# @action\nextern f() -> int\n")
            code, _, err = self.run_cli("check", good, "--host", host)
            self.assertEqual(code, 1)
            self.assertIn("returns nothing", err)


if __name__ == "__main__":
    unittest.main()
