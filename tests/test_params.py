"""Parameters (SPEC 4.5): declaration, compile-time checks, changes, recordings, observations.

Both VMs are compared on parameters by tests/conformance.py (tests/programs/params.fs)."""
import datetime as dt
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

import flowscript
from flowscript import Machine, Replay, Monitor, ParamError, CompileError
from flowscript.record import read_frames, TAG_NAMES

UTC = dt.timezone.utc

SRC = """flow tuner version 1

# the narrowest half spread (bps)
param float floor_bps = 2.0
param float ceiling_bps = 20.0   # the widest
param int calm_for = 60s in 1s..1h
param str venue = "lead"
param time since = time(2026, 1, 1)

require floor_bps > 0 and floor_bps <= ceiling_bps: "need 0 < floor_bps <= ceiling_bps"

extern quote(str venue, float bps)
event tick
int changes = 0
float last = 0.0

func half(float bps) -> float:
  return min(max(bps, floor_bps), ceiling_bps)

state main:
  on tick:
    last = half(last)
    quote(venue, last)
  on params:
    changes = changes + 1
"""


def machine(**kw):
    calls = []
    m = Machine(flowscript.compile(SRC), externs={"quote": lambda v, b: calls.append((v, b))}, **kw)
    return m, calls


def err(src):
    try:
        flowscript.compile(src)
    except CompileError as e:
        return e.msg
    raise AssertionError("compiled: %s" % src)


class Declarations(unittest.TestCase):
    def test_program_params(self):
        p = flowscript.compile(SRC)
        self.assertEqual([x.name for x in p.params], ["floor_bps", "ceiling_bps", "calm_for", "venue", "since"])
        floor, ceiling, calm, venue, since = p.params
        self.assertEqual((floor.type, floor.default, floor.help), ("float", 2.0, "the narrowest half spread (bps)"))
        self.assertEqual(ceiling.help, "the widest")
        self.assertEqual((calm.lo, calm.hi, calm.default), (1000, 3600000, 60000))
        self.assertEqual((venue.type, venue.default, venue.lo, venue.help), ("str", "lead", None, None))
        self.assertEqual(since.default, dt.datetime(2026, 1, 1, tzinfo=UTC))
        self.assertEqual(p.rules, ["need 0 < floor_bps <= ceiling_bps"])
        # parameters are globals 0..n-1, before the variables
        self.assertEqual(p.global_names[:6], ["floor_bps", "ceiling_bps", "calm_for", "venue", "since", "changes"])

    def test_image_round_trip(self):
        p = flowscript.compile(SRC)
        for image in (p.to_bytes(), p.to_bytes(debug=True)):
            q = flowscript.load(image)
            self.assertEqual(q.params, p.params)
            self.assertEqual(q.rules, p.rules)
            self.assertEqual(q.check, p.check)
        q = flowscript.load(p.to_bytes(help=False))
        self.assertEqual([x.help for x in q.params], [None] * 5)
        self.assertLess(len(p.to_bytes(help=False)), len(p.to_bytes()))

    def test_source_round_trip(self):
        ast = flowscript.parse(SRC)
        text = flowscript.to_source(ast)
        self.assertIn("param int calm_for = 60s in 1s..1h", text)
        self.assertIn('require floor_bps > 0 and floor_bps <= ceiling_bps: "need 0 < floor_bps <= ceiling_bps"', text)
        self.assertEqual(flowscript.to_source(flowscript.parse(text)), text)

    def test_contextual_words(self):
        # 'param', 'require' and 'in' stay usable as names (an existing host's extern param())
        p = flowscript.compile("extern param(str name) -> float\nextern require(int x)\nfloat x = 0.0\n"
                               "state main:\n  on enter:\n    int in = 1\n    x = param(\"a\") + in\n"
                               "    require(in)\n")
        self.assertEqual(p.params, [])

    def test_compile_errors(self):
        cases = [
            ("param int p = 1\nstate s:\n  on enter:\n    p = 2\n", "cannot assign to parameter 'p'"),
            ("param int p = 1\nstate s:\n  on enter:\n    int p = 2\n", "would hide the parameter"),
            ("param int p = 1\nevent e(int p)\nstate s:\n  on e(p):\n    pass\n", "would hide the program parameter"),
            ("param int p = 1\nint p = 2\n", "already declared as param"),
            ("param int p = 1\nconst C = p + 1\n", "constant expression"),
            ("param int p = 1\nint g = p\n", "constant"),
            ("param int p = 1\nparam int q = p\n", "a parameter ('p') is not"),
            ("param int p = 200 in 0..100\n", "outside its range"),
            ("param int p = 5 in 10..0\n", "range of 'p' is empty"),
            ("param str s = \"a\" in \"a\"..\"b\"\n", "a str parameter has no range"),
            ("param int p = \"x\"\n", "expected int"),
            ("param int p\n", "needs a default"),
            ("param int a = 5\nparam int b = 1\nrequire a <= b: \"a <= b\"\n", "the defaults break this rule: a <= b"),
            ("param int d = 0\nrequire 10 / d > 0: \"d\"\n", "faulted: division by zero"),
            ("param int p = 1\nint g = 0\nrequire g < p: \"x\"\n", "only parameters and constants"),
            ("param int p = 1\nextern f() -> int\nrequire f() < p: \"x\"\n", "only parameters, constants and built-in"),
            ("param int p = 1\nfunc f() -> int:\n  return 1\nrequire f() < p: \"x\"\n", "only parameters, constants and built-in"),
            ("param time t = time(2026, 1, 1)\nrequire t < now(): \"x\"\n", "cannot use now()"),
            ("param float f = 1.0\nrequire f: \"x\"\n", "a condition must be a bool"),
            ("param int p = 1\nrequire p > 0\n", "expected ':'"),
            ("param int p = 1\nrequire p > 0: 5\n", "expected the message"),
            ("event params\n", "built-in event"),
        ]
        for src, want in cases:
            with self.subTest(src=src):
                self.assertIn(want, err(src))
        many = "".join("param int p%d = 0\n" % i for i in range(65))
        self.assertIn("at most 64 parameters", err(many))
        rules = "param int p = 0\n" + "".join("require p == 0: \"r%d\"\n" % i for i in range(33))
        self.assertIn("at most 32 rules", err(rules))

    def test_functions_read_parameters(self):
        m, calls = machine()
        m.start()
        m.send("tick")
        self.assertEqual(calls, [("lead", 2.0)])        # half(0.0) clamped to floor_bps


