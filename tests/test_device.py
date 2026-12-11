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
import flowscript.boards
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


class _SimBoard(unittest.TestCase):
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



class Sim(_SimBoard):
    def test_empty_device(self):
        self.assertEqual(self.dev.hello(), {"protocol": 1, "board": "sim", "loaded": False, "name": "flowscript-sim"})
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

    def test_observe_on_and_off_again(self):
        # the frame buffer is taken from the heap at "observe on" and given back at "off"
        self.dev.deploy(BLINK, board="sim")
        frames = []
        self.dev.on_frame = frames.append
        for _ in range(3):
            self.dev.observe(True)
            self.dev.request("hello")
            n = len(frames)
            self.assertGreater(n, 0)            # the keyframe
            self.dev.observe(False)
            self.dev.send("sim button 1")
            self.dev.request("hello")
            self.assertEqual(len(frames), n)    # nothing while not observing
            frames.clear()
        self.reboot()                           # off is kept across a reboot too
        self.dev.on_frame = frames.append
        self.dev.send("sim button 1")
        self.dev.request("hello")
        self.assertEqual(frames, [])

    def test_long_strings(self):
        # the board's memory (32 KB): long text and many strings; a keyframe carries it
        src = """flow longtext
param str word = "w"
event button(bool pressed)
str text = ""
initial state main:
    on button(pressed):
        int n = 300
        while n > 0:
            text = text + word
            n = n - 1
        info "{len(text)} bytes"
"""
        self.dev.deploy(src, board="sim")
        self.assertEqual(self.dev.warnings, [])
        st = self.dev.status()
        self.assertEqual(st["limits"], {"mem_bytes": 32768})
        self.dev.params(word="0123456789")
        self.dev.send("sim button 1")
        self.dev.request("hello")
        self.assertIn('"3000 bytes"', [n.words[1] for n in self.dev.notices if n.kind == "log"])
        self.assertEqual(self.dev.status()["globals"][1], "0123456789" * 300)
        frames = []
        self.dev.on_frame = frames.append
        self.dev.observe(True)                    # a keyframe first, with the 3000-byte text
        self.dev.request("hello")
        from flowscript.transport import decode_frame_line
        mon = flowscript.Monitor(flowscript.compile(src))
        for f in frames:
            mon.feed(decode_frame_line(f[4:].encode()))
        self.assertEqual(mon["text"], "0123456789" * 300)
        self.assertNotIn("frame-dropped", [n.kind for n in self.dev.notices])

    def test_json_events(self):
        # json event arguments from Python values or console text; status shows json globals
        src = """flow devjson
event got(json doc, int n)
json last
int total = 0
initial state main:
    on got(doc, n):
        last = doc
        total = total + n + len(doc["list"])
        info "got {kind(doc)}"
"""
        self.dev.deploy(src)
        self.dev.post("got", {"list": [1, "b c", None], "t": 2.5, "u": "\u00e9"}, 3)
        self.dev.request('post got {"list": [true]} 1')
        with self.assertRaises(DeviceError) as cm:
            self.dev.request("post got {\"list\": [} 1")
        self.assertEqual(cm.exception.code, "full")
        self.dev.request("hello")
        self.assertEqual([n.words[1] for n in self.dev.notices if n.kind == "log"], ['"got object"'] * 2)
        self.assertIn(13, [int(n.words[0]) for n in self.dev.notices if n.kind == "fault"])
        st = self.dev.status()
        self.assertEqual(st["globals"], [{"list": [True]}, 8])
        self.dev.post("got", {"list": [1, "b c", None], "t": 2.5, "u": "\u00e9"}, 0)
        self.assertEqual(self.dev.status()["globals"][0], {"list": [1, "b c", None], "t": 2.5, "u": "\u00e9"})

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


EXAMPLES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "examples", "ble")


