"""The host-facing API (flowscript.compile / load / Machine) and the SVG renderer (to_svg)."""
import datetime as dt
import glob
import io
import os
import sys
import tempfile
import unittest
import xml.dom.minidom

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import flowscript
from flowscript import CompileError, Machine

ROOT = os.path.join(os.path.dirname(__file__), "..")
PROGRAMS = sorted(glob.glob(os.path.join(ROOT, "examples", "*.fs")) +
                  glob.glob(os.path.join(ROOT, "tests", "programs", "*.fs")))
UTC = dt.timezone.utc

SRC = """
flow demo version 2
extern scale(float x) -> float
extern label(str prefix, int n) -> str
extern say(str text)
event ping(int n)
event when(time t)
timer beat
float total = 0
str last = ""
time seen

initial state idle:
  on boot:
    start beat every 1s

  on beat:
    total = total + scale(1)

  on when(t):
    seen = t

  on ping(n):
    last = label("n=", n)
    say(last)
    if n > 1:
      goto_state busy

state busy:
  int pings = 0

  # same period: the beat keeps running across the transition
  on enter:
    start beat every 1s

  on beat:
    total = total + scale(1)

  on when(t):
    seen = t

  on ping(n):
    pings = pings + 1
    raise_event when(now())
    if n == 0:
      goto_state idle
"""


def machine(**kw):
    said = []
    externs = {"scale": lambda x: x * 2.5, "label": lambda p, n: "%s%d" % (p, n), "say": said.append}
    m = Machine(flowscript.compile(SRC), externs=externs, **kw)
    m.said = said
    return m


class Compile(unittest.TestCase):
    def test_program_keeps_source_ast_and_warnings(self):
        p = flowscript.compile(SRC)
        self.assertEqual((p.name, p.version), ("demo", 2))
        self.assertEqual(p.source, SRC)
        self.assertEqual(p.ast["type"], "program")
        self.assertEqual(p.warnings, [])
        w = flowscript.compile("int x\nstate a:\n  on boot:\n    if x > 5:\n      pass\n").warnings
        self.assertEqual([d.line for d in w], [4])
        self.assertIn("magic number 5", w[0].message)

    def test_compile_error(self):
        with self.assertRaises(CompileError) as cm:
            flowscript.compile("state main:\n  on boot:\n    y = 1\n")
        self.assertEqual(cm.exception.line, 3)
        self.assertIn("unknown variable 'y'", str(cm.exception))
        self.assertIsInstance(cm.exception, flowscript.FlowError)

    def test_load_from_bytes_path_and_file(self):
        p = flowscript.compile(SRC)
        data = p.to_bytes()
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "p.fsb")
            p.save(path)
            for src in (data, bytearray(data), memoryview(data), path, io.BytesIO(data)):
                q = flowscript.load(src)
                self.assertEqual(q.code, p.code)
        self.assertIsNone(q.ast)
        with self.assertRaises(ValueError):
            flowscript.load(b"not bytecode")
        with self.assertRaises(TypeError):
            flowscript.load(42)


