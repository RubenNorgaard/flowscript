"""The host side of the device runtime (fsdev, esp/ and c/fsdev.c): deploy a program to a device
over its console, configure it and watch it.

    dev = flowscript.device.Device.open("/dev/ttyACM0")        # or Device.sim(dir) for c/fsdev-sim
    dev = flowscript.device.Device.connect("kitchen.local")    # over Wi-Fi (the token: see below)
    dev.deploy(source, board="esp32c6-devkitc-1")             # checked against the board first
    dev.params(blink_ms=250)
    dev.status()["state"]
    dev.observe(True)            # '#FS:' observation lines on the console: flowscript view reads them

Requests are "#FC ..." lines; the device answers "#FR ..." and pushes "#FN ..." (logs, faults);
the rest of the console (boot messages, the firmware's logs) passes by untouched (``on_console``).
Only the standard library: the serial port is opened raw with termios.

Over the network the device takes the same requests on TCP port 4747 once it is on Wi-Fi
and has a token (set on the console: ``flowscript device --port P token set``).  A client
gives the token first; the token and the device's name can only be changed on the console.
The host keeps the tokens it set in ~/.flowscript/tokens.json, under the device's name.
"""

import json
import os
import select
import socket
import subprocess
import time
import zlib
from collections import namedtuple

from .lexer import FlowError
from .daemon import fmt_value, parse_value
from .runner import split_words

__all__ = ["Device", "DeviceError", "Notice", "NET_PORT", "save_token", "find_token"]

NET_PORT = 4747
TOKENS = os.path.join(os.path.expanduser("~"), ".flowscript", "tokens.json")