class SimBle(_SimBoard):
    """Bluetooth LE (c/fsble.c) on the sim board: the radio prints BLE lines, sim ble-... plays the peer."""

    def run_lines(self, *lines):
        self.console.clear()
        for line in lines:
            self.dev.send(line)
        self.dev.request("hello")
        return [c for c in self.console if c.startswith(("BLE", "LED"))]

    def example(self, name):
        with open(os.path.join(EXAMPLES, name)) as f:
            return f.read()

    def test_all_examples_fit_the_board(self):
        for name in sorted(os.listdir(EXAMPLES)):
            self.assertEqual(flowscript.boards.profile("xiao-esp32c6").check(flowscript.compile(self.example(name))), [])

    def test_light_switch_peripheral(self):
        self.console.clear()
        self.dev.deploy(self.example("light_switch.fs"), board="sim")
        self.assertIn('BLE advertise "FlowScript light" connectable 200ms', self.console)
        self.assertIn("BLE gatt 2e5d0001-5d9f-4eb4-9c61-ad7d50e4cf60[ 1:2e5d0002-5d9f-4eb4-9c61-ad7d50e4cf60:rwn:bool ]",
                      self.console)
        self.assertEqual(self.run_lines("sim ble-connect 1 aa:bb:cc:dd:ee:ff", "sim ble-write 1 01", "sim ble-read 1"),
                         ["LED 0 0 40", "BLE value 1 01"])
        self.assertEqual(self.dev.status()["state"], "lit")
        # the button switches it off: a subscribed phone is told
        self.assertEqual(self.run_lines("sim button 1", "sim button 0"), ["LED 0 0 0", "BLE notify 1 00"])
        # a bool is one byte
        self.assertEqual(self.run_lines("sim ble-write 1 0100"), ["BLE write refused"])
        # a new program starts with no services
        self.assertEqual(self.run_lines("#FC reset"), ["BLE gatt", "BLE quiet", "BLE gatt 2e5d0001-5d9f-4eb4-9c61-ad7d50e4cf60"
                         "[ 1:2e5d0002-5d9f-4eb4-9c61-ad7d50e4cf60:rwn:bool ]", 'BLE advertise "FlowScript light" connectable 200ms',
                         "LED 0 0 0"])

    def test_battery_meter(self):
        self.dev.deploy(self.example("battery_meter.fs"), board="sim")
        self.assertIn("BLE gatt 180f[ 1:2a19:rn:u8 ]", self.console)
        # 1900 mV through a divider of 2: 3800 mV is 55 % (0x37) between 3300 and 4200
        self.assertEqual(self.run_lines("sim adc 0 1900", "sim tick 10000", "sim ble-read 1"),
                         ["BLE notify 1 37", "BLE value 1 37"])
        self.assertEqual(self.run_lines("sim ble-connect 0 11:22:33:44:55:66"), ["LED 0 40 0"])
        self.assertEqual(self.run_lines("sim ble-disconnect 0 19"), ["LED 0 0 0"])
        self.assertEqual(self.dev.status()["state"], "waiting")

    def test_battery_monitor_central(self):
        self.console.clear()
        self.dev.deploy(self.example("battery_monitor.fs"), board="sim")
        self.assertIn('BLE scan 5000 "FlowScript battery"', self.console)
        self.assertEqual(self.run_lines("sim ble-found 11:22:33:44:55:66 -60 FlowScript battery", "sim ble-scan-done 1",
                                        "sim ble-connect 0 11:22:33:44:55:66"),
                         ["BLE connect 11:22:33:44:55:66", "BLE read 0 2a19", "BLE subscribe 0 2a19 1"])
        self.assertEqual(self.run_lines("sim ble-value 0 2a19 0f", "sim ble-value 0 2a19 50"), ["LED 40 0 0", "LED 0 0 0"])

    def test_beacon_and_custom_formats(self):
        self.dev.deploy(self.example("beacon.fs"), board="sim")
        self.assertEqual(self.run_lines("sim adc 0 1234", "sim tick 5000"),
                         ['BLE advertise "FlowScript beacon" beacon 1000ms data ffff:1234/2'])
        src = """extern ble_service(str uuid)
extern ble_characteristic(str uuid, str props, str format) -> int
extern ble_set(int ch, int value)
extern ble_set_text(int ch, str text)
extern ble_get(int ch) -> int
extern ble_get_text(int ch) -> str
extern ble_advertise(bool connectable, int interval_ms)
event ble_written(int ch, int value, str text)
int t = 0
int n = 0
state a:
    on boot:
        ble_service("0x181A")
        t = ble_characteristic("2A6E", "read notify", "i16")
        n = ble_characteristic("12345678-1234-5678-1234-56789abcdef0", "read write", "str")
        ble_set(t, -40000)
        ble_set_text(n, "hello")
        ble_advertise(true, 100)
    on ble_written(ch, value, text):
        info "{ch} {value} {text} {ble_get(t)} {ble_get_text(n)}"
"""
        self.console.clear()
        self.dev.deploy(src, board="sim")
        self.assertIn("BLE gatt 181a[ 1:2a6e:rn:i16 2:12345678-1234-5678-1234-56789abcdef0:rw:str ]", self.console)
        self.assertEqual(self.run_lines("sim ble-read 1", "sim ble-read 2"), ["BLE value 1 0080", "BLE value 2 68656c6c6f"])
        self.run_lines("sim ble-write 2 6869", "sim ble-write 1 0000")
        logs = [n.words[1] for n in self.dev.notices if n.kind == "log"]
        self.assertEqual(logs[-1], '"2 2 hi -32768 hi"')
        self.assertIn("BLE write refused", self.console)          # not writable


