"""Bytecode definitions, .fsb file format (encode/decode) and disassembler.

See SPEC.md section 8 for the normative description.
"""

import struct
from collections import namedtuple

from .values import pack_value, unpack_value, TYPE_NAMES, NONE_TYPE, BOOL, JSON, show, BUILTINS, type_of

MAGIC = b"FSB1"
FORMAT_VERSION = 8   # 7: json; 8: json in extern and event signatures (an image is written
                     # in the oldest format that holds it: 6 without json, 7 without host json)
OLDEST_FORMAT = 5    # format 5 (before bool): comparisons and logic give int 0/1
HEADER_SIZE = 40
FLAG_DEBUG = 1
# Features the program needs from the VM.  A C VM built without one (FS_NO_FLOAT,
# FS_NO_TIME, FS_NO_STR) refuses images that set its flag.
FLAG_FLOAT = 2       # float values
FLAG_TIME = 4        # time values
FLAG_STR = 8         # strings made at run time (string memory); literals need no flag
FLAG_TEXT = 16       # text conversion of floats/times: str(float), str(time), float(s), time(s)
FLAG_JSON = 32       # json values (image format 7); needs run-time strings too
FEATURES = [(FLAG_FLOAT, "float", "FS_NO_FLOAT"), (FLAG_TIME, "time", "FS_NO_TIME"),
            (FLAG_STR, "run-time strings", "FS_NO_STR"),
            (FLAG_TEXT, "float/time text conversion", "FS_NO_TEXT"),
            (FLAG_JSON, "json", "FS_NO_JSON")]
TEXT_BUILTINS = (1, 6, 7, 8)   # float(str), str(float), str(time), time(str)
NONE16 = 0xFFFF

EV_BOOT, EV_ENTER, EV_EXIT, EV_PARAMS = 0, 1, 2, 3
BUILTIN_EVENTS = ["boot", "enter", "exit", "params"]
PARAM_RANGE = 1      # params section flags: the parameter has a range

# name -> (opcode, operand kind)   operand kinds: None, i32, i8, u8, u16, f64, i64
OPCODES = {
    "NOP": (0x00, None), "PUSH": (0x01, "i32"), "PUSH8": (0x02, "i8"), "PUSHS": (0x03, "u16"),
    "POP": (0x04, None), "DUP": (0x05, None), "PUSHF": (0x06, "f64"), "PUSHT": (0x07, "i64"),
    "PUSHB": (0x08, "u8"),
    "LOADG": (0x10, "u16"), "STOREG": (0x11, "u16"), "LOADL": (0x12, "u8"), "STOREL": (0x13, "u8"),
    "ADD": (0x20, None), "SUB": (0x21, None), "MUL": (0x22, None), "DIV": (0x23, None),
    "MOD": (0x24, None), "NEG": (0x25, None), "BAND": (0x26, None), "BOR": (0x27, None),
    "BXOR": (0x28, None), "BNOT": (0x29, None), "SHL": (0x2A, None), "SHR": (0x2B, None),
    "CONCAT": (0x2C, None),
    "EQ": (0x30, None), "NE": (0x31, None), "LT": (0x32, None), "LE": (0x33, None),
    "GT": (0x34, None), "GE": (0x35, None), "NOT": (0x36, None), "BOOL": (0x37, None),
    "JMP": (0x40, "u16"), "JZ": (0x41, "u16"), "JNZ": (0x42, "u16"),
    "CALL": (0x50, "u16"), "RET": (0x51, None), "RET0": (0x52, None), "XCALL": (0x53, "u16"),
    "BUILTIN": (0x54, "u8"), "RETN": (0x55, "u8"),
    "GOTO": (0x60, "u16"), "EMIT": (0x61, "u16"), "TSTART": (0x62, "u16"),
    "TEVERY": (0x63, "u16"), "TSTOP": (0x64, "u16"),
    # log statements: u16 = the message template (a string); its '{}' slots say how many values
    "LOGD": (0x65, "u16"), "LOGI": (0x66, "u16"), "LOGW": (0x67, "u16"), "LOGE": (0x68, "u16"),
    # json (image format 7)
    "PUSHN": (0x70, None), "JARR": (0x71, "u16"), "JOBJ": (0x72, "u16"), "JADD": (0x73, None),
    "JPUT": (0x74, None), "JGET": (0x75, None), "JCOPY": (0x76, None), "JEQ": (0x77, None),
    "JSETG": (0x78, "u16u8"), "JSETL": (0x79, "u8u8"), "JAPPG": (0x7A, "u16u8"),
    "JAPPL": (0x7B, "u8u8"), "JREMG": (0x7C, "u16u8"), "JREML": (0x7D, "u8u8"),
    "JNEXT": (0x7E, "u8u16"),
}
JSON_OPCODES = range(0x70, 0x7F)
BY_CODE = {code: (name, kind) for name, (code, kind) in OPCODES.items()}
OPERAND_SIZE = {None: 0, "i8": 1, "u8": 1, "u16": 2, "i32": 4, "f64": 8, "i64": 8,
                "u16u8": 3, "u8u8": 2, "u8u16": 3}