def _tokens():
    try:
        with open(TOKENS) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def save_token(name, token):
    """Keep a device's token (None: forget it) in ~/.flowscript/tokens.json, readable only by you."""
    tokens = _tokens()
    if token is None:
        tokens.pop(name, None)
    else:
        tokens[name] = token
    os.makedirs(os.path.dirname(TOKENS), mode=0o700, exist_ok=True)
    fd = os.open(TOKENS + ".tmp", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        json.dump(tokens, f, indent=1, sort_keys=True)
    os.replace(TOKENS + ".tmp", TOKENS)


def find_token(host):
    """The token kept for a host: by its name ("kitchen", "kitchen.local") or as given."""
    if os.environ.get("FLOWSCRIPT_TOKEN"):
        return os.environ["FLOWSCRIPT_TOKEN"]
    tokens = _tokens()
    name = host[:-6] if host.endswith(".local") else host
    return tokens.get(name) or tokens.get(host)


def open_socket(host, port, timeout=10.0):
    """A TCP connection, IPv4 first: a board answers mDNS for IPv4 only, and asking for any
    family waits seconds for the IPv6 answer that never comes."""
    try:
        infos = socket.getaddrinfo(host, port, socket.AF_INET, socket.SOCK_STREAM)
    except socket.gaierror:
        infos = socket.getaddrinfo(host, port, 0, socket.SOCK_STREAM)
    err = None
    for fam, kind, proto, _name, addr in infos:
        sock = socket.socket(fam, kind, proto)
        sock.settimeout(timeout)
        try:
            sock.connect(addr)
        except OSError as e:
            sock.close()
            err = e
            continue
        sock.settimeout(None)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return sock
    raise err or OSError("cannot reach %s" % host)


def split_net(address):
    """"host", "host:port" or "tcp://host[:port]" -> (host, port)."""
    if address.startswith("tcp://"):
        address = address[6:]
    host, _, port = address.rpartition(":") if address.count(":") == 1 else (address, "", "")
    return (host, int(port)) if port else (address, NET_PORT)

Notice = namedtuple("Notice", "kind words")


def _status_value(text):
    """A value in a status answer; None if the device had to cut it: no whole value ends in
    "..." (a quoted string ends in a quote)."""
    return None if text.endswith("...") else parse_value(text)


class DeviceError(Exception):
    """The device refused a request: code (arg, image, unbound, hash, flash, range, rule, ...)."""

    def __init__(self, code, message):
        super().__init__("%s: %s" % (code, message))
        self.code, self.message = code, message


class Device:
    """A device on a console: ``Device.open(serial_port)``, ``Device.sim(dir)`` or
    ``Device(read_fd, write_fd)``."""

    def __init__(self, rfd, wfd, *, timeout=15.0, on_console=None, on_notice=None, on_frame=None, proc=None):
        self.rfd, self.wfd, self.timeout, self.proc = rfd, wfd, timeout, proc
        self.on_console, self.on_notice, self.on_frame = on_console, on_notice, on_frame
        self.notices = []
        self._buf = b""
        self.data = []
        self.sock = None

    @classmethod
    def open(cls, port, baud=115200, **kw):
        """A serial port (USB-CDC or a UART bridge), raw, 8N1."""
        import termios
        import tty
        fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(fd)
        attrs = termios.tcgetattr(fd)
        speed = getattr(termios, "B%d" % baud, None)
        if speed is not None:
            attrs[4] = attrs[5] = speed
        attrs[2] |= termios.CLOCAL | termios.CREAD
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        return cls(fd, fd, **kw)

    @classmethod
    def connect(cls, address, token=None, port=None, timeout=10.0, **kw):
        """A device on the network ("kitchen.local", "192.168.1.20:4747"); the token is the
        one given, $FLOWSCRIPT_TOKEN, or the one kept for its name."""
        host, p = split_net(address)
        token = token or find_token(host)
        if not token:
            raise DeviceError("auth", "no token for %s: give --token, or set one on the console "
                                      "(flowscript device --port SERIAL token set)" % host)
        sock = open_socket(host, port or p, timeout)
        dev = cls(sock.fileno(), sock.fileno(), **kw)
        dev.sock = sock
        try:
            dev.request("auth " + token)
        except (DeviceError, ConnectionError, TimeoutError):
            sock.close()
            raise
        return dev

    @classmethod
    def sim(cls, directory, image=None, executable=None, listen=None, **kw):
        """Start the desktop simulator (c/fsdev-sim) on a state directory (listen: also take
        network clients on this port of 127.0.0.1)."""
        exe = executable or os.path.join(os.path.dirname(__file__), "..", "c", "fsdev-sim")
        cmd = [exe, directory] + (["--image", image] if image else []) + (["--listen", str(listen)] if listen else [])
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
        proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
        return cls(proc.stdout.fileno(), proc.stdin.fileno(), proc=proc, **kw)

    def close(self):
        if self.proc:
            try:
                self.send("sim quit")
            except OSError:
                pass
            self.proc.stdin.close()
            self.proc.wait(10)
            self.proc.stdout.close()
        elif self.sock:
            self.sock.close()
        else:
            os.close(self.rfd)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    # -- the console ---------------------------------------------------------------------------
    def send(self, line):
        os.write(self.wfd, line.encode("utf-8") + b"\n")

    def _line(self, deadline):
        while b"\n" not in self._buf:
            left = deadline - time.monotonic()
            r, _, _ = select.select([self.rfd], [], [], max(left, 0))
            if not r and left <= 0:
                raise TimeoutError("no answer from the device")
            if r:
                try:
                    chunk = os.read(self.rfd, 4096)
                except OSError as e:            # a USB console vanishes on reset and deep sleep
                    raise ConnectionError("the device's console went away (%s)" % e.strerror) from None
                if not chunk:
                    raise ConnectionError("the device's console closed")
                self._buf += chunk
        line, _, self._buf = self._buf.partition(b"\n")
        return line.rstrip(b"\r").decode("utf-8", "replace")

    def _other(self, line):
        """A console line that is not an answer: a notice, a frame or the firmware's own text."""
        i = line.find("#FN ")
        if i >= 0:
            words = split_words(line[i + 4:])
            if words:
                n = Notice(words[0], words[1:])
                self.notices.append(n)
                if self.on_notice:
                    self.on_notice(n)
            return
        if "#FS:" in line:
            if self.on_frame:
                self.on_frame(line[line.find("#FS:"):])
            return
        if self.on_console:
            self.on_console(line)

    def request(self, line, timeout=None):
        """One request; the words of its "ok" (data lines in ``self.data``)."""
        self.send("#FC " + line)
        self.data = []
        deadline = time.monotonic() + (timeout or self.timeout)
        while True:
            ln = self._line(deadline)
            i = ln.find("#FR ")
            if i < 0:
                self._other(ln)
                continue
            reply = ln[i + 4:]
            if reply.startswith("= "):
                self.data.append(reply[2:])
            elif reply == "ok" or reply.startswith("ok "):
                return reply.split()
            elif reply.startswith("err "):
                code, _, msg = reply[4:].partition(" ")
                raise DeviceError(code, msg)

    def pump(self, timeout=0.0):
        """Handle the console lines that arrive within timeout seconds (0: those already there)."""
        n = 0
        deadline = time.monotonic() + timeout
        while True:
            try:
                ln = self._line(deadline)
            except TimeoutError:
                return n
            self._other(ln)
            n += 1

    # -- requests -------------------------------------------------------------------------------
    def wait_ready(self, timeout=10.0):
        """Wait until the device answers: after a reset or a wake from deep sleep its console
        comes back before the runtime listens, and a request sent then is lost.  Asks hello
        every half second (late extra answers are read and dropped); returns hello()."""
        deadline = time.monotonic() + timeout
        while True:
            self.send("#FC hello")
            try:
                while True:
                    ln = self._line(min(deadline, time.monotonic() + 0.5))
                    if "#FR ok fsdev " in ln:
                        break
                    if "#FR " not in ln:
                        self._other(ln)
            except TimeoutError:
                if time.monotonic() >= deadline:
                    raise TimeoutError("the device didn't answer within %gs" % timeout) from None
                continue
            self.pump(0.6)                  # answers to the earlier hellos
            return self.hello()

    def hello(self):
        """{"protocol", "board", "loaded", "name"}"""
        ok = self.request("hello")
        return {"protocol": int(ok[2]), "board": ok[3], "loaded": ok[4] == "loaded",
                "name": ok[5] if len(ok) > 5 else None}

    def set_token(self, token=None):
        """Give the device a token for the network (on the console; a new random one if None),
        and keep it for the device's name.  Returns (name, token)."""
        import secrets
        token = token or secrets.token_urlsafe(24)
        self.request("token set " + token)
        name = self.request("name")[1]
        save_token(name, token)
        return name, token

    def secrets(self):
        """The names of the device's secrets (never their values)."""
        self.request("secret")
        return [d.split(" ", 1)[1] for d in self.data if d.startswith("secret ")]

    def set_secret(self, name, value):
        """Keep a secret on the device (on the console): "${NAME}" in an http_request URL or
        header becomes it on the device; scripts never see it.  NAME: 1..15 of A-Z, a-z, 0-9,
        '_'; the value 1..512 printable characters without spaces."""
        if not value or any(c <= " " or c > "~" for c in value) or value[0] in "\"{[":
            raise DeviceError("arg", "a secret is 1..512 printable characters without spaces "
                                     "(and doesn't start with a quote or a bracket)")
        self.request("secret set %s %s" % (name, value))

    def clear_secret(self, name):
        self.request("secret clear " + name)

    def status(self):
        """{"run", "board", "image", "program", "slot", "state", "params", "globals", "faults", "stats",
        "limits"}  (limits: the VM's, e.g. {"mem_bytes": 32768}; empty from older firmware).
        A value the device had to cut (no heap for it: it ends in "...") is None."""
        self.request("status")
        st = {"params": {}, "globals": [], "faults": [], "stats": {}, "state": None, "image": None,
              "limits": {}}
        for d in self.data:
            key, _, rest = d.partition(" ")
            if key in ("run", "board"):
                st[key] = rest
            elif key == "image":
                st["image"], st["program"], st["slot"] = rest.split(" ")
            elif key == "state":
                st["state"] = None if rest == "-" else rest
            elif key == "param":
                k, _, v = rest.partition(" ")
                st["params"][k] = _status_value(v)
            elif key == "global":
                st["globals"].append(_status_value(rest.partition(" ")[2]))
            elif key == "limit":
                from .hostprofile import LIMIT_ALIASES
                k, _, v = rest.partition(" ")
                st["limits"][LIMIT_ALIASES.get(k, k)] = int(v)     # (older firmware: str_bytes)
            elif key == "fault":
                c, pc, s = rest.split(" ")
                st["faults"].append((int(c), int(pc), s))
            elif key == "stat":
                k, _, v = rest.partition(" ")
                st["stats"][k] = int(v)
        return st

    def deploy(self, program, *, board=None, host=None, progress=None):
        """Send a program (source, a compiled ``Program`` or image bytes) to the device.  It is
        written to the slot that isn't running and replaces the running program only if it
        loads and the board binds every extern (DeviceError otherwise: the old one keeps
        running).  ``board`` / ``host``: check it against that profile first (FlowError), and
        compare the device's limits with the profile's: a difference (older firmware) is added
        to ``self.warnings``.  Returns the image hash."""
        from .api import compile as _compile
        if board is not None and host is None:
            from .boards import profile
            host = profile(board)
        if isinstance(program, str):
            program = _compile(program)
        image = bytes(program) if isinstance(program, (bytes, bytearray)) else program.to_bytes()
        if host is not None:
            from .bytecode import Program
            checked = program if not isinstance(program, (bytes, bytearray)) else Program.from_bytes(image)
            problems = host.check(checked)
            if problems:
                raise FlowError("the program doesn't fit %s:\n  %s" % (
                    host.name or "the board", "\n  ".join(str(p) for p in problems)))
            self.warnings = []
            have = self.status()["limits"]
            for k, want in sorted(host.limits.items()):
                if have.get(k) != want:
                    self.warnings.append("the device's %s is %s, the profile's %d: tests on the desktop "
                                         "(flowscript run --board) may not match it; update its firmware"
                                         % (k, have.get(k, "unknown (older firmware)"), want))
        ok = self.request("deploy-begin %d" % len(image), timeout=60)
        chunk = int(ok[2]) if len(ok) > 2 else 512
        for off in range(0, len(image), chunk):
            self.request("deploy-data %d %s" % (off, image[off:off + chunk].hex()))
            if progress:
                progress(min(off + chunk, len(image)), len(image))
        return self.request("deploy-end %08x" % zlib.crc32(image))[1]

    def params(self, **values):
        self.request("params " + " ".join("%s %s" % (k, fmt_value(v)) for k, v in values.items()))

    def start(self):
        return self.request("start")[1]

    def stop(self):
        self.request("stop")

    def reset(self):
        return self.request("reset")[1]

    def post(self, event, *args):
        self.request(" ".join(["post", event] + [fmt_value(a) for a in args]))

    def observe(self, on=True):
        """Observation frames ('#FS:' lines, SPEC 10.5) on the console, for flowscript view
        (or ``on_frame``); a keyframe comes first."""
        self.request("observe " + ("on" if on else "off"))


DEVICE_HELP = """flowscript device (--port SERIAL | --net HOST[:PORT] [--token T] | --sim DIR) COMMAND ...

  hello                                 protocol, board, whether a program is loaded
  status                                state, parameters, variables, faults
  deploy FILE.fs|FILE.fsb [--board B | --host HOST.fsh]
                                        check, send to the slot not running, switch if it loads
  params NAME VALUE ...                 one atomic parameter change (kept across reboots)
  start | stop | reset
  post EVENT [ARG ...]
  observe on|off                        '#FS:' frames on the console (flowscript view PORT)
  console                               print the console until Ctrl-C
  name [NEW]                            the device's name on the network (NEW: console only)
  token [set [TOKEN] | clear]           the network token (console only): set makes a random one
                                        and keeps it in ~/.flowscript/tokens.json for the name
  secret [set NAME | clear NAME]        the secrets "${NAME}" stands for in http_request (console
                                        only): set asks for the value; list shows only the names
  boards                                the supported boards

--net reaches a device over Wi-Fi: its name ("kitchen.local") or address, port 4747.  The
token is --token, $FLOWSCRIPT_TOKEN, or the one kept when it was set.
"""


def device_main(argv):
    import sys
    from .boards import BOARDS
    port = sim = net = token = None
    while argv and argv[0] in ("--port", "--sim", "--net", "--token"):
        if len(argv) < 2:
            break
        if argv[0] == "--port":
            port = argv[1]
        elif argv[0] == "--net":
            net = argv[1]
        elif argv[0] == "--token":
            token = argv[1]
        else:
            sim = argv[1]
        argv = argv[2:]
    if not argv or argv[0] in ("-h", "--help", "help"):
        sys.stdout.write(DEVICE_HELP)
        return 0 if argv else 2
    if argv[0] == "boards":
        for b in sorted(BOARDS):
            print("%-22s %s" % (b, BOARDS[b]))
        return 0
    if not port and not sim and not net:
        print("flowscript device: give --port SERIAL, --net HOST or --sim DIR", file=sys.stderr)
        return 2
    cmd, rest = argv[0], argv[1:]
    try:
        dev = Device.open(port) if port else Device.connect(net, token) if net else Device.sim(sim)
    except (DeviceError, OSError) as e:
        print("flowscript device: %s" % e, file=sys.stderr)
        return 1
    dev.on_console = lambda line: print(line, file=sys.stderr)
    dev.on_notice = lambda n: print("%s %s" % (n.kind, " ".join(n.words)), file=sys.stderr)
    try:
        if cmd != "console":
            dev.wait_ready()
        if cmd == "deploy":
            import argparse
            ap = argparse.ArgumentParser(prog="flowscript device deploy")
            ap.add_argument("file")
            ap.add_argument("--board")
            ap.add_argument("--host")
            a = ap.parse_args(rest)
            from .hostprofile import HostProfile
            host = HostProfile.load(a.host) if a.host else None
            if a.file.endswith(".fsb"):
                with open(a.file, "rb") as f:
                    program = f.read()
            else:
                with open(a.file) as f:
                    program = f.read()
            h = dev.deploy(program, board=a.board, host=host,
                           progress=lambda done, total: print("\r%d / %d bytes" % (done, total), end="",
                                                              file=sys.stderr, flush=True))
            print("", file=sys.stderr)
            for w in getattr(dev, "warnings", []):
                print("warning: " + w, file=sys.stderr)
            print("image %s running" % h)
        elif cmd == "hello":
            print(dev.hello())
        elif cmd == "token" and rest and rest[0] == "set" and len(rest) <= 2:
            name, tok = dev.set_token(rest[1] if len(rest) > 1 else None)
            print("token set: reach it as  flowscript device --net %s.local ...  (kept in %s)" % (name, TOKENS))
        elif cmd == "token" and rest == ["clear"]:
            dev.request("token clear")
            save_token(dev.request("name")[1], None)
            print("token cleared: the device takes no network clients")
        elif cmd == "secret" and not rest:
            for name in dev.secrets():
                print(name)
        elif cmd == "secret" and len(rest) == 2 and rest[0] == "set":
            import getpass
            value = getpass.getpass("value of %s: " % rest[1]) if sys.stdin.isatty() else sys.stdin.readline().strip()
            dev.set_secret(rest[1], value)
            print("secret %s set" % rest[1])
        elif cmd == "secret" and len(rest) == 2 and rest[0] == "clear":
            dev.clear_secret(rest[1])
            print("secret %s cleared" % rest[1])
        elif cmd == "status":
            dev.request("status")
            for d in dev.data:
                print(d)
        elif cmd == "console":
            dev.on_console = lambda line: print(line, flush=True)
            dev.on_frame = lambda line: print(line, flush=True)
            while True:
                dev.pump(1.0)
        else:
            ok = dev.request(" ".join([cmd] + rest))
            for d in dev.data:
                print(d)
            if len(ok) > 1:
                print(" ".join(ok[1:]))
    except (DeviceError, FlowError, TimeoutError, ConnectionError, OSError) as e:
        print("flowscript device: %s" % e, file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 0
    finally:
        dev.close()
    return 0