class SimWifi(_SimBoard):
    """Wi-Fi (c/fswifi.c) on the sim board: the list is kept, sim wifi-... plays the radio."""

    def setUp(self):
        super().setUp()
        with open(os.path.join(EXAMPLES, "..", "wifi", "wifi_setup.fs")) as f:
            self.src = f.read()
        self.console.clear()
        self.dev.deploy(self.src, board="sim")
        # the characteristics: 1 ssid, 2 password, 3 remove, 4 index, 5 entry, 6 count, 7 status, 8 result

    def lines(self, *lines):
        self.console.clear()
        for line in lines:
            self.dev.send(line)
        self.dev.request("hello")
        return [c for c in self.console if c.startswith(("BLE", "LED", "WIFI"))]

    def text(self, ch):
        line = self.lines("sim ble-read %d" % ch)[-1]
        return bytes.fromhex(line.split()[3] if len(line.split()) > 3 else "").decode()

    def write_text(self, ch, text):
        return self.lines("sim ble-write %d %s" % (ch, text.encode().hex()))

    def test_example_fits_the_board(self):
        self.assertEqual(flowscript.boards.profile("xiao-esp32c6").check(flowscript.compile(self.src)), [])

    def test_add_list_remove_over_ble(self):
        self.assertEqual(self.text(7), "not connected")
        self.write_text(2, "secret123")
        self.assertEqual(self.text(8), "write the ssid first")
        self.write_text(1, "Home")
        self.assertEqual(self.write_text(2, "secret123")[0], "WIFI on 1")
        self.assertEqual(self.text(8), "added Home")
        self.write_text(1, "Cabin")
        self.write_text(2, "")                                  # an open network
        self.write_text(1, "Office")
        self.write_text(2, "short")
        self.assertEqual(self.text(8), "refused: a password is 8..63 characters")
        self.assertEqual(self.lines("sim ble-read 6"), ["BLE value 6 02"])
        self.lines("sim ble-write 4 01")
        self.assertEqual(self.text(5), "Cabin")
        # the radio connects; the phone sees it
        self.assertEqual(self.lines("sim wifi-up Home 192.168.1.20 -55"), ["LED 0 40 0", "BLE notify 7 " +
                         "connected Home 192.168.1.20".encode().hex()])
        # forgetting the network it is on: it leaves
        self.assertEqual(self.write_text(3, "Home"), ["WIFI on 1", "BLE notify 8 " + "removed Home".encode().hex(),
                         "BLE notify 6 01", "LED 0 0 0", "BLE notify 7 " + "not connected".encode().hex()])
        self.assertEqual(self.text(8), "removed Home")
        self.write_text(3, "Nowhere")
        self.assertEqual(self.text(8), "no network Nowhere")
        self.lines("sim ble-write 4 00")
        self.assertEqual(self.text(5), "Cabin")

    def test_ten_at_most_and_kept_across_reboots(self):
        for i in range(10):
            self.write_text(1, "net%d" % i)
            self.write_text(2, "password%d" % i)
        self.write_text(1, "net10")
        self.write_text(2, "password10")
        self.assertEqual(self.text(8), "list full: remove one first")
        self.write_text(1, "net3")
        self.write_text(2, "new password")                     # a known one: a new password
        self.assertEqual(self.text(8), "added net3")
        self.reboot()
        self.dev.request("hello")
        self.assertEqual(self.lines("sim ble-read 6"), ["BLE value 6 0a"])
        self.lines("sim ble-write 4 09")
        self.assertEqual(self.text(5), "net9")
        with open(os.path.join(self.dir, "kv_wifi"), "rb") as f:
            self.assertIn(b"new password", f.read())