OPERAND_FMT = {"i8": "<b", "u8": "<B", "u16": "<H", "i32": "<i", "f64": "<d", "i64": "<q",
               "u16u8": "<HB", "u8u8": "<BB", "u8u16": "<BH"}

FAULTS = {
    1: "stack overflow", 2: "stack underflow", 3: "division by zero",
    4: "instruction budget exceeded", 5: "bad opcode", 6: "call depth exceeded",
    7: "event queue full", 8: "unbound extern", 9: "dispatch chain limit (script never idle)",
    10: "type mismatch", 11: "out of memory", 12: "too large for memory", 13: "invalid value",
    14: "json nested too deeply",
}


def pack_types(types):
    """Parameter types, 2 bits each (int 0, float 1, str 2, time 3), first parameter lowest;
    a bool is 0 here and a json 1 (format 8), both marked in bool_mask()."""
    v = 0
    for i, t in enumerate(types):
        v |= (0 if t == BOOL else 1 if t == JSON else t) << (2 * i)
    return v


def bool_mask(types):
    """Format 6: bit i set if parameter i is a bool (format 8: or a json)."""
    return sum(1 << i for i, t in enumerate(types) if t in (BOOL, JSON))


def unpack_types(v, n, mask=0):
    """mask bit set: a bool if the 2 type bits are 0, a json if they are 1 (format 8)."""
    out = []
    for i in range(n):
        bits = (v >> (2 * i)) & 3
        out.append((JSON if bits == 1 else BOOL) if mask >> i & 1 else bits)
    return tuple(out)


def host_json(prog):
    """json in an extern's or event's signature: the image needs format 8."""
    return (any(JSON in ts or r == JSON for _n, _a, ts, r in prog.externs) or
            any(JSON in ts for _n, _a, ts in prog.events))


class Param(namedtuple("Param", "name type default lo hi help")):
    """A parameter of a program: its name, type ("int", "float", "str" or "time"), default,
    range (lo, hi; None without one) and help text (None without one)."""
    __slots__ = ()


