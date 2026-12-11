"""A client for fsd, the FlowScript runner daemon (FSD.md).

    client = flowscript.daemon.Client("/run/fsd/fsd.sock")
    client.deploy("btc-maker", source, host=flowscript.HostProfile.load("bitmaker.fsh"))
    client.params("btc-maker", size=2.0)
    client.start("btc-maker")
    client.status("btc-maker")["state"]

An adapter connects runners to the world: it pushes the values `@read` externs return and the
events scripts handle, and receives the calls of `@action` externs:

    adapter = flowscript.daemon.Adapter(client)        # attaches to every runner
    client.clock("btc-maker", "external")              # lock-step: time moves on run()
    adapter.set("*", "fair", 101.5)                    # every runner's fair() is 101.5
    adapter.set("btc-maker", "position", -2.0)
    adapter.post("*", "tick")
    for a in adapter.run(datetime.now(timezone.utc)):  # run to idle at that time
        print(a.runner, a.name, a.args)                # e.g. btc-maker quote (1, 101.25, 1.0, 0)

Watch a runner:  ``client.subscribe("btc-maker", "observe", on_line)`` hands each observation
line (``#FS:...``, SPEC 10.4) to on_line; ``client.monitor("btc-maker")`` returns a
``flowscript.Monitor`` that follows it (``client.pump()`` reads what has arrived).
"""

import datetime as _dt
import os
import re
import select
import socket
from collections import namedtuple

from . import values as V
from .lexer import FlowError
from .runner import split_words

__all__ = ["Client", "Adapter", "Action", "FsdError", "DEFAULT_SOCKET", "fmt_value", "parse_value"]

DEFAULT_SOCKET = os.environ.get("FSD_SOCKET", "/run/fsd/fsd.sock")
_EPOCH = _dt.datetime(1970, 1, 1, tzinfo=_dt.timezone.utc)

Action = namedtuple("Action", "runner name args")
Notice = namedtuple("Notice", "runner kind words")


class FsdError(Exception):
    """fsd refused a request: ``code`` (arg, unknown, range, rule, busy, stopped, image, pure, ...)
    and its message."""

    def __init__(self, code, message):
        super().__init__("%s: %s" % (code, message))
        self.code, self.message = code, message