HTTP_SRC = """flow httptest
extern http_request(str method, str url, json headers, json body) -> int
event http_done(int id, int status, json body)
event ask(str method, str url, json headers, json body)
event many(int n)
json got = []
int last = 0
initial state main:
    on ask(method, url, headers, body):
        last = http_request(method, url, headers, body)
        info "asked {last}"
    on many(n):
        int i = 0
        while i < n:
            int id = http_request("GET", "http://x/" + str(i), null, null)
            info "id {id}"
            i = i + 1
    on http_done(id, status, body):
        append(got, [id, status, body])
"""


class SimHttp(_SimBoard):
    """HTTP (c/fshttp.c) on the sim board: it prints the requests, sim http-... answers."""

    def setUp(self):
        super().setUp()
        self.dev.deploy(HTTP_SRC)          # (its own test events: not checked against the board)

    def lines(self, *lines):
        self.console.clear()
        for line in lines:
            if line.startswith("#FC "):
                self.dev.request(line[4:])
            else:
                self.dev.send(line)
        self.dev.request("hello")
        return [c for c in self.console if c.startswith("HTTP")]

    def got(self):
        return self.dev.status()["globals"][0]

    def test_example_fits_and_runs(self):
        with open(os.path.join(EXAMPLES, "..", "http", "weather.fs")) as f:
            src = f.read()
        self.assertEqual(flowscript.boards.profile("xiao-esp32c6").check(flowscript.compile(src)), [])
        self.dev.deploy(src, board="sim")
        out = self.lines("sim wifi-up Home 192.168.1.20 -50")
        self.assertEqual(out, ["HTTP 1 GET https://api.open-meteo.com/v1/forecast?latitude=55.68&longitude=12.57"
                               "&current=temperature_2m"])
        self.console.clear()
        self.lines('sim http-reply 1 200 application/json;charset=utf-8 {"current": {"temperature_2m": 3.5}}')
        self.assertIn("LED 0 0 40", self.console)

    def test_requests_answers_and_secrets(self):
        self.dev.set_secret("API_KEY", "s3cr3t-value")
        self.dev.set_secret("Other_2", "x")
        self.assertEqual(self.dev.secrets(), ["API_KEY", "Other_2"])
        self.lines("sim wifi-up Home 192.168.1.20 -50")
        out = self.lines('#FC post ask "POST" "https://api.example.com/v1?key=${API_KEY}" '
                         '{"Authorization":"Bearer ${API_KEY}","X-Count":3} {"a":[1,2.5],"b":"c"}')
        self.assertEqual(out, ["HTTP 1 POST https://api.example.com/v1?key=s3cr3t-value",
                               "HTTP-HEADER Authorization: Bearer s3cr3t-value",
                               "HTTP-HEADER X-Count: 3",
                               'HTTP-BODY {"a":[1,2.5],"b":"c"} (application/json)'])
        # one at a time: the second waits for the first's answer
        self.assertEqual(self.lines('#FC post ask "PUT" "http://lan.local/t" null "plain text"'), [])
        out = self.lines('sim http-reply 1 201 application/json {"ok": true, "n": [1, null]}')
        self.assertEqual(out, ["HTTP 2 PUT http://lan.local/t", "HTTP-BODY plain text (text/plain; charset=utf-8)"])
        self.lines("sim http-reply 2 200 text/plain hello there")
        self.assertEqual(self.got(), [[1, 201, {"ok": True, "n": [1, None]}], [2, 200, "hello there"]])
        # secrets: not over http, not unknown; the values never reach the program
        self.lines('#FC post ask "GET" "http://x/${API_KEY}" null null',
                   '#FC post ask "GET" "https://x/${NOPE}" null null',
                   '#FC post ask "GET" "https://x/" {"A":"${API_KEY}","B":"${Other_2}"} null')
        self.assertEqual(self.got()[2:], [[3, -1, None], [4, -1, None]])
        self.assertEqual(self.lines("sim http-reply 5 204 - "), [])
        self.assertEqual(self.got()[4], [5, 204, None])
        self.assertNotIn("s3cr3t", str(self.dev.status()))
        self.dev.clear_secret("API_KEY")
        self.assertEqual(self.dev.secrets(), ["Other_2"])

    def test_bad_requests(self):
        self.lines("sim wifi-up Home 192.168.1.20 -50")
        for ask in ['"FETCH" "http://x/" null null', '"GET" "ftp://x/" null null', '"GET" "http://x y/" null null',
                    '"GET" "http://x/" [1] null', '"GET" "http://x/" {"A":[1]} null',
                    '"GET" "http://x/" {"A B":"c"} null', '"GET" "http://x/" {"A":"line\\nbreak"} null']:
            self.assertEqual(self.lines("#FC post ask " + ask), [], ask)
        self.assertEqual([g[1] for g in self.got()], [-1] * 7)

    def test_offline_queue_full_and_failures(self):
        self.lines("#FC post many 6")
        logs = [n.words[1] for n in self.dev.notices if n.kind == "log"]
        self.assertEqual(logs[-6:], ['"id 1"', '"id 2"', '"id 3"', '"id 4"', '"id 0"', '"id 0"'])
        self.dev.request("hello")
        self.assertEqual(self.got(), [[i, -2, None] for i in range(1, 5)])     # no Wi-Fi
        self.lines("sim wifi-up Home 192.168.1.20 -50")
        self.assertEqual(self.lines("#FC post many 1"), ["HTTP 5 GET http://x/0"])
        self.lines("sim http-fail 5 -4", "sim http-fail 5 -3")              # (only the first counts)
        self.assertEqual(self.got()[4:], [[5, -4, None]])

    def test_a_body_that_does_not_fit(self):
        self.lines("sim wifi-up Home 192.168.1.20 -50", '#FC post ask "GET" "http://x/" null null')
        big = os.path.join(self.dir, "big.json")
        with open(big, "w") as f:
            f.write("[" + ",".join(["[1,2,3,4,5,6,7,8]"] * 300) + "]")    # 3.6 KB of text, 40 KB in memory
        self.lines("sim http-reply 1 200 application/json @" + big)
        self.assertEqual(self.got(), [[1, -7, None]])
        self.assertIn(11, [int(n.words[0]) for n in self.dev.notices if n.kind == "fault"])

    def test_a_new_run_gets_no_old_answers(self):
        self.lines("sim wifi-up Home 192.168.1.20 -50", '#FC post ask "GET" "http://x/a" null null')
        self.dev.request("reset")
        self.assertEqual(self.lines('#FC post ask "GET" "http://x/b" null null'), [])
        out = self.lines("sim http-reply 1 200 text/plain old")             # the first run's
        self.assertEqual(out, ["HTTP 1 GET http://x/b"])
        self.lines("sim http-reply 1 200 text/plain new")
        self.assertEqual(self.got(), [[1, 200, "new"]])

    def test_secrets_on_the_console_only(self):
        with self.assertRaises(DeviceError):
            self.dev.set_secret("A", "has space")
        with self.assertRaises(DeviceError):
            self.dev.request("secret set bad-name x")
        for i in range(8):
            self.dev.set_secret("S%d" % i, "v%d" % i)
        with self.assertRaises(DeviceError) as cm:
            self.dev.set_secret("S8", "v")
        self.assertEqual(cm.exception.code, "full")
        self.dev.set_secret("S3", "new")                                     # replacing one is fine
        self.reboot()
        self.dev.request("hello")
        self.assertEqual(sorted(self.dev.secrets()), ["S%d" % i for i in range(8)])