class Program:
    """In-memory representation of a compiled program (mirrors the .fsb file)."""

    def __init__(self):
        self.name = None
        self.version = 0
        self.format = FORMAT_VERSION   # the image format (5: loaded from an image without bool)
        self.strings = []      # list[str] (non-UTF-8 bytes kept with surrogateescape)
        self.globals = []      # initial values (int, float, values.Str, values.Time)
        self.externs = []      # (name, argc, param types, return type or NONE_TYPE)
        self.events = []       # (name, argc, param types)
        self.states = []       # name
        self.timers = []       # event index
        self.funcs = []        # (name, argc, nlocals, offset)
        self.handlers = []     # (state|None, event, argc, nlocals, offset)
        self.param_info = []   # (name, help or None, lo or None, hi or None): parameter i is global i
        self.rules = []        # the rules' messages (str), in source order
        self.check = None      # code offset of the check routine (None: no rules)
        self.code = b""
        # debug info (optional)
        self.lines = []        # (pc, line, node)
        self.global_names = []
        # set by flowscript.compile(); None/empty for a program loaded from bytecode
        self.source = None
        self.ast = None
        self.debug_info = None
        self.warnings = []
        self.image = None      # set by from_bytes: the image bytes it was loaded from

    # -- helpers -------------------------------------------------------------
    def event_index(self, name):
        for i, ev in enumerate(self.events):
            if ev[0] == name:
                return i
        return -1

    def state_index(self, name):
        try:
            return self.states.index(name)
        except ValueError:
            return -1

    def find_handler(self, state, event):
        glob = None
        for h in self.handlers:
            if h[1] != event:
                continue
            if h[0] == state and state is not None:
                return h
            if h[0] is None and glob is None:
                glob = h
        return glob

    def interface(self):
        """The program's names, as plain lists of str (handy for menus, tabs and checks):

            {"params": [...], "externs": [...], "events": [...], "timers": [...], "consts": [...],
             "vars": [...], "states": [...], "funcs": [...],
             "state_vars": {"STATE": [...]}, "handlers": {"STATE": ["EVENT", ...]}}

        events are the declared ones (not boot/enter/exit/params, nor timers); states start with
        the initial state, the rest in source order; every state has a key in state_vars and handlers.
        The names in handlers match ``to_svg(only="on:STATE.EVENT")``.

        A program compiled from source answers from the source.  One loaded from bytecode has no
        constants (they are compiled away) and, without debug info, no variable names; its
        handlers include the 'on enter' the compiler adds to reset a state's variables.
        """
        builtin = len(BUILTIN_EVENTS)
        timer_evs = set(self.timers)
        out = {
            "params": [n for n, _h, _lo, _hi in self.param_info],
            "externs": [e[0] for e in self.externs],
            "events": [e[0] for i, e in enumerate(self.events) if i >= builtin and i not in timer_evs],
            "timers": [self.events[t][0] for t in self.timers],
            "consts": [], "vars": [],
            "states": list(self.states),
            "funcs": [f[0] for f in self.funcs],
        }
        out["state_vars"] = {st: [] for st in self.states}
        out["handlers"] = {st: [] for st in self.states}
        if self.ast is not None:
            for it in self.ast["items"]:
                if it["type"] == "const":
                    out["consts"].append(it["name"])
                elif it["type"] == "var":
                    out["vars"].append(it["name"])
                elif it["type"] == "state":
                    out["state_vars"][it["name"]] = [v["name"] for v in it.get("vars") or [] if v["type"] == "var"]
                    out["handlers"][it["name"]] = [h["event"] for h in it["handlers"] if h["type"] == "on"]
            return out
        for name in self.global_names[len(self.param_info):]:
            st, dot, var = name.rpartition(".")
            if dot and st in out["state_vars"]:
                out["state_vars"][st].append(var)
            else:
                out["vars"].append(name)
        for st, ev, *_rest in self.handlers:
            if st is not None:
                out["handlers"][self.states[st]].append(self.events[ev][0])
        return out

    # -- serialisation ---------------------------------------------------------
    def save(self, path, debug=False):
        """Write the .fsb image (debug=True adds source lines and global names)."""
        with open(path, "wb") as f:
            f.write(self.to_bytes(debug))

    @property
    def params(self):
        """The parameters (SPEC 4.5): [Param(name, type, default, lo, hi, help)], values as
        plain Python (int, float, str, datetime); lo and hi None without a range."""
        from .api import _to_py
        return [Param(n, TYPE_NAMES[type_of(self.globals[i])], _to_py(self.globals[i]),
                      None if lo is None else _to_py(lo), None if hi is None else _to_py(hi), h)
                for i, (n, h, lo, hi) in enumerate(self.param_info)]

    def param_index(self, name):
        for i, p in enumerate(self.param_info):
            if p[0] == name:
                return i
        return -1

    def to_bytes(self, debug=False, help=True):
        strings = list(self.strings)

        def sidx(s):
            if s is None:
                return NONE16
            if s not in strings:
                strings.append(s)
            return strings.index(s)

        name_idx = sidx(self.name)
        v6 = self.format >= 6       # a format-5 program is written back as it was
        ext = b"".join(struct.pack("<HBBI", sidx(n), a, r, pack_types(ts)) +
                       (struct.pack("<I", bool_mask(ts)) if v6 else b"") for n, a, ts, r in self.externs)
        evs = b"".join(struct.pack("<HBBH", sidx(n), a, bool_mask(ts) if v6 else 0, pack_types(ts))
                       for n, a, ts in self.events)
        glb = b"".join(pack_value(v, lambda b: sidx(b.decode("utf-8", "surrogateescape"))) for v in self.globals)
        sts = b"".join(struct.pack("<H", sidx(n)) for n in self.states)
        tms = b"".join(struct.pack("<H", e) for e in self.timers)
        fns = b"".join(struct.pack("<HBBH", sidx(n), a, l, o) for n, a, l, o in self.funcs)
        hds = b"".join(struct.pack("<HHBBH", NONE16 if s is None else s, e, a, l, o)
                       for s, e, a, l, o in self.handlers)
        def bound(v):
            return pack_value(v, lambda b: 0)[1:] if v is not None else bytes(8)
        prm = b"".join(struct.pack("<HHB3x", sidx(n), sidx(h) if help and h else NONE16,
                                   PARAM_RANGE if lo is not None else 0) + bound(lo) + bound(hi)
                       for n, h, lo, hi in self.param_info)
        rls = b"".join(struct.pack("<H", sidx(m)) for m in self.rules)
        dbg = b""
        if debug:
            dbg = struct.pack("<H", len(self.lines))
            dbg += b"".join(struct.pack("<HHH", pc, ln & 0xFFFF, nd & 0xFFFF) for pc, ln, nd in self.lines)
            names = self.global_names or [""] * len(self.globals)
            dbg += b"".join(struct.pack("<H", sidx(n)) for n in names)
        strs = b""
        for s in strings:
            b = s.encode("utf-8", "surrogateescape")
            strs += struct.pack("<H", len(b)) + b + b"\x00"
        feats = features(self)
        fmt = self.format
        if fmt >= 6:                 # json needs format 7, host json 8; else the image stays format 6
            fmt = 8 if host_json(self) else 7 if feats & FLAG_JSON else 6
        header = MAGIC + struct.pack(
            "<HHHHHHHHHHHHIHHHH", fmt, (FLAG_DEBUG if debug else 0) | feats, name_idx,
            self.version & 0xFFFF, len(strings), len(self.globals), len(self.externs),
            len(self.events), len(self.states), len(self.timers), len(self.funcs),
            len(self.handlers), len(self.code), len(self.param_info), len(self.rules),
            NONE16 if self.check is None else self.check, 0)
        assert len(header) == HEADER_SIZE
        return header + strs + glb + prm + rls + ext + evs + sts + tms + fns + hds + self.code + dbg

    @classmethod
    def from_bytes(cls, data):
        try:
            p = cls._from_bytes(data)
            p.image = bytes(data)              # the exact image (its CRC-32 identifies it)
            return p
        except ValueError:
            raise
        except (IndexError, struct.error, UnicodeDecodeError) as e:
            raise ValueError("corrupt bytecode image: %s" % e)

    @classmethod
    def _from_bytes(cls, data):
        if data[:4] != MAGIC:
            raise ValueError("not a FlowScript bytecode file")
        (ver,) = struct.unpack_from("<H", data, 4)
        if not OLDEST_FORMAT <= ver <= FORMAT_VERSION:
            raise ValueError("unsupported bytecode version %d" % ver)
        (flags, name_idx, pver, ns, ng, nx, ne, nst, nt, nf, nh,
         csize, npr, nru, chk, _res) = struct.unpack_from("<HHHHHHHHHHHIHHHH", data, 6)
        p = cls()
        p.format = ver
        off = HEADER_SIZE
        for _ in range(ns):
            (ln,) = struct.unpack_from("<H", data, off)
            if len(data) < off + 3 + ln:
                raise ValueError("corrupt bytecode image: string table truncated")
            p.strings.append(data[off + 2:off + 2 + ln].decode("utf-8", "surrogateescape"))
            off += 3 + ln
        for _ in range(ng):
            p.globals.append(unpack_value(data, off, p.strings))
            off += 9
        if npr > ng:
            raise ValueError("corrupt bytecode image: more parameters than globals")
        for i in range(npr):
            n, h, fl = struct.unpack_from("<HHB", data, off)
            lo = hi = None
            if fl & PARAM_RANGE:
                gt = bytes([type_of(p.globals[i])])
                lo = unpack_value(gt + data[off + 8:off + 16], 0, p.strings)
                hi = unpack_value(gt + data[off + 16:off + 24], 0, p.strings)
            p.param_info.append((p.strings[n], None if h == NONE16 else p.strings[h], lo, hi))
            off += 24
        for _ in range(nru):
            p.rules.append(p.strings[struct.unpack_from("<H", data, off)[0]])
            off += 2
        p.check = None if chk == NONE16 else chk
        for _ in range(nx):
            n, a, r, ts = struct.unpack_from("<HBBI", data, off)
            mask = struct.unpack_from("<I", data, off + 8)[0] if ver >= 6 else 0
            p.externs.append((p.strings[n], a, unpack_types(ts, a, mask), r))
            off += 12 if ver >= 6 else 8
        for _ in range(ne):
            n, a, mask, ts = struct.unpack_from("<HBBH", data, off)
            p.events.append((p.strings[n], a, unpack_types(ts, a, mask if ver >= 6 else 0)))
            off += 6
        if ver < 8 and host_json(p):
            raise ValueError("json in an extern or event signature needs image format 8")
        for _ in range(nst):
            p.states.append(p.strings[struct.unpack_from("<H", data, off)[0]])
            off += 2
        for _ in range(nt):
            p.timers.append(struct.unpack_from("<H", data, off)[0])
            off += 2
        for _ in range(nf):
            n, a, l, o = struct.unpack_from("<HBBH", data, off)
            p.funcs.append((p.strings[n], a, l, o))
            off += 6
        for _ in range(nh):
            s, e, a, l, o = struct.unpack_from("<HHBBH", data, off)
            p.handlers.append((None if s == NONE16 else s, e, a, l, o))
            off += 8
        p.code = bytes(data[off:off + csize])
        off += csize
        if flags & FLAG_DEBUG:
            (nl,) = struct.unpack_from("<H", data, off)
            off += 2
            for _ in range(nl):
                p.lines.append(struct.unpack_from("<HHH", data, off))
                off += 6
            for _ in range(ng):
                p.global_names.append(p.strings[struct.unpack_from("<H", data, off)[0]])
                off += 2
        p.name = None if name_idx == NONE16 else p.strings[name_idx]
        p.version = pver
        return p


