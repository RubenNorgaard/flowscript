"""fsd, the runner daemon (FSD.md), driven through flowscript.daemon.  Runs the sanitized
build (c/fsd-asan), so memory errors fail the tests too."""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import flowscript
from flowscript import HostProfile, FlowError
from flowscript.daemon import Client, Adapter, FsdError, Action

ROOT = os.path.join(os.path.dirname(__file__), "..")
C = os.path.join(ROOT, "c")
FSD = os.path.join(C, "fsd-asan")

SRC = '''flow maker
param float size = 1.0 in 0.1..10.0
require size < 5.0 or fair_ok: "big sizes need fair_ok"
param bool fair_ok = false
extern fair() -> float
extern quote(int side, float price, float size)
extern mem(int i) -> float
extern set_mem(int i, float v)
extern clamp(float x, float lo, float hi) -> float
extern random_int(int lo, int hi) -> int
event tick
event fill(int side, float price)
timer t
int ticks = 0
initial state idle:
    on boot:
        info "booted with size {size}"
    on tick:
        ticks = ticks + 1
        set_mem(0, mem(0) + 1.0)
        quote(1, clamp(fair() - 0.5, 0.0, 1000.0), size)
        if ticks >= 2:
            goto_state busy
    on fill(side, price):
        warning "fill {side} at {price}"
state busy:
    on enter:
        start t every 1s
    on t:
        quote(-1, fair() + mem(0), size)
'''

HOST = HostProfile('''flow shop
# @read
extern fair() -> float
extern quote(int side, float price, float size)
# @store
extern mem(int i) -> float
# @store
extern set_mem(int i, float v)
# @pure
extern clamp(float x, float lo, float hi) -> float
# @pure
extern random_int(int lo, int hi) -> int
event tick
event fill(int side, float price)
''')

T0 = 1_800_000_000_000


def build():
    subprocess.run(["make", "-s", "fsd-asan"], cwd=C, check=True, stdout=subprocess.DEVNULL)


class Daemon:
    """An fsd process on a temporary state directory and socket."""

    def __init__(self, state=None):
        self.dir = tempfile.mkdtemp(prefix="fsd")
        self.state = state or os.path.join(self.dir, "state")
        self.sock = os.path.join(self.dir, "sock")
        self.proc = None

    def start(self):
        self.log = open(os.path.join(self.dir, "log"), "a")
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
        self.proc = subprocess.Popen([FSD, "-d", self.state, "-s", self.sock, "-n", "1", "-t", "5"],
                                     stderr=self.log, env=env)
        for _ in range(200):
            if os.path.exists(self.sock):
                probe = socket.socket(socket.AF_UNIX)
                try:
                    probe.connect(self.sock)
                    return self
                except OSError:
                    pass
                finally:
                    probe.close()
            time.sleep(0.01)
        raise RuntimeError("fsd did not start:\n" + self.output())

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(10)
        code = self.proc.returncode if self.proc else 0
        self.proc = None
        self.log.close()
        return code

    def output(self):
        with open(os.path.join(self.dir, "log")) as f:
            return f.read()

    def cleanup(self):
        if self.proc:
            self.stop()
        shutil.rmtree(self.dir, ignore_errors=True)


class FsdTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def setUp(self):
        self.d = Daemon().start()
        self.c = Client(self.d.sock)

    def tearDown(self):
        self.c.close()
        code = self.d.stop()
        out = self.d.output()
        self.d.cleanup()
        self.assertEqual(code, 0, out)
        self.assertNotIn("ERROR: AddressSanitizer", out)
        self.assertNotIn("runtime error", out)

    def deploy(self, name="m", src=SRC, clock="external", **kw):
        h = self.c.deploy(name, src, host=HOST, **kw)
        self.c.clock(name, clock)
        return h