class SimNet(_SimBoard):
    """Requests over the network (fsdev_remote_line; the sim's --listen): the token first."""

    def boot(self, image=None):
        import socket
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        dev = Device.sim(self.dir, image=image, listen=self.port, on_console=self.console.append)
        dev.wait_ready()
        return dev

    def setUp(self):
        import flowscript.device as D
        super().setUp()
        self.saved_tokens = D.TOKENS
        D.TOKENS = os.path.join(self.dir, "tokens.json")
        self.addCleanup(setattr, D, "TOKENS", self.saved_tokens)
        self.addCleanup(os.environ.pop, "FLOWSCRIPT_TOKEN", None)
        os.environ.pop("FLOWSCRIPT_TOKEN", None)

    def net(self, token=None):
        return Device.connect("127.0.0.1:%d" % self.port, token=token)

    def test_no_token_no_network(self):
        self.assertEqual(self.dev.request("token"), ["ok", "none"])
        with self.assertRaises(DeviceError) as cm:
            self.net("x" * 20)
        self.assertEqual(cm.exception.code, "auth")

    def test_token_then_deploy_over_the_network(self):
        self.assertEqual(self.dev.request("name"), ["ok", "flowscript-sim"])
        self.assertEqual(self.dev.request("name kitchen"), ["ok", "kitchen"])
        name, token = self.dev.set_token()
        self.assertEqual(name, "kitchen")
        self.assertEqual(self.dev.request("token"), ["ok", "set"])
        with open(os.path.join(self.dir, "tokens.json")) as f:
            self.assertIn(token, f.read())
        self.assertEqual(oct(os.stat(os.path.join(self.dir, "tokens.json")).st_mode & 0o777), "0o600")
        # a wrong token: refused, and the connection ends
        with self.assertRaises(DeviceError) as cm:
            self.net("A" * len(token))
        self.assertEqual(cm.exception.code, "auth")
        # the kept one (looked up by the address here, as "kitchen.local" would be)
        import flowscript.device as D
        D.save_token("127.0.0.1", token)
        with self.net() as net:
            self.assertEqual(net.hello()["name"], "kitchen")
            h = net.deploy(BLINK, board="sim")
            self.assertEqual(net.status()["image"], h)
            net.params(period=100)
            self.assertEqual(self.dev.status()["params"]["period"], 100)    # the console sees it too
            # the name and the token change only on the console
            for req in ("token clear", "token set " + "B" * 20, "name hall"):
                with self.assertRaises(DeviceError) as cm:
                    net.request(req)
                self.assertEqual(cm.exception.code, "denied")
            # a second client must wait
            with self.assertRaises(DeviceError) as cm:
                self.net(token)
            self.assertEqual(cm.exception.code, "busy")
            # the program's own output (logs) reaches both; an answer only who asked
            self.dev.send("sim button 1")
            self.dev.request("hello")
            net.request("hello")
            self.assertIn('"pressed 1 times"', [n.words[1] for n in net.notices if n.kind == "log"])
        # the token survives a reboot; cleared, the network takes nobody
        self.reboot()
        with self.net(token) as net:
            self.assertEqual(net.request("token"), ["ok", "set"])
        self.dev.request("token clear")
        with self.assertRaises(DeviceError):
            self.net(token)

    def test_cli_over_the_network(self):
        name, token = self.dev.set_token("T" * 24)
        env = dict(os.environ, FLOWSCRIPT_TOKEN=token)
        r = subprocess.run([sys.executable, "-m", "flowscript", "device", "--net", "127.0.0.1:%d" % self.port,
                            "hello"], capture_output=True, text=True, env=env, cwd=os.path.join(C, ".."))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("'name': 'flowscript-sim'", r.stdout)
        r = subprocess.run([sys.executable, "-m", "flowscript", "device", "--net", "127.0.0.1:%d" % self.port,
                            "--token", "wrong-token-wrong-token", "hello"], capture_output=True, text=True,
                           cwd=os.path.join(C, ".."))
        self.assertEqual(r.returncode, 1)
        self.assertIn("auth", r.stderr)


if __name__ == "__main__":
    unittest.main()