def features(prog):
    """FLAG_FLOAT | FLAG_TIME | FLAG_STR | FLAG_TEXT bits for what `prog` can ever use.

    Every value of those kinds starts at a typed declaration (global, extern, event),
    a typed constant push, CONCAT or a built-in, so scanning them is exact.
    """
    from .values import FLOAT, TIME, STR, JSON, type_of
    need = set()
    for v in prog.globals:
        need.add(type_of(v))
    for _n, _a, ts, r in prog.externs:
        need.update(ts)
        if r == STR:
            need.add("str-result")
        need.add(r)
    for _n, _a, ts in prog.events:
        need.update(ts)
        if STR in ts:
            need.add("str-result")          # the host's strings are copied into slots
    pc = 0
    while pc < len(prog.code):
        try:
            name, val, size = decode(prog.code, pc)
        except struct.error:                    # a cut-off operand (hand-made code): stop here
            break
        if code_json(name, val):
            need.add("json")
        if name == "PUSHF":
            need.add(FLOAT)
        elif name == "PUSHT":
            need.add(TIME)
        elif name == "CONCAT":
            need.add("str-result")
        elif name == "BUILTIN" and 0 <= val < len(BUILTINS):
            _bn, ps, r = BUILTINS[val]
            need.update(ps)
            need.add(r)
            if r == STR:
                need.add("str-result")
            if val in TEXT_BUILTINS:
                need.add("text")
        pc += size
    if JSON in need:
        need.add("json")
    if "json" in need:
        need.add("str-result")              # json_parse, json_text, kind() make strings
        need.add(FLOAT)                     # ... and a json number may be a float
    return ((FLAG_FLOAT if FLOAT in need else 0) | (FLAG_TIME if TIME in need else 0) |
            (FLAG_STR if "str-result" in need else 0) | (FLAG_TEXT if "text" in need else 0) |
            (FLAG_JSON if "json" in need else 0))