class Changes(unittest.TestCase):
    def test_before_start(self):
        m, calls = machine(params={"venue": "b", "floor_bps": 3})
        self.assertEqual(m.params["venue"], "b")
        self.assertEqual(m.params["floor_bps"], 3.0)     # an int is accepted for a float
        m.start()
        self.assertEqual(m["changes"], 0)                # no 'params' event before the start
        m.send("tick")
        self.assertEqual(calls, [("b", 3.0)])

    def test_change_queues_params(self):
        m, calls = machine()
        m.start()
        m.set_params(floor_bps=5.0, ceiling_bps=6.0)
        self.assertEqual(m["changes"], 0)                # queued, not run yet
        m.run()
        self.assertEqual(m["changes"], 1)
        m.set_params(floor_bps=5.0)                      # the same value: still a change
        m.run()
        self.assertEqual(m["changes"], 2)
        m.send("tick")
        self.assertEqual(calls[-1], ("lead", 5.0))

    def test_rejections_change_nothing(self):
        m, _calls = machine()
        m.start()
        before = dict(m.params)
        cases = [
            (dict(floor_bps=30.0), "rule", 0, "need 0 < floor_bps <= ceiling_bps"),
            (dict(floor_bps=0.0), "rule", 0, None),
            (dict(calm_for=500), "range", 2, None),
            (dict(calm_for=2 * 3600 * 1000), "range", 2, None),
            (dict(venue=3), "arg", 0, None),
            (dict(nope=1), "arg", 0, None),
            (dict(ceiling_bps=float("nan")), "rule", 0, None),
            (dict(venue="ok", calm_for=0), "range", 2, None),   # all or nothing
        ]
        for values, reason, why, message in cases:
            with self.subTest(values=values):
                with self.assertRaises(ParamError) as ctx:
                    m.set_params(**values)
                self.assertEqual((ctx.exception.reason, ctx.exception.why), (reason, why))
                if message:
                    self.assertEqual(ctx.exception.message, message)
                self.assertEqual(m.params, before)
        m.run()
        self.assertEqual(m["changes"], 0)
        self.assertEqual(m.faults, [])                   # a rejection is not a fault

    def test_rule_details(self):
        m, _ = machine()
        with self.assertRaises(ParamError) as ctx:
            m.set_params(ceiling_bps=1.0)
        e = ctx.exception
        self.assertEqual((e.rule, e.param, e.fault), (0, None, None))
        with self.assertRaises(ParamError) as ctx:
            m.set_params(calm_for=0)
        self.assertEqual(ctx.exception.param, "calm_for")

    def test_check_routine_fault(self):
        p = flowscript.compile("param int d = 1\nrequire 10 / d > 0: \"d must be positive\"\nstate s:\n  pass\n")
        m = Machine(p)
        with self.assertRaises(ParamError) as ctx:
            m.set_params(d=0)
        self.assertEqual((ctx.exception.reason, ctx.exception.fault), ("fault", 3))
        self.assertEqual(m.params["d"], 1)
        self.assertEqual(m.faults, [])

    def test_check_routine_only_computes(self):
        # a corrupt image whose check routine is the handler (an extern call): fault 5, as in C
        p = flowscript.compile(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "api",
                                                 "params.fs")).read())
        image = bytearray(p.to_bytes())
        image[36:38] = b"\0\0"
        poked = []
        m = Machine(bytes(image), externs={"poke": lambda: poked.append(1)})
        with self.assertRaises(ParamError) as ctx:
            m.set_params(lo=2)
        self.assertEqual((ctx.exception.reason, ctx.exception.fault), ("fault", 5))
        self.assertEqual((poked, m.params["lo"]), ([], 1))

    def test_busy(self):
        seen = []
        p = flowscript.compile("param int p = 1\nextern poke()\nevent go\nstate s:\n  on go:\n    poke()\n")

        def poke():
            try:
                m.set_params(p=2)
            except ParamError as e:
                seen.append(e.reason)
        m = Machine(p, externs={"poke": poke})
        m.start()
        m.send("go")
        self.assertEqual(seen, ["busy"])

    def test_assigning_through_the_machine_is_refused(self):
        m, _ = machine()
        with self.assertRaises(ValueError):
            m["floor_bps"] = 3.0

    def test_reset_keeps_parameters(self):
        m, _ = machine(params={"venue": "kept"})
        m.start()
        m.set_params(venue="x" * 40)                     # a run-time string keeps its slot
        m.run()
        m.reset()
        self.assertEqual(m.params["venue"], "x" * 40)
        self.assertEqual(m["changes"], 0)
        m.start()
        m.send("tick")

    def test_snapshot_carries_parameters(self):
        m, _ = machine()
        m.start()
        snap = m.snapshot()
        m.set_params(venue="later")
        m.run()
        m.restore(snap)
        self.assertEqual(m.params["venue"], "lead")
        m.set_params(venue="after restore")             # restored = started: 'params' is queued
        m.run()
        self.assertEqual(m["changes"], 1)

    def test_params_event_on_a_full_queue(self):
        p = flowscript.compile("param int p = 1\nevent e\nint n = 0\nstate s:\n  on e:\n    pass\n"
                               "  on params:\n    n = n + 1\n")
        m = Machine(p)
        m.start()
        for _ in range(16):
            m.post("e")
        m.set_params(p=2)                                # accepted; the event is lost (fault 7)
        self.assertEqual(m.params["p"], 2)
        self.assertEqual([f.code for f in m.faults], [7])