class Run(unittest.TestCase):
    def test_typed_values_cross_as_python(self):
        m = machine().start()
        self.assertEqual(m.state, "idle")
        m.send("ping", 1)
        self.assertEqual(m["last"], "n=1")
        self.assertEqual(m.said, ["n=1"])
        self.assertIsInstance(m["seen"], dt.datetime)
        self.assertEqual(m["seen"], dt.datetime(1970, 1, 1, tzinfo=UTC))
        m.advance(3000)                                   # three beats
        self.assertEqual(m["total"], 7.5)
        when = dt.datetime(2026, 11, 1, 12, 30, 15, 250000, tzinfo=UTC)
        m.send("when", when)
        self.assertEqual(m["seen"], when)
        m["total"] = 1                                    # an int is accepted for a float
        self.assertEqual(m.globals["total"], 1.0)

    def test_states_events_clock_and_state_variables(self):
        events = []
        t = dt.datetime(2026, 1, 2, 3, 4, 5, tzinfo=UTC)
        m = machine(clock=lambda: t.timestamp(), on_event=lambda n, a: events.append((n, a))).start()
        m.send("ping", 5)
        self.assertEqual(m.state, "busy")
        m.send("ping", 7)
        self.assertEqual(m["busy.pings"], 1)
        self.assertEqual(events, [("when", [t])])
        self.assertEqual(m["seen"], t)                    # the script handled its own event
        m.send("ping", 0)
        self.assertEqual(m.state, "idle")
        m.send("ping", 3)
        self.assertEqual(m["busy.pings"], 0)              # reset when busy was entered again
        self.assertTrue(m.idle)

    def test_clock_may_return_a_datetime(self):
        t = dt.datetime(2030, 5, 6, tzinfo=UTC)
        m = machine(clock=lambda: t).start()
        m.send("ping", 2)
        m.send("ping", 1)
        self.assertEqual(m["seen"], t)

    def test_host_timers(self):
        calls = []
        m = machine(on_timer=lambda *a: calls.append(a)).start()
        self.assertEqual(calls, [("beat", True, 1000, True)])
        m.advance(5000)                                   # host runs the timers: no effect
        self.assertEqual(m["total"], 0.0)
        self.assertTrue(m.timer_expired("beat"))
        self.assertEqual(m["total"], 2.5)

    def test_faults_are_reported_with_line_and_handler(self):
        faults = []
        src = "extern f() -> int\nint x\nstate main:\n  on boot:\n    x = 10 / f()\n    x = 99\n"
        m = Machine(flowscript.compile(src), externs={"f": lambda: 0}, on_fault=faults.append).start()
        self.assertEqual(m["x"], 0)                       # the handler was aborted
        self.assertEqual(len(faults), 1)
        f = faults[0]
        self.assertEqual((f.code, f.name, f.line, f.handler), (3, "division by zero", 5, "main.on boot"))
        self.assertEqual(m.faults, faults)

    def test_extern_checks(self):
        p = flowscript.compile(SRC)
        with self.assertRaisesRegex(ValueError, "no host function for extern.*say"):
            Machine(p, externs={"scale": abs, "label": str})
        with self.assertRaisesRegex(ValueError, "declares no extern.*nope"):
            Machine(p, externs={"scale": abs, "label": str, "say": print, "nope": print})

    def test_naive_datetime_is_refused(self):
        m = machine().start()
        with self.assertRaisesRegex(ValueError, "timezone-aware"):
            m.post("when", dt.datetime(2026, 1, 1))

    def test_bytecode_runs_like_the_source(self):
        p = flowscript.compile(SRC)
        externs = {"scale": lambda x: x * 2.5, "label": lambda p, n: "%s%d" % (p, n), "say": lambda t: None}
        a = Machine(p, externs=externs).start()
        b = Machine(p.to_bytes(), externs=externs).start()
        with_names = Machine(flowscript.load(p.to_bytes(debug=True)), externs=externs).start()
        for m in (a, b, with_names):
            m.send("ping", 2)
            m.advance(2000)
        self.assertEqual(a.vm.globals, b.vm.globals)
        self.assertEqual(with_names["total"], 5.0)
        with self.assertRaisesRegex(KeyError, "no global names"):
            b["total"]