def code_json(name, val):
    return OPCODES.get(name, (0,))[0] in JSON_OPCODES or (
        name == "BUILTIN" and isinstance(val, int) and val >= 39)


def decode(code, pc):
    """Decode one instruction. Returns (name, operand, size)."""
    op = code[pc]
    if op not in BY_CODE:
        return ("???", op, 1)
    name, kind = BY_CODE[op]
    if kind is None:
        return (name, None, 1)
    val = struct.unpack_from(OPERAND_FMT[kind], code, pc + 1)
    return (name, val[0] if len(val) == 1 else val, 1 + OPERAND_SIZE[kind])


def operand_comment(prog, name, val, local_names=None):
    try:
        if name in ("PUSHS", "LOGD", "LOGI", "LOGW", "LOGE"):
            return show_str(prog.strings[val])
        if name == "PUSHT":
            from .values import Time
            return show(Time(val))
        if name == "PUSHB":
            return "true" if val else "false"
        if name == "BUILTIN":
            b = BUILTINS[val]
            return "%s(%s) -> %s" % (b[0], ", ".join(TYPE_NAMES[t] for t in b[1]), TYPE_NAMES[b[2]])
        if name in ("LOADG", "STOREG"):
            if prog.global_names:
                return prog.global_names[val]
            return prog.param_info[val][0] if val < len(prog.param_info) else ""   # names kept without -g
        if name in ("LOADL", "STOREL") and local_names:
            return local_names[val] if val < len(local_names) else ""
        if name == "CALL":
            return prog.funcs[val][0]
        if name == "XCALL":
            return prog.externs[val][0]
        if name == "GOTO":
            return prog.states[val]
        if name == "EMIT":
            return prog.events[val][0]
        if name in ("TSTART", "TEVERY", "TSTOP"):
            return prog.events[prog.timers[val]][0]
    except (IndexError, TypeError):
        pass
    return ""