class Lifecycle(FsdTest):
    def test_deploy_start_status(self):
        h = self.deploy()
        self.assertEqual(h, "%08x" % (__import__("zlib").crc32(flowscript.compile(SRC).to_bytes())))
        self.assertEqual(self.c.list(), [{"name": "m", "run": "stopped", "state": None, "image": h,
                                          "program": "maker"}])
        self.assertEqual(self.c.start("m"), "boot")
        st = self.c.status("m")
        self.assertEqual((st["run"], st["clock"], st["state"], st["program"]), ("running", "external", "idle", "maker"))
        self.assertEqual(st["params"], {"size": 1.0, "fair_ok": False})
        self.assertEqual(st["externs"], {"fair": "read", "quote": "action", "mem": "store", "set_mem": "store",
                                         "clamp": "pure", "random_int": "pure"})
        self.assertEqual(self.c.source("m"), SRC)
        self.assertEqual(self.c.start("m"), "running")

    def test_errors(self):
        with self.assertRaises(FsdError) as cm:
            self.c.start("nope")
        self.assertEqual(cm.exception.code, "unknown")
        with self.assertRaises(FsdError) as cm:
            self.c.request("deploy x zz")
        self.assertEqual(cm.exception.code, "arg")
        with self.assertRaises(FsdError) as cm:
            self.c.request("deploy x 00112233")
        self.assertEqual(cm.exception.code, "image")
        with self.assertRaises(FsdError) as cm:
            self.c.request("deploy ../x 00")
        self.assertIn("bad runner name", cm.exception.message)
        with self.assertRaises(FsdError) as cm:
            self.c.request("frobnicate")
        with self.assertRaises(FlowError) as cm:                 # the host check runs before sending
            self.c.deploy("m", SRC.replace("event tick", "event tock").replace("on tick", "on tock"), host=HOST)
        self.assertIn("the host has no event tock", str(cm.exception))
        self.assertEqual(self.c.list(), [])

    def test_pure_must_be_in_the_library(self):
        src = "extern frob(int x) -> int\nstate a:\n    on boot:\n        int y = frob(1)\n"
        with self.assertRaises(FsdError) as cm:
            self.c.deploy("p", src, kinds={"frob": "pure"})
        self.assertEqual(cm.exception.code, "pure")
        with self.assertRaises(FsdError) as cm:
            self.c.deploy("p", src, kinds={"frob": "action"})
        self.assertEqual(cm.exception.code, "kind")
        self.assertEqual(self.c.list(), [])

    def test_params(self):
        self.deploy()
        self.c.params("m", size=2.0)
        self.assertEqual(self.c.status("m")["params"]["size"], 2.0)
        with self.assertRaises(FsdError) as cm:
            self.c.params("m", size=50.0)
        self.assertEqual((cm.exception.code, cm.exception.message), ("range", "size"))
        with self.assertRaises(FsdError) as cm:
            self.c.params("m", size=6.0)
        self.assertEqual(cm.exception.code, "rule")
        self.assertIn("big sizes need fair_ok", cm.exception.message)
        self.c.params("m", size=6.0, fair_ok=True)                 # atomic: together they keep the rule
        with self.assertRaises(FsdError) as cm:
            self.c.params("m", nope=1)
        self.assertEqual(self.c.status("m")["params"], {"size": 6.0, "fair_ok": True})

    def test_remove(self):
        self.deploy()
        self.c.start("m")
        self.c.remove("m")
        self.assertEqual(self.c.list(), [])
        self.assertEqual(os.listdir(self.d.state), [])