class Migrate(unittest.TestCase):
    OLD = """event e
event f
timer t
int x
any_state:
  # shared
  on boot:
    start t every 1s

  on e:
    x = 1

  on f:
    x = 2

initial state a:
  on e:
    x = 10

state b:
  pass
"""

    def test_any_state_is_rewritten(self):
        new, notes = flowscript.migrate(self.OLD)
        p = flowscript.compile(new)                     # valid 0.2
        self.assertNotIn("any_state", new)
        ast = p.ast
        a, b = [i for i in ast["items"] if i["type"] == "state"]
        self.assertEqual([h["event"] for h in a["handlers"] if h["type"] == "on"], ["boot", "e", "f"])
        self.assertEqual([h["event"] for h in b["handlers"] if h["type"] == "on"], ["e", "f"])
        self.assertIn("shared", a["handlers"][0]["note"])     # the comment moved with 'on boot'
        # a's own 'on e' stays (it overrode the shared one); b got the shared one
        m = Machine(p).start()
        m.send("e")
        self.assertEqual(m["x"], 10)
        self.assertTrue(any("timer 't'" in n for n in notes))
        self.assertTrue(any("'on f' is now in a, b" in n for n in notes))

    def test_without_states_and_already_migrated(self):
        new, notes = flowscript.migrate("int x\nany_state:\n  on boot:\n    x = 1\n")
        self.assertIn("state main:", new)
        self.assertEqual(Machine(flowscript.compile(new)).start()["x"], 1)
        self.assertEqual(notes, [])
        self.assertEqual(flowscript.migrate(new), (new, []))

    INTS = """flow old
extern sensor() -> int
event button(int pressed)
int busy = 0
int seen = 0
int n = 0
func ready(int k, int b) -> int:
  return k > 2 and b == 0
state main:
  on button(pressed):
    if pressed:
      busy = 1
    seen = seen + (n > 1)
    if busy == 1 and ready(n, seen) == 0:
      n = n + 1
    if sensor():
      busy = 0
"""

    def test_truth_ints_become_bools(self):
        new, notes = flowscript.migrate(self.INTS)
        self.assertIn("bool busy = false", new)
        self.assertIn("func ready(int k, int b) -> bool:", new)
        self.assertIn("event button(int pressed)", new)       # the host's signatures stay
        self.assertIn("if pressed != 0:", new)                 # an int condition is compared
        self.assertIn("busy = true", new)
        self.assertIn("seen = seen + int(n > 1)", new)         # a truth value counted
        self.assertIn("if busy and not ready(n, seen):", new)  # busy == 1 -> busy, f() == 0 -> not f()
        self.assertIn("if sensor() != 0:", new)
        self.assertIn("int seen = 0", new)                     # a counter stays int
        self.assertTrue(any("'busy' holds only true/false" in n for n in notes), notes)
        self.assertTrue(any("ready() returns only true/false" in n for n in notes), notes)
        m = Machine(flowscript.compile(new), externs={"sensor": lambda: 0}).start()
        m.send("button", 1)
        self.assertIs(m["busy"], True)
        self.assertEqual(flowscript.migrate(new), (new, []))   # migrating again changes nothing

    THREADED = """flow t
extern quote(float px, int reduce_only)
event tick(float px)

# state passed through functions (they can't see globals)
int chosen = false
int seen   = 0      # a counter

func step(int chosen, int n) -> int, int:
  if not chosen:
    chosen = true
  return chosen, n + 1

func send(float px, int reduce):
  if reduce:
    quote(px, 1)
  else:
    quote(px, 0)

state main:
  on tick(px):
    chosen, seen = step(chosen, seen)
    send(px, false)
    if chosen and (seen > 2 or px > 1.0):  # keep this comment
      send(px, true)
"""

    def test_values_are_followed_through_functions_and_the_layout_is_kept(self):
        new, notes = flowscript.migrate(self.THREADED)
        old_lines, new_lines = self.THREADED.split("\n"), new.split("\n")
        self.assertEqual(len(old_lines), len(new_lines))
        changed = [(a, b) for a, b in zip(old_lines, new_lines) if a != b]
        self.assertEqual(changed, [
            ("int chosen = false", "bool chosen = false"),
            ("func step(int chosen, int n) -> int, int:", "func step(bool chosen, int n) -> bool, int:"),
            ("func send(float px, int reduce):", "func send(float px, bool reduce):")])
        self.assertTrue(any("step() returns only true/false as result 1" in n for n in notes), notes)
        self.assertTrue(any("send() takes only true/false for 'reduce'" in n for n in notes), notes)
        sent = []
        m = Machine(flowscript.compile(new), externs={"quote": lambda px, r: sent.append(r)}).start()
        for _ in range(3):
            m.send("tick", 0.5)
        self.assertEqual(sent, [0, 0, 0, 1])          # the extern still gets ints

    def test_a_restructured_program_is_printed_whole(self):
        new, _notes = flowscript.migrate("int x\nany_state:\n  on boot:\n    if x:\n      x = 2\n")
        self.assertIn("state main:\n  on boot:\n    if x != 0:", new)