def show_str(s):
    from .values import Str
    return show(Str(s.encode("utf-8", "surrogateescape")))


def sig(types, ret=None):
    out = "(%s)" % ", ".join(TYPE_NAMES[t] for t in types)
    if ret is not None and ret != NONE_TYPE:
        out += " -> " + TYPE_NAMES[ret]
    return out


def code_labels(prog):
    """pc -> label for handler/function entry points."""
    labels = {}
    for name, _a, _l, off in prog.funcs:
        labels[off] = "func %s" % name
    for st, ev, _a, _l, off in prog.handlers:
        evn = prog.events[ev][0]
        labels[off] = ("on %s" % evn) if st is None else ("%s: on %s" % (prog.states[st], evn))
    if prog.check is not None:
        labels[prog.check] = "check (rules)"
    return labels


def disassemble(prog, local_names=None):
    """Returns a list of dicts: pc, size, bytes(hex), op, arg, comment, label."""
    out = []
    labels = code_labels(prog)
    pc = 0
    code = prog.code
    while pc < len(code):
        name, val, size = decode(code, pc)
        out.append({
            "pc": pc, "size": size, "hex": code[pc:pc + size].hex(" "),
            "op": name, "arg": val,
            "comment": operand_comment(prog, name, val, (local_names or {}).get(pc)),
            "label": labels.get(pc),
        })
        pc += size
    return out


def disassemble_text(prog):
    lines = []
    if prog.name:
        lines.append("; flow %s version %d" % (prog.name, prog.version))
    lines.append("; %d bytes code, %d globals, %d externs, %d events, %d states, %d timers"
                 % (len(prog.code), len(prog.globals), len(prog.externs), len(prog.events),
                    len(prog.states), len(prog.timers)))
    for i, (n, _a, ts, r) in enumerate(prog.externs):
        lines.append("; extern %d: %s%s" % (i, n, sig(ts, r)))
    for i, (n, _a, ts) in enumerate(prog.events):
        lines.append("; event  %d: %s%s" % (i, n, sig(ts)))
    for i, v in enumerate(prog.globals):
        name = prog.global_names[i] if i < len(prog.global_names) else ""
        lines.append("; global %d: %s = %s" % (i, name, show(v)))
    for i, (n, _h, lo, hi) in enumerate(prog.param_info):
        lines.append("; param  %d: %s%s" % (i, n, (" in %s..%s" % (show(lo), show(hi))) if lo is not None else ""))
    for i, m in enumerate(prog.rules):
        lines.append("; rule   %d: %s" % (i + 1, show_str(m)))
    for i, n in enumerate(prog.states):
        lines.append("; state  %d: %s" % (i, n))
    for ins in disassemble(prog):
        if ins["label"]:
            lines.append("")
            lines.append("%s:" % ins["label"])
        arg = "" if ins["arg"] is None else str(ins["arg"])
        cmt = ("  ; " + ins["comment"]) if ins["comment"] else ""
        lines.append("  %04x  %-14s %-7s %s%s" % (ins["pc"], ins["hex"], ins["op"], arg, cmt))
    return "\n".join(lines) + "\n"
