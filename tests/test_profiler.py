"""flowscript.profile: counts from a recorded run (replayed step by step)."""
import io
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stdout

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import flowscript
from flowscript.cli import main

SRC = '''flow p
extern level() -> int
extern act(int x)
event go
event idle_event
int n = 0
func twice(int x) -> int:
    return x * 2
func unused() -> int:
    return 1
initial state a:
    on go:
        n = n + 1
        if level() > 10:
            act(twice(level()))
        elif level() > 5:
            act(1)
        else:
            act(0)
        if n >= 4:
            goto_state b
state b:
    on idle_event:
        pass
'''


def recorded(levels):
    frames = []
    lv = iter(levels)
    m = flowscript.Machine(flowscript.compile(SRC), externs={"level": lambda: next(lv), "act": lambda x: None},
                           record=frames.append)
    m.start()
    m.run()
    for _ in range(4):
        m.send("go")
    m.record_flush()
    return b"".join(frames)


class Profiler(unittest.TestCase):
    # level() is called by the conditions in order: 20 -> first branch (and twice(level())),
    # 3, 3 -> else, 7, 7 -> elif, 1, 1 -> else
    LEVELS = [20, 20, 3, 3, 7, 7, 1, 1]

    def test_counts(self):
        prof = flowscript.profile(SRC, recorded(self.LEVELS))
        h = prof.handlers["a.on go"]
        self.assertEqual((h.runs, h.faults), (4, 0))
        self.assertGreater(h.max_instructions, 0)
        self.assertEqual(h.instructions, sum(v for k, v in prof.routines.items() if k in ("a.on go", "func twice")))
        self.assertEqual(prof.calls, {"twice": 1})
        self.assertEqual(prof.externs, {"level": 8, "act": 4})
        self.assertEqual(prof.never_ran(), ["func unused", "b.on idle_event"])
        first, second = prof.decisions
        self.assertEqual((first.evaluated, first.branches),
                         (4, [("yes: level() > 10", 1), ("yes: level() > 5", 1), ("else", 2)]))
        self.assertEqual((second.evaluated, second.branches), (4, [("yes: n >= 4", 1), ("no", 3)]))
        self.assertEqual(prof.budget, 10000)
        text = prof.report()
        self.assertIn("a.on go", text)
        self.assertIn("never ran: func unused, b.on idle_event", text)

    def test_text_transport_and_json(self):
        from flowscript.transport import encode_frame
        from flowscript.record import Reader
        data = recorded(self.LEVELS)
        a = flowscript.profile(SRC, data)
        # the same recording as '#FS:' console lines, with other console output around it
        from flowscript.transport import split_frames
        frames, _ = split_frames(data)
        text = b"boot: hello\n" + b"".join(encode_frame(f) for f in frames) + b"bye\n"
        b = flowscript.profile(SRC, text)
        self.assertEqual(a.to_dict(), b.to_dict())
        self.assertIn('"decisions"', a.to_json())

    def test_svg_heat(self):
        prof = flowscript.profile(SRC, recorded(self.LEVELS))
        svg = flowscript.to_svg(SRC, heat=prof.heat)
        self.assertIn("×4", svg)                 # on go ran 4 times
        self.assertIn(">yes 1<", svg)
        self.assertIn(">no 3<", svg)
        self.assertIn(" cold", svg)                    # unused() never ran
        self.assertIn(".fs-chart .heat", svg)
        self.assertNotIn(".fs-chart .heat", flowscript.to_svg(SRC))
        self.assertNotEqual(flowscript.to_svg(SRC, heat=prof.heat), flowscript.to_svg(SRC))

    def test_needs_source(self):
        with self.assertRaises(ValueError):
            flowscript.profile(flowscript.load(flowscript.compile(SRC).to_bytes()), recorded(self.LEVELS))

    def test_cli(self):
        with tempfile.TemporaryDirectory() as d:
            src, rec, svg = (os.path.join(d, n) for n in ("p.fs", "p.rec", "p.svg"))
            open(src, "w").write(SRC)
            open(rec, "wb").write(recorded(self.LEVELS))
            out = io.StringIO()
            with redirect_stdout(out):
                self.assertEqual(main(["profile", src, rec, "--svg", svg, "--only", "state:a"]), 0)
            self.assertIn("decisions:", out.getvalue())
            self.assertIn("×4", open(svg).read())


if __name__ == "__main__":
    unittest.main()