class Bools(unittest.TestCase):
    SRC = """flow b
extern fix() -> bool
extern count() -> int
extern show(bool b, int n)
event button(bool pressed)
bool last = false
int total = 0
state main:
  on button(pressed):
    last = pressed and fix()
    total = total + count()
    show(last, total)
"""

    def test_host_values_are_lenient(self):
        shown = []
        m = Machine(flowscript.compile(self.SRC), externs={
            "fix": lambda: 7,               # an int for a bool: non-zero is true
            "count": lambda: True,          # a bool for an int: 1
            "show": lambda b, n: shown.append((b, n))}).start()
        m.send("button", 1)
        self.assertEqual(shown, [(True, 1)])
        self.assertIs(m["last"], True)
        m.send("button", False)
        self.assertEqual(shown[-1], (False, 2))

    def test_bool_globals_and_snapshot(self):
        p = flowscript.compile(self.SRC)
        m = Machine(p, externs={"fix": lambda: True, "count": lambda: 0, "show": lambda b, n: None}).start()
        m.send("button", True)
        snap = m.snapshot()
        m2 = Machine(p, externs={"fix": lambda: True, "count": lambda: 0, "show": lambda b, n: None})
        m2.restore(snap)
        self.assertIs(m2["last"], True)


class Svg(unittest.TestCase):
    def test_every_program_draws_valid_svg(self):
        for fn in PROGRAMS:
            with open(fn) as f:
                src = f.read()
            for view in ("flow", "states"):
                with self.subTest(fn=os.path.basename(fn), view=view):
                    svg = flowscript.to_svg(src, view)
                    doc = xml.dom.minidom.parseString(svg)
                    self.assertEqual(doc.documentElement.tagName, "svg")
                    self.assertNotIn("<script", svg)

    def test_inputs_and_options(self):
        p = flowscript.compile(SRC)
        self.assertEqual(flowscript.to_svg(p), flowscript.to_svg(SRC))
        self.assertEqual(flowscript.to_svg(p.ast), flowscript.to_svg(SRC))
        cur = flowscript.to_svg(p, state="busy")
        self.assertIn('class="state cur" data-state="busy"', cur)
        self.assertIn("\u25c0 current", cur)
        self.assertIn('class="nd sd-state cur" data-state="busy"', flowscript.to_svg(p, "states", state="busy"))
        self.assertIn('width="100%"', flowscript.to_svg(p, width="100%"))
        self.assertIn("prefers-color-scheme", flowscript.to_svg(p))
        self.assertNotIn("prefers-color-scheme", flowscript.to_svg(p, theme="light"))
        self.assertIn("aria-label=\"flow demo\"", flowscript.to_svg(p))
        with self.assertRaises(TypeError):
            flowscript.to_svg(flowscript.load(p.to_bytes()))
        with self.assertRaises(ValueError):
            flowscript.to_svg(p, view="nope")

    def test_svg_parts(self):
        import xml.dom.minidom
        src = open(os.path.join(ROOT, "examples", "gps_tracker.fs")).read()
        whole = flowscript.to_svg(src)
        size = lambda svg: [int(v) for v in svg.split('viewBox="0 0 ')[1].split('"')[0].split()]
        for only in ("decls", "funcs", "func:send_report", "state:parked", "on:driving.report"):
            for layout in ("row", "column"):
                with self.subTest(only=only, layout=layout):
                    svg = flowscript.to_svg(src, only=only, layout=layout, state="parked")
                    xml.dom.minidom.parseString(svg)
                    self.assertNotEqual(svg, whole)
                    w, h = size(svg)
                    self.assertLessEqual(w, size(whole)[0])
        part = lambda only, **kw: flowscript.to_svg(src, only=only, **kw)
        self.assertIn("SYSTEM INTERFACE", part("decls"))
        self.assertNotIn("SYSTEM INTERFACE", part("funcs"))
        self.assertNotIn("data-state=", part("funcs"))
        self.assertIn("func send_report", part("func:send_report"))
        self.assertNotIn("func battery_ok", part("func:send_report"))
        one = part("state:parked", state="parked")
        self.assertIn('class="state cur" data-state="parked"', one)
        self.assertNotIn('data-state="driving"', one)
        self.assertIn("on report", part("on:driving.report"))
        self.assertNotIn("data-state=", part("on:driving.report"))
        # a column is narrower and taller than a row
        row, col = size(part("state:parked")), size(part("state:parked", layout="column"))
        self.assertLess(col[0], row[0])
        self.assertGreater(col[1], row[1])
        self.assertNotEqual(part("state:parked"), part("state:driving"))     # distinct id prefixes too
        for bad in ("nope", "func:nope", "state:nope", "on:parked.nope", "on:nope.report", "func:", "decls:x"):
            with self.assertRaises(ValueError):
                part(bad)
        with self.assertRaises(ValueError):
            flowscript.to_svg(src, "states", only="decls")
        with self.assertRaises(ValueError):
            flowscript.to_svg(src, layout="diagonal")

    def test_interface(self):
        src = """flow shop
param int size = 2 in 1..10
param float gap = 0.5
extern quote(int side, float price)
event fill(int side)
timer poll
const RING = 4
int head = 0
initial state idle:
    int seen = 0
    on fill(side):
        seen = seen + 1
        goto_state busy
state busy:
    on poll:
        quote(1, gap)
    on exit:
        head = 0
func twice(int x) -> int:
    return x * 2
"""
        p = flowscript.compile(src)
        want = {"params": ["size", "gap"], "externs": ["quote"], "events": ["fill"], "timers": ["poll"],
                "consts": ["RING"], "vars": ["head"], "states": ["idle", "busy"], "funcs": ["twice"],
                "state_vars": {"idle": ["seen"], "busy": []},
                "handlers": {"idle": ["fill"], "busy": ["poll", "exit"]}}
        self.assertEqual(p.interface(), want)
        # from bytecode: no constants; the compiler's 'on enter' resets idle's variables
        b = flowscript.load(p.to_bytes(debug=True)).interface()
        self.assertEqual(b["consts"], [])
        self.assertEqual(b["vars"], ["head"])
        self.assertEqual(b["state_vars"], want["state_vars"])
        self.assertEqual(sorted(b["handlers"]["idle"]), ["enter", "fill"])
        for k in ("params", "externs", "events", "timers", "states", "funcs"):
            self.assertEqual(b[k], want[k])
        bare = flowscript.load(p.to_bytes()).interface()
        self.assertEqual((bare["vars"], bare["state_vars"]), ([], {"idle": [], "busy": []}))
        # every handler name draws
        for st, evs in want["handlers"].items():
            for ev in evs:
                flowscript.to_svg(p, only="on:%s.%s" % (st, ev))

    def test_ids_are_unique_per_chart(self):
        a = flowscript.to_svg(SRC)
        b = flowscript.to_svg(SRC, state="busy")
        c = flowscript.to_svg(SRC, "states")
        prefix = lambda s: s.split('marker id="')[1].split("-arr")[0]
        self.assertEqual(len({prefix(a), prefix(b), prefix(c)}), 3)
        self.assertEqual(prefix(a), prefix(flowscript.to_svg(SRC)))       # stable
        self.assertIn('id="x-arr"', flowscript.to_svg(SRC, id_prefix="x"))


if __name__ == "__main__":
    unittest.main()