class LockStep(FsdTest):
    def test_actions_values_store_timers(self):
        self.deploy()
        a = Adapter(self.d.sock)
        self.c.params("m", size=2.0)
        self.c.start("m")
        a.set("*", "fair", value=100.0)
        a.post("m", "tick")
        self.assertEqual(a.run(T0), [Action("m", "quote", (1, 99.5, 2.0))])
        a.set("m", "fair", value=200.0)                        # the runner's own value wins over "*"
        a.post("m", "tick")
        self.assertEqual(a.run(T0 + 10), [Action("m", "quote", (1, 199.5, 2.0))])
        self.assertEqual(self.c.status("m")["state"], "busy")
        self.assertEqual(a.run(T0 + 500), [])
        self.assertEqual(a.run(T0 + 3010), [Action("m", "quote", (-1, 202.0, 2.0))] * 3)   # timer every 1s
        self.assertEqual(self.c.store("m"), {"mem(0)": 2.0})
        st = self.c.status("m")
        self.assertEqual(st["globals"][2], 2)                     # ticks (after the 2 parameters)
        self.assertEqual((st["stats"]["actions"], st["stats"]["faults"]), (5, 0))
        a.close()

    def test_unset_read_faults(self):
        self.deploy()
        a = Adapter(self.d.sock)
        notices = []
        a.on_notice = notices.append
        self.c.start("m")
        a.post("m", "tick")
        self.assertEqual(a.run(T0), [])                          # fair() unknown: the handler faults
        kinds = [(n.kind, n.words[:2]) for n in notices]
        self.assertIn(("notice", ["unset", "fair()"]), kinds)
        self.assertIn(("fault", ["10"]), [(k, w[:1]) for k, w in kinds])
        st = self.c.status("m")
        self.assertEqual((st["stats"]["unset"], st["faults"][0][0], st["faults"][0][2]), (1, 10, "idle"))
        a.close()

    def test_values_by_argument(self):
        src = '''extern level(int i) -> float
extern out(float x)
event go(int i)
state a:
    on go(i):
        out(level(i))
'''
        self.c.deploy("v", src)
        self.c.clock("v", "external")
        self.c.start("v")
        a = Adapter(self.d.sock)
        a.set("*", "level", "*", value=-1.0)
        a.set("*", "level", 2, value=2.5)
        for i in (1, 2):
            a.post("v", "go", i)
        self.assertEqual([x.args for x in a.run(T0)], [(-1.0,), (2.5,)])
        a.close()

    def test_post_to_all(self):
        self.deploy("m1")
        self.deploy("m2")
        self.c.deploy("other", "event x\nstate a:\n    on x:\n        pass\n")
        for n in ("m1", "m2", "other"):
            self.c.start(n)
        a = Adapter(self.d.sock)
        a.set("*", "fair", value=10.0)
        self.assertEqual(a.post("*", "tick"), 2)                  # only the runners that declare it
        self.assertEqual(sorted(x.runner for x in a.run(T0)), ["m1", "m2"])
        self.assertEqual(a.run(T0, "m2"), [])
        a.close()

    def test_random_is_seeded_per_runner(self):
        src = '''extern random_int(int lo, int hi) -> int
extern out(int x)
event go
state a:
    on go:
        out(random_int(1, 1000000))
'''
        got = {}
        a = Adapter(self.d.sock)
        for name in ("r1", "r2", "r1b"):
            self.c.deploy(name, src, kinds={"random_int": "pure"})
            self.c.clock(name, "external")
            self.c.start(name)
            for _ in range(3):
                a.post(name, "go")
            got[name] = [x.args[0] for x in a.run(T0, name)]
        self.assertNotEqual(got["r1"], got["r2"])
        self.assertEqual(len(set(got["r1"])), 3)
        self.c.remove("r1")
        self.c.deploy("r1", src, kinds={"random_int": "pure"})        # same name: same sequence
        self.c.clock("r1", "external")
        self.c.start("r1")
        for _ in range(3):
            a.post("r1", "go")
        self.assertEqual([x.args[0] for x in a.run(T0, "r1")], got["r1"])
        a.close()


class FreeRunning(FsdTest):
    def test_wall_clock_timers_and_events(self):
        src = '''extern ping(int n)
event go
timer t
int n = 0
state a:
    on go:
        start t every 20ms
    on t:
        n = n + 1
        ping(n)
        if n == 3:
            stop t
'''
        self.c.deploy("w", src)
        self.c.start("w")
        a = Adapter(self.d.sock)
        a.post("w", "go")
        deadline = time.time() + 5
        while len(a.actions) < 3 and time.time() < deadline:
            a.pump(0.05)
        self.assertEqual([x.args for x in a.take()], [(1,), (2,), (3,)])
        a.close()