class RecordingAndObservation(unittest.TestCase):
    def test_recording_replays_changes(self):
        frames = []
        m, _ = machine(record=frames.append, params={"venue": "pre"})
        m.start()
        m.send("tick")
        m.set_params(floor_bps=4.0, venue="mid")
        m.run()
        try:
            m.set_params(floor_bps=99.0)
        except ParamError:
            pass
        m.send("tick")
        m.record_flush()
        data = b"".join(frames)
        tags = [TAG_NAMES[t] for t, _p in read_frames(data)]
        self.assertEqual(tags.count("params"), 2)        # the preset and the accepted change
        rp = Replay(flowscript.compile(SRC))
        rp.feed(data)
        self.assertEqual(rp.globals, m.globals)

    def test_late_viewer_gets_the_parameters(self):
        frames = []
        m, _ = machine(record=frames.append)
        m.set_params(venue="before")                     # before START: a viewer joining at START has it
        m.start()
        m.send("tick")
        m.record_flush()
        data = b"".join(frames)
        start = [i for i, (t, _p) in enumerate(read_frames(data)) if TAG_NAMES[t] == "start"][0]
        from flowscript.record import frame
        rest = b"".join(frame(t, p) for t, p in read_frames(data)[start:])
        rp = Replay(flowscript.compile(SRC))
        rp.feed(rest)
        self.assertEqual(rp.globals, m.globals)

    def test_observed_change(self):
        frames = []
        m, _ = machine(observe=frames.append)
        m.start()
        seen = []
        mon = Monitor(flowscript.compile(SRC), on_globals=lambda changed: seen.append(dict(changed)))
        for f in frames:
            mon.feed(f)
        frames.clear()
        m.set_params(venue="obs", ceiling_bps=20.0)      # ceiling unchanged: not sent
        for f in frames:
            mon.feed(f)
        self.assertEqual(seen, [{"venue": "obs"}])


if __name__ == "__main__":
    unittest.main()
