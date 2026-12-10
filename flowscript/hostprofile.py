"""Host profiles (SPEC 11): what a host offers a script, checked before a script is deployed.

A host profile is a FlowScript file that holds only ``extern`` and ``event`` declarations (and
notes); by convention it is named ``*.fsh``.  The note above an extern is its documentation, and
a tag in it says how a host that runs scripts out of process provides the extern:

    flow bitmaker

    # The fair price of the instrument.  @read
    extern fair() -> float
    # Place or replace a quote.  @action
    extern quote(int side, float price, float size)
    # @pure
    extern clamp(float x, float lo, float hi) -> float
    # Every engine tick.
    event tick

* ``@read``: returns a value the host knows (the daemon answers it from values the host pushes);
* ``@action``: returns nothing; the call is handed to the host;
* ``@pure``: computed from its arguments alone;
* ``@store``: a pair ``NAME(keys...) -> T`` / ``set_NAME(keys..., T value)`` over a table the runner
  keeps with the script (``mem(int i) -> float`` / ``set_mem(int i, float v)``).

Without a tag an extern that returns a value is ``read`` and one that returns nothing ``action``.

    profile = flowscript.HostProfile.load("bitmaker.fsh")
    problems = profile.check(flowscript.compile(source))     # [] when the script fits the host
"""

import difflib
import re
from collections import namedtuple

from .lexer import FlowError
from .parser import parse
from . import values as V

__all__ = ["HostProfile", "Problem", "KINDS"]

KINDS = ("read", "action", "pure", "store")
LIMITS = {"mem_bytes": V.STR_BYTES}     # the VM limits a profile may set (@limits), and their defaults
LIMIT_ALIASES = {"str_bytes": "mem_bytes"}  # their names before 0.15
_TAG = re.compile(r"(?<![\w@])@(\w+)\b")
_LIMITS = re.compile(r"(?<![\w@])@limits\b([^\n]*)")

Extern = namedtuple("Extern", "name params returns kind doc line")     # params: [(type, name)]
Event = namedtuple("Event", "name params doc line")


class Problem(namedtuple("Problem", "line message")):
    """Why a script does not fit a host: the script's source line (0: unknown) and a message."""
    __slots__ = ()

    def __str__(self):
        return ("line %d: %s" % (self.line, self.message)) if self.line else self.message


def _sig(name, params, returns=None):
    return "%s(%s)%s" % (name, ", ".join(("%s %s" % (t, n)).strip() for t, n in params),
                         " -> " + returns if returns else "")


def _raised(program):
    """Indexes of the events the program raises itself (EMIT instructions)."""
    from .bytecode import decode
    out, code, pc = set(), program.code, 0
    while pc < len(code):
        name, val, size = decode(code, pc)
        if name == "EMIT":
            out.add(val)
        pc += size
    return out