class Persistence(FsdTest):
    def test_restart_resumes_from_snapshot(self):
        self.deploy()
        self.c.params("m", size=3.0)
        self.c.start("m")
        a = Adapter(self.d.sock)
        a.set("*", "fair", value=100.0)
        for t in (T0, T0 + 1):
            a.post("m", "tick")
            a.run(t)
        a.close()
        self.c.close()
        self.assertEqual(self.d.stop(), 0)
        self.d.start()                                            # same state directory
        self.c = Client(self.d.sock)
        st = self.c.status("m")
        self.assertEqual((st["run"], st["state"], st["params"]["size"], st["globals"][2]),
                         ("running", "busy", 3.0, 2))
        self.assertEqual(self.c.store("m"), {"mem(0)": 2.0})
        self.assertEqual(st["clock"], "external")

    def test_stopped_stays_stopped(self):
        self.deploy()
        self.c.start("m")
        self.c.stop("m")
        self.c.close()
        self.d.stop()
        self.d.start()
        self.c = Client(self.d.sock)
        self.assertEqual(self.c.status("m")["run"], "stopped")
        self.assertEqual(self.c.start("m"), "restored")

    def test_redeploy(self):
        self.deploy()
        self.c.params("m", size=4.0)
        self.c.start("m")
        a = Adapter(self.d.sock)
        a.set("*", "fair", value=1.0)
        a.post("m", "tick")
        a.run(T0)
        # same image: the state is kept; another image boots, parameters that fit are kept
        self.deploy()
        self.assertEqual(self.c.status("m")["globals"][2], 1)
        self.deploy(src=SRC.replace("ticks >= 2", "ticks >= 3"))
        st = self.c.status("m")
        self.assertEqual((st["run"], st["globals"][2], st["params"]["size"]), ("running", 0, 4.0))
        a.close()


class Watching(FsdTest):
    def test_monitor_and_logs(self):
        self.deploy()
        logs = []
        self.c.subscribe("m", "log", lambda *x: logs.append(x))
        self.c.start("m")
        mon = self.c.monitor("m")
        a = Adapter(self.d.sock)
        a.set("*", "fair", value=5.0)
        a.post("m", "fill", -1, 4.5)
        a.post("m", "tick")
        a.post("m", "tick")
        a.run(T0)
        self.c.pump(0.2)
        self.assertEqual(mon.state, "busy")
        self.assertEqual(mon["ticks"], 2)
        self.assertEqual(logs, [("info", "booted with size 1.0"), ("warning", "fill -1 at 4.5")])
        a.close()

    def test_record_stream_replays(self):
        self.deploy()
        lines = []
        self.c.start("m")
        self.c.subscribe("m", "record", lines.append)
        a = Adapter(self.d.sock)
        a.set("*", "fair", value=5.0)
        a.post("m", "tick")
        a.post("m", "tick")
        a.run(T0)
        a.run(T0 + 2000)
        self.c.request("snapshot m")                 # any request: the pushed lines before it arrive
        from flowscript.transport import decode_frame_line
        data = b"".join(decode_frame_line(x[4:].encode()) for x in lines)
        r = flowscript.Replay(flowscript.compile(SRC))
        r.feed(data)
        self.assertEqual((r.state, r["ticks"]), ("busy", 2))
        a.close()


class Profiling(FsdTest):
    def test_live_profile_matches_the_replayed_one(self):
        self.deploy()
        lines = []
        self.c.start("m")
        self.c.subscribe("m", "record", lines.append)
        a = Adapter(self.d.sock)
        a.set("*", "fair", value=5.0)
        a.post("m", "fill", 1, 4.5)
        for i in range(3):
            a.post("m", "tick")
            a.run(T0 + i * 700)
        live = self.c.profile("m")
        from flowscript.transport import decode_frame_line
        rec = b"".join(decode_frame_line(x[4:].encode()) for x in lines)
        offline = flowscript.profile(SRC, rec)
        self.assertEqual(live["externs"]["fair"], offline.externs["fair"])
        for name, h in offline.handlers.items():
            self.assertEqual((live["handlers"][name]["runs"], live["handlers"][name]["instructions"],
                              live["handlers"][name]["max"]), (h.runs, h.instructions, h.max_instructions), name)
        self.assertEqual(live["handlers"]["busy.on t"]["runs"], 0)
        self.assertGreater(live["handlers"]["idle.on tick"]["runs"], 0)
        self.assertEqual(live["budget"], 10000)
        a.close()


if __name__ == "__main__":
    unittest.main()
