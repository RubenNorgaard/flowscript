"""The device runtime (c/fsdev.c) through its desktop port c/fsdev-sim (sanitized), driven by
flowscript.device as a real device would be over its console."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import flowscript
from flowscript import FlowError
from flowscript.device import Device, DeviceError

C = os.path.join(os.path.dirname(__file__), "..", "c")

BLINK = '''flow blink
param int period = 500 in 50..5000
extern led(int r, int g, int b)
extern gpio_watch(int pin)
extern deep_sleep(int ms)
event button(bool pressed)
event gpio(int pin, int level)
event wake(int cause)
timer t
int lit = 0
int presses = 0
initial state blinking:
    on boot:
        gpio_watch(4)
        start t every period
    on params:
        start t every period
    on t:
        lit = 1 - lit
        led(lit * 255, 0, 0)
    on button(pressed):
        if pressed:
            presses = presses + 1
            info "pressed {presses} times"
            goto_state resting
    on gpio(pin, level):
        info "pin {pin} is {level}"
state resting:
    on enter:
        led(0, 0, 255)
        deep_sleep(1000)
    on wake(cause):
        info "woke ({cause})"
        goto_state blinking
'''


class Sim(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run(["make", "-s", "fsdev-sim"], cwd=C, check=True, stdout=subprocess.DEVNULL)

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="fsdev")
        self.console = []
        self.dev = self.boot()

    def boot(self, image=None):
        return Device.sim(self.dir, image=image, on_console=self.console.append)

    def reboot(self, image=None):
        self.dev.close()
        self.dev = self.boot(image)

    def tearDown(self):
        self.dev.close()
        shutil.rmtree(self.dir, ignore_errors=True)

    def tick(self, ms):
        self.dev.send("sim tick %d" % ms)
        self.dev.request("hello")             # everything before the answer has arrived

    def test_empty_device(self):
        self.assertEqual(self.dev.hello(), {"protocol": 1, "board": "sim", "loaded": False})
        self.assertEqual(self.dev.status()["run"], "none")
        with self.assertRaises(DeviceError) as cm:
            self.dev.start()
        self.assertEqual(cm.exception.code, "image")

    def test_deploy_params_timers(self):
        h = self.dev.deploy(BLINK, board="sim")
        st = self.dev.status()
        self.assertEqual((st["image"], st["slot"], st["state"], st["program"]), (h, "A", "blinking", "blink"))
        self.dev.params(period=100)
        self.tick(250)
        self.assertEqual([c for c in self.console if c.startswith("LED")], ["LED 255 0 0", "LED 0 0 0"])
        with self.assertRaises(DeviceError) as cm:
            self.dev.params(period=1)
        self.assertEqual((cm.exception.code, cm.exception.message), ("range", "period"))

    def test_events_logs_and_deep_sleep(self):
        self.dev.deploy(BLINK, board="sim")
        self.dev.send("sim gpio 4 0")
        self.dev.send("sim button 1")
        self.dev.request("hello")
        logs = [n.words[1] for n in self.dev.notices if n.kind == "log"]
        self.assertEqual(logs, ['"pin 4 is 0"', '"pressed 1 times"', '"woke (1)"'])
        self.assertIn(("woke", ["restored"]), [(n.kind, n.words) for n in self.dev.notices])
        st = self.dev.status()
        self.assertEqual((st["state"], st["globals"][2]), ("blinking", 1))     # presses survived the sleep

    def test_a_b_slots_and_rollback(self):
        h1 = self.dev.deploy(BLINK, board="sim")
        h2 = self.dev.deploy(BLINK.replace("period = 500", "period = 400"), board="sim")
        self.assertEqual(self.dev.status()["slot"], "B")
        self.dev.send("sim button 1")                     # presses = 1 (through a sleep and wake)
        self.dev.params(period=250)
        # a program needing an extern the board lacks: refused by the device, B keeps running
        bad = "extern frob()\nevent go\nstate a:\n    on go:\n        frob()\n"
        with self.assertRaises(DeviceError) as cm:
            self.dev.deploy(bad)                          # no board given: the device itself refuses
        self.assertEqual(cm.exception.code, "unbound")
        st = self.dev.status()
        self.assertEqual((st["image"], st["slot"], st["run"]), (h2, "B", "running"))
        # ... and carries on as it was: its variables and parameters
        self.assertEqual((st["globals"][2], st["params"]["period"]), (1, 250))
        # an image damaged on the way
        img = flowscript.compile(BLINK).to_bytes()
        self.dev.request("deploy-begin %d" % len(img))
        bad_img = img[:10] + bytes([img[10] ^ 1]) + img[11:]
        for off in range(0, len(bad_img), 512):
            self.dev.request("deploy-data %d %s" % (off, bad_img[off:off + 512].hex()))
        with self.assertRaises(DeviceError) as cm:
            self.dev.request("deploy-end %08x" % __import__("zlib").crc32(img))
        self.assertIn(cm.exception.code, ("hash", "image"))
        self.assertEqual(self.dev.status()["image"], h2)
        self.assertNotEqual(h1, h2)
        # the host-side check catches it before anything is sent
        with self.assertRaises(FlowError):
            self.dev.deploy(bad, board="esp32c6-devkitc-1")

    def test_survives_reboot(self):
        h = self.dev.deploy(BLINK, board="sim")
        self.dev.params(period=300)
        self.reboot()
        st = self.dev.status()
        self.assertEqual((st["image"], st["params"]["period"], st["run"]), (h, 300, "running"))

    def test_builtin_image(self):
        path = os.path.join(self.dir, "builtin.fsb")
        with open(path, "wb") as f:
            f.write(flowscript.compile(BLINK).to_bytes())
        self.reboot(image=path)
        st = self.dev.status()
        self.assertEqual((st["slot"], st["program"]), ("built-in", "blink"))

    def test_observe(self):
        self.dev.deploy(BLINK, board="sim")
        frames = []
        self.dev.on_frame = frames.append
        self.dev.observe(True)
        self.dev.send("sim button 1")
        self.dev.request("hello")
        from flowscript.transport import decode_frame_line
        mon = flowscript.Monitor(flowscript.compile(BLINK))
        for f in frames:
            mon.feed(decode_frame_line(f[4:].encode()))
        self.assertEqual((mon.state, mon["presses"]), ("blinking", 1))

    def test_cli(self):
        src = os.path.join(self.dir, "b.fs")
        with open(src, "w") as f:
            f.write(BLINK)
        self.dev.close()
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
        run = lambda *a: subprocess.run([sys.executable, "-m", "flowscript", "device", "--sim", self.dir] + list(a),
                                        capture_output=True, text=True, env=env,
                                        cwd=os.path.join(os.path.dirname(__file__), ".."))
        r = run("deploy", src, "--board", "esp32c6-devkitc-1")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("running", r.stdout)
        r = run("status")
        self.assertIn("state blinking", r.stdout)
        r = run("params", "period", "1")
        self.assertEqual(r.returncode, 1)
        self.assertIn("range: period", r.stderr)
        self.dev = self.boot()


if __name__ == "__main__":
    unittest.main()