class HostProfile:
    """A host's externs and events.  ``HostProfile.load(path)`` or ``HostProfile(source)``."""

    def __init__(self, source):
        try:
            ast = parse(source)
        except FlowError as e:
            raise FlowError("host profile: %s" % e) from None
        self.name = ast.get("name")
        self.doc = ast.get("note")
        # "@limits mem_bytes=8192" in the file's note: the host's VM limits (SPEC 7.1)
        self.limits = dict(LIMITS)
        for m in _LIMITS.finditer(self.doc or ""):
            for word in m.group(1).split():
                k, eq, v = word.partition("=")
                k = LIMIT_ALIASES.get(k, k)
                if k not in LIMITS or not eq or not v.isdigit():
                    raise FlowError("host profile: @limits: expected NAME=NUMBER with NAME one of %s, not %r"
                                    % (", ".join(sorted(LIMITS)), word))
                self.limits[k] = int(v)
        if self.doc:
            self.doc = _LIMITS.sub("", self.doc).strip() or None
        self.externs = {}
        self.events = {}
        for it in ast["items"]:
            t, line = it["type"], it.get("line", 0)
            if t == "comment":
                continue
            if t not in ("extern", "event"):
                raise FlowError("host profile: line %d: a host profile declares only externs and events, "
                                "not a %s" % (line, t))
            note = it.get("note") or ""
            tags = [m.group(1) for m in _TAG.finditer(note)]
            doc = _TAG.sub("", note).strip() or None
            doc = re.sub(r"[ \t]+\n", "\n", re.sub(r"[ \t]{2,}", " ", doc)) if doc else None
            params = list(zip(it.get("ptypes") or [], it.get("params") or []))
            if t == "event":
                if tags:
                    raise FlowError("host profile: line %d: event %s: tags (@%s) are for externs"
                                    % (line, it["name"], tags[0]))
                self.events[it["name"]] = Event(it["name"], params, doc, line)
                continue
            bad = [k for k in tags if k not in KINDS]
            if bad:
                raise FlowError("host profile: line %d: extern %s: unknown tag @%s (known: %s)"
                                % (line, it["name"], bad[0], ", ".join("@" + k for k in KINDS)))
            if len(tags) > 1:
                raise FlowError("host profile: line %d: extern %s: one of @read, @action, @pure, not %s"
                                % (line, it["name"], " and ".join("@" + k for k in tags)))
            returns = it.get("returns")
            kind = tags[0] if tags else ("read" if returns else "action")
            if kind == "store":
                self.externs[it["name"]] = Extern(it["name"], params, returns, kind, doc, line)
                continue
            if kind == "action" and returns:
                raise FlowError("host profile: line %d: extern %s: an @action returns nothing" % (line, it["name"]))
            if kind != "action" and not returns:
                raise FlowError("host profile: line %d: extern %s: a @%s extern returns a value"
                                % (line, it["name"], kind))
            self.externs[it["name"]] = Extern(it["name"], params, returns, kind, doc, line)

        self._check_stores()

    def _check_stores(self):
        """@store externs come in pairs: NAME(keys) -> T and set_NAME(keys, T)."""
        stores = {n: e for n, e in self.externs.items() if e.kind == "store"}
        for n, e in stores.items():
            if n.startswith("set_") and n[4:] in stores:
                continue                                    # a setter: checked with its getter
            setter = stores.get("set_" + n)
            where = "host profile: line %d: @store %s" % (e.line, n)
            if not e.returns:
                raise FlowError("%s: the getter returns its value (a setter is named set_NAME)" % where)
            if setter is None:
                raise FlowError("%s: needs its setter @store set_%s(%s)" % (
                    where, n, ", ".join([t + " " + p for t, p in e.params] + [e.returns + " value"])))
            if setter.returns or [t for t, _p in setter.params] != [t for t, _p in e.params] + [e.returns]:
                raise FlowError("host profile: line %d: @store %s: expected %s" % (
                    setter.line, _sig(setter.name, setter.params, setter.returns),
                    _sig("set_" + n, e.params + [(e.returns, "value")])))

    @classmethod
    def load(cls, path):
        with open(path) as f:
            return cls(f.read())

    def __repr__(self):
        return "<HostProfile %s: %d externs, %d events>" % (self.name or "?", len(self.externs), len(self.events))

    def interface(self):
        """{"externs": {name: kind}, "events": [names]}"""
        return {"externs": {n: e.kind for n, e in self.externs.items()}, "events": list(self.events)}

    def check(self, program):
        """The problems that keep ``program`` (a compiled or loaded Program, or source) from running
        on this host: externs and events the host lacks, or declares with other types.
        Parameter names don't matter, only their types.  An event the script raises itself
        (``raise_event``) needs no host, unless the host declares it too: then the types must match."""
        if isinstance(program, str):
            from .api import compile as _compile
            program = _compile(program)
        lines = {}
        if program.ast is not None:
            for it in program.ast["items"]:
                if it["type"] in ("extern", "event"):
                    lines[(it["type"], it["name"])] = (it.get("line", 0), it.get("params") or [])
        out = []

        def mine(kind, name, types, returns=None):
            line, names = lines.get((kind, name), (0, []))
            params = [(V.TYPE_NAMES[t], names[i] if i < len(names) else "") for i, t in enumerate(types)]
            return line, _sig(name, params, returns)

        def missing(kind, name, line, have):
            close = difflib.get_close_matches(name, have, n=1)
            out.append(Problem(line, "the host has no %s %s%s" % (
                kind, name, " (did you mean %s?)" % close[0] if close else "")))

        for name, _argc, types, ret in program.externs:
            returns = None if ret == V.NONE_TYPE else V.TYPE_NAMES[ret]
            line, sig = mine("extern", name, types, returns)
            host = self.externs.get(name)
            if host is None:
                missing("extern", name, line, list(self.externs))
            elif [t for t, _n in host.params] != [V.TYPE_NAMES[t] for t in types] or host.returns != returns:
                out.append(Problem(line, "extern %s: the host has %s" % (sig, _sig(name, host.params, host.returns))))
        from .bytecode import BUILTIN_EVENTS
        timers = set(program.timers)
        raised = _raised(program)
        for i, (name, _argc, types) in enumerate(program.events):
            if i < len(BUILTIN_EVENTS) or i in timers:
                continue
            line, sig = mine("event", name, types)
            host = self.events.get(name)
            if host is None:
                if i not in raised:             # the script's own event (raise_event) needs no host
                    missing("event", name, line, list(self.events))
            elif [t for t, _n in host.params] != [V.TYPE_NAMES[t] for t in types]:
                out.append(Problem(line, "event %s: the host has %s" % (sig, _sig(name, host.params))))
        return sorted(out, key=lambda p: (p.line == 0, p.line))