def fmt_value(v):
    """A Python value as fsd writes it (the canonical text of traces)."""
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        return V.fmt_float(v)
    if isinstance(v, str):
        return V.quote(v.encode("utf-8"))
    if isinstance(v, bytes):
        return V.quote(v)
    if isinstance(v, _dt.datetime):
        if v.tzinfo is None:
            raise ValueError("FlowScript times are UTC: pass a timezone-aware datetime")
        d = v - _EPOCH
        return V.fmt_time((d.days * 86400 + d.seconds) * 1000 + d.microseconds // 1000)
    if v is None or isinstance(v, (list, tuple, dict)):     # json: compact text, one word
        import json
        return json.dumps(v, separators=(",", ":"), ensure_ascii=False, allow_nan=False)
    raise TypeError("not a FlowScript value: %r" % (v,))


_TIME = re.compile(r"^-?\d{4,}-\d\d-\d\dT")


def _json_value(text):
    """json as fs_format writes it (canonical text, bytes >= 0x80 as \\xNN) -> plain Python."""
    import json
    out, i, n = bytearray(), 0, len(text)
    while i < n:
        c = text[i]
        if c == "\\" and i + 1 < n:
            if text[i + 1] == "x":
                out.append(int(text[i + 2:i + 4], 16))
                i += 4
                continue
            out += text[i:i + 2].encode()
            i += 2
            continue
        out += c.encode("utf-8")
        i += 1
    return json.loads(out.decode("utf-8", "replace"))


def parse_value(text):
    """A value fsd wrote: int, float, bool, str (quoted), time (ISO, as datetime) or json
    (null, an array or an object, as plain Python)."""
    if text in ("true", "false"):
        return text == "true"
    if text == "null" or text[:1] in ("[", "{"):
        return _json_value(text)
    if text.startswith('"'):
        return V.unquote(text).decode("utf-8", "replace")
    if _TIME.match(text):
        return _EPOCH + _dt.timedelta(milliseconds=V.parse_time(text.encode()))
    try:
        return int(text)
    except ValueError:
        return float(text)


def _ms(t):
    if isinstance(t, _dt.datetime):
        d = t - _EPOCH
        return (d.days * 86400 + d.seconds) * 1000 + d.microseconds // 1000
    if isinstance(t, (int, float)):
        return int(t)
    raise TypeError("a time is a datetime or ms since 1970")


class Client:
    """A connection to fsd.  Requests are synchronous; lines fsd pushes meanwhile (actions,
    notices, stream lines) go to the handlers: ``on_action(Action)``, ``on_notice(Notice)``
    and the callbacks given to ``subscribe``."""

    def __init__(self, path=DEFAULT_SOCKET, *, timeout=30.0, on_action=None, on_notice=None):
        self.path = path
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(path)
        self._buf = b""
        self._subs = {}
        self.on_action = on_action
        self.on_notice = on_notice
        self.actions = []            # actions not handed to on_action
        hello = self.request("hello")
        self.protocol = int(hello[2])

    # -- the wire ---------------------------------------------------------------------------
    def close(self):
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def _line(self, block=True):
        while b"\n" not in self._buf:
            if not block:
                r, _, _ = select.select([self.sock], [], [], 0)
                if not r:
                    return None
            chunk = self.sock.recv(1 << 16)
            if not chunk:
                raise ConnectionError("fsd closed the connection")
            self._buf += chunk
        line, _, self._buf = self._buf.partition(b"\n")
        return line.decode("utf-8", "replace")

    def _push(self, line):
        runner, _, rest = line[2:].partition(" ")
        if rest.startswith("#FS:"):
            for (name, kind), fns in list(self._subs.items()):
                if name == runner and kind in ("observe", "record"):
                    for fn in fns:
                        fn(rest)
            return
        words = split_words(rest)
        if not words:
            return
        kind = words[0]
        if kind == "action":
            a = Action(runner, words[1], tuple(parse_value(w) for w in words[2:]))
            if self.on_action:
                self.on_action(a)
            else:
                self.actions.append(a)
        elif kind == "log":
            for fn in self._subs.get((runner, "log"), ()):
                fn(words[1], parse_value(words[2]))
        else:                               # notice, fault, emit
            n = Notice(runner, kind, words[1:])
            if kind in ("fault", "notice"):
                for fn in self._subs.get((runner, "log"), ()):
                    fn(kind, " ".join(words[1:]))
            if self.on_notice:
                self.on_notice(n)

    def request(self, line):
        """Send one request line; the words of its "ok" (data lines in ``self.data``)."""
        if "\n" in line:
            raise ValueError("one line per request")
        self.sock.sendall(line.encode("utf-8") + b"\n")
        self.data = []
        while True:
            reply = self._line()
            if reply.startswith("> "):
                self._push(reply)
            elif reply.startswith("= "):
                self.data.append(reply[2:])
            elif reply == "ok" or reply.startswith("ok "):
                return reply.split()
            elif reply.startswith("err "):
                code, _, msg = reply[4:].partition(" ")
                raise FsdError(code, msg)
            else:
                raise ConnectionError("unexpected line from fsd: %r" % reply)

    def pump(self, timeout=0.0):
        """Handle the pushed lines that have arrived (waiting up to timeout seconds for the
        first).  Returns how many."""
        n = 0
        if b"\n" not in self._buf:
            r, _, _ = select.select([self.sock], [], [], timeout)
            if not r:
                return 0
        while True:
            line = self._line(block=False)
            if line is None:
                return n
            if line.startswith("> "):
                self._push(line)
                n += 1

    # -- runners -----------------------------------------------------------------------------
    def deploy(self, name, program, *, host=None, kinds=None, start=False):
        """Deploy a program: FlowScript source (compiled here, and kept by fsd for viewers),
        a ``Program`` from ``flowscript.compile`` or image bytes.  ``host``: a
        ``HostProfile`` the program must fit (FlowError otherwise); it gives the externs'
        kinds.  ``kinds``: {extern: kind} on top.  Returns the image hash (hex)."""
        from .api import compile as _compile
        source = None
        if isinstance(program, str):
            source = program
            program = _compile(program)
        if isinstance(program, (bytes, bytearray)):
            image = bytes(program)
        else:
            image = program.to_bytes()
            source = source or getattr(program, "source", None)
        all_kinds = {}
        if host is not None:
            if not isinstance(image, bytes) or not isinstance(program, (bytes, bytearray)):
                problems = host.check(program)
                if problems:
                    raise FlowError("%s doesn't fit the host %s:\n  %s" % (
                        name, host.name or "", "\n  ".join(str(p) for p in problems)))
            all_kinds.update({n: e.kind for n, e in host.externs.items()})
        all_kinds.update(kinds or {})
        words = ["deploy", name, image.hex()]
        if source:
            words.append("source=" + source.encode("utf-8").hex())
        words += ["%s=%s" % kv for kv in sorted(all_kinds.items())]
        ok = self.request(" ".join(words))
        if start:
            self.start(name)
        return ok[1]

    def start(self, name):
        """Start (from its snapshot when it has one for this image): "boot" or "restored"."""
        return self.request("start " + name)[1]

    def stop(self, name):
        self.request("stop " + name)

    def reset(self, name):
        self.request("reset " + name)

    def remove(self, name):
        self.request("remove " + name)

    def snapshot(self, name):
        return int(self.request("snapshot " + name)[1])

    def clock(self, name, mode):
        """"wall" (the default: real time, timers run by fsd) or "external" (lock-step:
        time moves only on ``run``)."""
        self.request("clock %s %s" % (name, mode))

    def params(self, name, **values):
        """One atomic parameter change; FsdError (range, rule, ...) if it is refused."""
        self.request("params %s %s" % (name, " ".join("%s %s" % (k, fmt_value(v)) for k, v in values.items())))

    def post(self, name, event, *args):
        """Queue an event for a runner ("*": every running runner that declares it); a
        free-running runner then runs to idle.  Returns how many took it."""
        return int(self.request(" ".join(["post", name, event] + [fmt_value(a) for a in args]))[1])

    def set(self, name, extern, *args, value):
        """The value a ``@read`` extern returns: for runner ``name`` ("*": all), for these
        arguments (none given: any; "*" as an argument: any)."""
        words = ["set", name, extern] + [a if a == "*" else fmt_value(a) for a in args]
        if not args:
            words.append("*")
        self.request(" ".join(words + ["=", fmt_value(value)]))

    def run(self, t, *names):
        """Lock-step: move the clock of the external-clock runners (or those named) to t
        (datetime or ms), run their timers and events to idle.  Returns how many ran."""
        return int(self.request(" ".join(["run", str(_ms(t))] + list(names)))[2])

    def attach(self, name="*"):
        """Receive the actions (and notices) of a runner, or of all."""
        self.request("attach " + name)

    def detach(self, name="*"):
        self.request("detach " + name)

    def list(self):
        """[{"name", "run", "state", "image", "program"}]"""
        self.request("list")
        out = []
        for d in self.data:
            n, run, st, h, prog = d.split(" ", 4)
            out.append({"name": n, "run": run, "state": None if st == "-" else st, "image": h,
                        "program": None if prog == "-" else prog})
        return out

    def status(self, name):
        """{"run", "clock", "image", "program", "state", "params": {}, "globals": [...],
        "externs": {name: kind}, "faults": [(code, pc, state, ms)], "stats": {}}"""
        self.request("status " + name)
        st = {"params": {}, "globals": [], "externs": {}, "faults": [], "stats": {}}
        for d in self.data:
            key, _, rest = d.partition(" ")
            if key in ("run", "clock"):
                st[key] = rest
            elif key == "image":
                st["image"], _, prog = rest.partition(" ")
                st["program"] = None if prog == "-" else prog
            elif key == "state":
                st["state"] = None if rest == "-" else rest
            elif key == "param":
                k, _, v = rest.partition(" ")
                st["params"][k] = parse_value(v)
            elif key == "global":
                _i, _, v = rest.partition(" ")
                st["globals"].append(parse_value(v))
            elif key == "extern":
                k, _, v = rest.partition(" ")
                st["externs"][k] = v
            elif key == "fault":
                c, pc, s, ms = rest.split(" ")
                st["faults"].append((int(c), int(pc), s, int(ms)))
            elif key == "stat":
                k, _, v = rest.partition(" ")
                st["stats"][k] = int(v)
        return st

    def profile(self, name):
        """What the runner's handlers cost since it was deployed (or fsd started):
        {"handlers": {"STATE.on EVENT": {"runs", "instructions", "max", "faults"}},
        "externs": {name: calls}, "budget": instructions per handler run, "run_us", "max_run_us"}"""
        self.request("profile " + name)
        out = {"handlers": {}, "externs": {}}
        for d in self.data:
            w = d.split(" ")
            if w[0] == "handler":
                out["handlers"]["%s.on %s" % (w[1], w[2])] = dict(zip(("runs", "instructions", "max", "faults"),
                                                                       map(int, w[3:7])))
            elif w[0] == "extern":
                out["externs"][w[1]] = int(w[2])
            else:
                out[w[0]] = int(w[1])
        return out

    def source(self, name):
        """The source fsd keeps for the runner (None: deployed without it)."""
        self.request("source " + name)
        h = self.data[0] if self.data else ""
        return bytes.fromhex(h).decode("utf-8") if h else None

    def store(self, name):
        """The runner's @store table: {"NAME(args)": value}"""
        self.request("store " + name)
        out = {}
        for d in self.data:
            k, _, v = d.rpartition(" ")
            out[k] = parse_value(v)
        return out

    # -- watching ----------------------------------------------------------------------------
    def subscribe(self, name, kind, fn):
        """kind "observe" or "record": fn(line) for each "#FS:..." line (SPEC 10.4; a keyframe
        comes first).  kind "log": fn(level, message) for log statements, and fn("fault",
        text) / fn("notice", text)."""
        self._subs.setdefault((name, kind), []).append(fn)
        self.request("subscribe %s %s" % (name, kind))

    def unsubscribe(self, name, kind):
        self._subs.pop((name, kind), None)
        self.request("unsubscribe %s %s" % (name, kind))

    def monitor(self, name, **handlers):
        """A ``flowscript.Monitor`` following the runner (names from the source fsd keeps).
        Call ``pump()`` to feed it what arrived."""
        from .observe import Monitor
        from .transport import decode_frame_line
        from .api import compile as _compile
        src = self.source(name)
        mon = Monitor(_compile(src) if src else None, **handlers)

        def feed(line):
            frame = decode_frame_line(line[4:].encode("ascii"))
            if frame is not None:
                mon.feed(frame)
        self.subscribe(name, "observe", feed)
        return mon


class Adapter(Client):
    """A client that connects runners to the world (see the module doc): it attaches to the
    runners (default: all) and collects their actions; ``run`` returns them."""

    def __init__(self, path=DEFAULT_SOCKET, *, runners=("*",), **kw):
        super().__init__(path, **kw)
        for r in runners:
            self.attach(r)

    def run(self, t, *names):
        """Lock-step: run to idle at time t and return the actions the scripts took meanwhile."""
        start = len(self.actions)
        super().run(t, *names)
        out = self.actions[start:]
        del self.actions[start:]
        return out

    def take(self):
        """The actions collected so far (free-running runners: call pump() first)."""
        out, self.actions = self.actions, []
        return out


# ------------------------------------------------------------------------------ fsctl
CTL_HELP = """flowscript ctl [-s SOCKET] COMMAND ...    (SOCKET: $FSD_SOCKET or /run/fsd/fsd.sock)

  list                                  the runners: name, run state, state, image, program
  status RUNNER                         state, parameters, variables, externs, faults, counters
  deploy RUNNER FILE.fs|FILE.fsb [--host HOST.fsh] [--kind NAME=KIND ...] [--clock wall|external]
         [--start]                      deploy (a running runner restarts with the new image)
  start|stop|reset|remove|snapshot RUNNER
  params RUNNER NAME VALUE ...          one atomic parameter change
  post RUNNER|* EVENT [ARG ...]         queue an event (free-running runners run to idle)
  set RUNNER|* NAME [ARG ...] = VALUE   the value a @read extern returns
  run TIME [RUNNER ...]                 lock-step: run the external-clock runners to TIME
  store RUNNER                          the runner's @store table
  profile RUNNER                        per handler: runs, instructions (total, max), faults;
                                        extern calls; time spent running the script
  tail RUNNER [observe|record|log]      follow a runner: observe/record print '#FS:' lines
                                        (flowscript ctl tail R | flowscript view app.fs)
  actions [RUNNER]                      print the actions of a runner (default: all) as they come
  raw REQUEST ...                       send one request line, print the reply
"""


def ctl_main(argv):
    import sys
    sock = DEFAULT_SOCKET
    if len(argv) >= 2 and argv[0] in ("-s", "--socket"):
        sock, argv = argv[1], argv[2:]
    if not argv or argv[0] in ("-h", "--help", "help"):
        sys.stdout.write(CTL_HELP)
        return 0 if argv else 2
    cmd, rest = argv[0], argv[1:]
    try:
        c = Client(sock)
    except OSError as e:
        print("flowscript ctl: %s: %s" % (sock, e), file=sys.stderr)
        return 1
    quote_arg = lambda a: a if (a and not any(ch.isspace() for ch in a)) else V.quote(a.encode("utf-8"))
    try:
        if cmd == "deploy":
            import argparse
            ap = argparse.ArgumentParser(prog="flowscript ctl deploy")
            ap.add_argument("runner")
            ap.add_argument("file")
            ap.add_argument("--host")
            ap.add_argument("--kind", action="append", default=[])
            ap.add_argument("--clock", choices=("wall", "external"))
            ap.add_argument("--start", action="store_true")
            a = ap.parse_args(rest)
            from .hostprofile import HostProfile
            host = HostProfile.load(a.host) if a.host else None
            kinds = dict(k.split("=", 1) for k in a.kind)
            if a.file.endswith(".fsb"):
                with open(a.file, "rb") as f:
                    program = f.read()
                if host is not None:
                    from .bytecode import Program
                    problems = host.check(Program.from_bytes(program))
                    if problems:
                        raise FlowError("\n".join(str(p) for p in problems))
            else:
                with open(a.file) as f:
                    program = f.read()
            h = c.deploy(a.runner, program, host=host, kinds=kinds)
            if a.clock:
                c.clock(a.runner, a.clock)
            print("%s: image %s" % (a.runner, h))
            if a.start:
                print("%s: %s" % (a.runner, c.start(a.runner)))
        elif cmd == "list":
            for r in c.list():
                print("%-24s %-8s %-16s %s %s" % (r["name"], r["run"], r["state"] or "-", r["image"], r["program"] or "-"))
        elif cmd == "status" and len(rest) == 1:
            c.request("status " + rest[0])
            for d in c.data:
                print(d)
        elif cmd == "tail" and len(rest) in (1, 2):
            kind = rest[1] if len(rest) == 2 else "observe"
            if kind == "log":
                c.subscribe(rest[0], "log", lambda level, msg: print("%s %s" % (level, msg), flush=True))
            else:
                c.subscribe(rest[0], kind, lambda line: print(line, flush=True))
            while True:
                c.pump(1.0)
        elif cmd == "actions":
            c.on_action = lambda a: print("%s %s(%s)" % (a.runner, a.name, ", ".join(fmt_value(x) for x in a.args)),
                                          flush=True)
            c.on_notice = lambda n: print("%s %s %s" % (n.runner, n.kind, " ".join(n.words)), flush=True)
            c.attach(rest[0] if rest else "*")
            while True:
                c.pump(1.0)
        else:
            if cmd == "raw":
                line = " ".join(rest)
            else:
                line = " ".join([cmd] + [quote_arg(x) for x in rest])
            ok = c.request(line)
            for d in c.data:
                print(d)
            if len(ok) > 1:
                print(" ".join(ok[1:]))
    except FsdError as e:
        print("flowscript ctl: %s" % e, file=sys.stderr)
        return 1
    except FlowError as e:
        print("flowscript ctl: %s" % e, file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 0
    finally:
        c.close()
    return 0
