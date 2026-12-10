"""FlowScript compiler: AST -> Program (bytecode + debug info).

Statically typed: every expression has one of the types int, float, str or time
(values.py). An int is promoted to float where a float is expected; nothing else is
converted implicitly (use int(), float(), str(), time()).
"""

import struct

from .lexer import FlowError
from .parser import parse, COMPARE_OPS
from .bytecode import Program, OPCODES, BUILTIN_EVENTS, EV_BOOT, EV_ENTER, EV_EXIT, EV_PARAMS
from . import intops
from . import values as V
from .values import INT, FLOAT, STR, TIME, BOOL, JSON, TYPE_NAMES, TYPE_CODES, NONE_TYPE
from . import jsonv as J

JSON_SCALARS = (INT, FLOAT, STR, BOOL)   # convert to json implicitly
JSON_WRAPS = ("has", "get", "kind", "keys", "json_text")   # built-ins that take any value as json
MAX_PATH = 255

VOID = None     # the "type" of a call that returns nothing


def tname(t):
    return "nothing" if t is None else TYPE_NAMES[t]

MAX_EVENT_ARGS = 8
MAX_LOCALS = 32     # params + locals per routine; must stay well below the VM stack (64)
MAX_PARAMS = 16
MAX_RESULTS = 8   # values a function can return (the VMs accept up to 16)
MAX_PROGRAM_PARAMS = 64   # 'param' declarations per program
MAX_RULES = 32            # 'require' rules per program

BIN_OPS = {
    "+": "ADD", "-": "SUB", "*": "MUL", "/": "DIV", "%": "MOD",
    "&": "BAND", "|": "BOR", "^": "BXOR", "<<": "SHL", ">>": "SHR",
    "==": "EQ", "!=": "NE", "<": "LT", "<=": "LE", ">": "GT", ">=": "GE",
}


class DebugInfo:
    """Rich debug info kept in memory by the toolchain/debugger."""

    def __init__(self):
        self.pc_node = {}        # pc -> node id
        self.pc_line = {}        # pc -> source line
        self.stmt_of = {}        # node id (expr or stmt) -> statement / handler node id
        self.value_marks = {}    # pc -> expr node id (TOS after executing pc is node's value)
        self.stmt_starts = {}    # pc -> statement id (first instruction of a statement)
        self.routines = []       # dicts: start, end, kind, name, state, locals, node
        self.node_lines = {}     # node id -> line
        self.warnings = []       # {"msg", "line", "col"}: compiled anyway

    def routine_at(self, pc):
        for r in self.routines:
            if r["start"] <= pc < r["end"]:
                return r
        return None

    def to_dict(self):
        return {
            "pc_node": self.pc_node, "pc_line": self.pc_line, "stmt_of": self.stmt_of,
            "value_marks": self.value_marks, "stmt_starts": self.stmt_starts,
            "routines": self.routines,
        }


class Routine:
    def __init__(self, kind, name, params, types, returns=None):
        self.kind = kind          # "func" or "handler"
        self.name = name
        self.locals = list(params)
        self.types = list(types)  # type code per local slot
        self.declared = set(params)
        self.loopvars = set()     # for-loop variables (visible only inside their loop)
        self.returns = returns    # functions: None, a type code, or a tuple of them (several results)

    def declare(self, name, t, node, comp):
        if name in self.locals:
            raise comp.err("'%s' is already declared in this %s" % (name, "function" if self.kind == "func" else "handler"), node)
        if len(self.locals) >= MAX_LOCALS:
            raise comp.err("too many local variables", node)
        self.locals.append(name)
        self.types.append(t)
        return len(self.locals) - 1

    def visible(self, name):
        return name in self.declared


class Label:
    __slots__ = ("pc", "refs")

    def __init__(self):
        self.pc = None
        self.refs = []


class Compiler:
    def __init__(self, ast, coerce=False):
        self.ast = ast
        # coerce (flowscript migrate): rewrite int conditions to 'x != 0' and truth values used
        # as numbers to 'int(x)' in the AST, instead of refusing them; the rewritten nodes
        # are in self.coerced
        self.coerce = coerce
        self.coerced = []
        self.next_id = max_node_id(ast)
        self.prog = Program()
        self.dbg = DebugInfo()
        self.code = bytearray()
        self.cur_node = None
        self.cur_stmt = None
        self.routine = None
        # symbol tables
        self.externs = {}   # name -> (index, argc, param types, return type or None)
        self.events = {}    # name -> (index, argc, params, param types)
        self.timers = {}    # name -> (index, event index)
        self.consts = {}    # name -> value (int, float, Str, Time)
        self.globals = {}   # name -> index (type: self.global_types[index])
        self.params = {}    # parameter name -> global index (parameters are globals 0..n-1)
        self.global_types = []
        self.funcs = {}     # name -> (index, argc, node, param types, return type or None)
        self.states = {}    # name -> index
        self.strings = {}
        self.in_boot = False    # compiling 'on boot' (runs before the initial state is entered)
        self.state_vars = {}    # state name -> {var name: global index}
        self.cur_state = None   # name of the state whose handler is being compiled

    # -- errors / helpers ------------------------------------------------------
    @staticmethod
    def err(msg, node=None):
        return FlowError(msg, node.get("line", 0) if node else 0, 0)

    def define(self, name, kind, node):
        for table, what in ((self.externs, "extern"), (self.events, "event"),
                            (self.timers, "timer"), (self.consts, "const"), (self.params, "param"),
                            (self.globals, "var"), (self.funcs, "func"), (self.states, "state")):
            if name in table:
                raise self.err("'%s' is already declared as %s" % (name, what), node)
        if name in BUILTIN_EVENTS:
            raise self.err("'%s' is a built-in event name" % name, node)

    def string(self, s):
        if isinstance(s, bytes):
            s = s.decode("utf-8", "surrogateescape")
        if s not in self.strings:
            self.strings[s] = len(self.prog.strings)
            self.prog.strings.append(s)
        return self.strings[s]

    def type_code(self, name, node):
        if name not in TYPE_CODES:
            raise self.err("unknown type '%s'" % name, node)
        return TYPE_CODES[name]

    # -- emission ----------------------------------------------------------------
    def emit(self, op, arg=None, node=None):
        code, kind = OPCODES[op]
        pc = len(self.code)
        if pc > 0xFFFF:
            raise self.err("program too large (code > 64 KiB)")
        nd = node if node is not None else self.cur_node
        self.code.append(code)
        if kind == "i32":
            self.code += struct.pack("<i", arg)
        elif kind == "i8":
            self.code += struct.pack("<b", arg)
        elif kind == "u8":
            self.code += struct.pack("<B", arg)
        elif kind == "f64":
            self.code += struct.pack("<d", arg)
        elif kind == "i64":
            self.code += struct.pack("<q", arg)
        elif kind == "u16":
            if isinstance(arg, Label):
                arg.refs.append(pc + 1)
                self.code += b"\0\0"
            else:
                self.code += struct.pack("<H", arg)
        elif kind == "u16u8":
            self.code += struct.pack("<HB", *arg)
        elif kind == "u8u8":
            self.code += struct.pack("<BB", *arg)
        elif kind == "u8u16":
            self.code += struct.pack("<B", arg[0])
            arg[1].refs.append(pc + 2)
            self.code += b"\0\0"
        if nd is not None:
            self.dbg.pc_node[pc] = nd["id"]
            self.dbg.pc_line[pc] = nd.get("line", 0)
        return pc

    def place(self, label):
        label.pc = len(self.code)
        for ref in label.refs:
            struct.pack_into("<H", self.code, ref, label.pc)

    def finish_labels(self, labels):
        for lb in labels:
            for ref in lb.refs:
                struct.pack_into("<H", self.code, ref, lb.pc)

    def push_const(self, v, node=None):
        """Push a constant value; returns the pc of the push."""
        t = V.type_of(v)
        if t == BOOL:
            return self.emit("PUSHB", 1 if v else 0, node)
        if t == INT:
            v = intops.wrap(v)
            return self.emit("PUSH8" if -128 <= v <= 127 else "PUSH", v, node)
        if t == FLOAT:
            if v == int(v) if v == v and abs(v) < 2 ** 31 else False:
                if not (v == 0 and str(v).startswith("-")):   # keep -0.0 exact
                    iv = int(v)
                    self.emit("PUSH8" if -128 <= iv <= 127 else "PUSH", iv, node)
                    return self.emit("BUILTIN", 0, node)      # float(int): 4-7 bytes instead of 9
            return self.emit("PUSHF", v, node)
        if t == STR:
            return self.emit("PUSHS", self.string(v.b), node)
        if v is None:
            return self.emit("PUSHN", None, node)
        return self.emit("PUSHT", v.ms, node)

    def convert_const(self, v, want, node, what="value"):
        """A constant converted to type `want` (int -> float only)."""
        t = V.type_of(v)
        if want is None or t == want:
            return v
        if t == INT and want == FLOAT:
            return float(v)
        if self.coerce and t == BOOL and want in (INT, FLOAT) and isinstance(node, dict):
            self.wrap_int(node)
            return int(v) if want == INT else float(v)
        raise self.err("%s is %s, expected %s" % (what, TYPE_NAMES[t], TYPE_NAMES[want]), node)

    # -- declarations -------------------------------------------------------------
    def collect(self):
        p = self.prog
        p.name = self.ast.get("name")
        p.version = int(self.ast.get("version") or 0)
        for i, n in enumerate(BUILTIN_EVENTS):
            p.events.append((n, 0, ()))
        # parameters are globals 0..n-1 (SPEC 4.5): give them their slots before any variable
        for item in self.ast["items"]:
            if item["type"] == "param":
                self.define(item["name"], "param", item)
                if item["vtype"] == "json":
                    raise self.err("a parameter cannot be json", item)
                if len(self.params) >= MAX_PROGRAM_PARAMS:
                    raise self.err("a program has at most %d parameters" % MAX_PROGRAM_PARAMS, item)
                self.params[item["name"]] = len(p.globals)
                p.globals.append(None)          # the default: set below, in source order
                self.global_types.append(self.type_code(item["vtype"], item))
                p.global_names.append(item["name"])
                p.param_info.append(None)
        for item in self.ast["items"]:
            t = item["type"]
            if t == "comment":
                continue
            if t == "param":
                self.collect_param(item)
                continue
            if t == "require":
                if len(p.rules) >= MAX_RULES:
                    raise self.err("a program has at most %d rules" % MAX_RULES, item)
                p.rules.append(item["message"])
                continue
            if t == "extern":
                self.define(item["name"], t, item)
                self.check_params(item["params"], item)
                ptypes = self.param_types(item)
                if JSON in ptypes or item.get("returns") == "json":
                    raise self.err("json in extern signatures is not supported yet", item)
                ret = self.type_code(item["returns"], item) if item.get("returns") else None
                self.externs[item["name"]] = (len(p.externs), len(item["params"]), ptypes, ret)
                p.externs.append((item["name"], len(item["params"]), tuple(ptypes),
                                  NONE_TYPE if ret is None else ret))
            elif t == "event":
                self.define(item["name"], t, item)
                params = item.get("params") or []
                self.check_params(params, item)
                if len(params) > MAX_EVENT_ARGS:
                    raise self.err("events can have at most %d parameters" % MAX_EVENT_ARGS, item)
                ptypes = self.param_types(item)
                if JSON in ptypes:
                    raise self.err("json event parameters are not supported yet", item)
                self.events[item["name"]] = (len(p.events), len(params), params, ptypes)
                p.events.append((item["name"], len(params), tuple(ptypes)))
            elif t == "timer":
                self.define(item["name"], t, item)
                ev = len(p.events)
                p.events.append((item["name"], 0, ()))
                self.timers[item["name"]] = (len(p.timers), ev)
                p.timers.append(ev)
            elif t == "const":
                self.define(item["name"], t, item)
                self.consts[item["name"]] = self.const_value(item["value"])
            elif t == "var":
                self.define(item["name"], t, item)
                self.globals[item["name"]] = len(p.globals)
                p.globals.append(self.initial_value(item))
                self.global_types.append(self.type_code(item.get("vtype") or "int", item))
                p.global_names.append(item["name"])
            elif t == "func":
                self.define(item["name"], t, item)
                self.check_params(item["params"], item)
                ret = self.result_types(item)
                self.funcs[item["name"]] = (len(self.funcs), len(item["params"]), item,
                                            self.param_types(item), ret)
            elif t == "state":
                self.define(item["name"], t, item)
                self.states[item["name"]] = None   # numbered below: the initial state is 0
            else:
                raise self.err("unknown declaration type '%s'" % t, item)
        # the initial state gets index 0, the VM's start state; the rest keep source order
        states = [i for i in self.ast["items"] if i["type"] == "state"]
        marked = [s for s in states if s.get("initial")]
        if len(marked) > 1:
            raise self.err("only one state can be 'initial' (already: '%s')" % marked[0]["name"],
                           marked[1])
        if not marked and len(states) > 1:
            raise self.err("mark the state the program starts in: 'initial state %s:'"
                           % states[0]["name"], states[0])
        first = marked[0] if marked else (states[0] if states else None)
        for s in ([first] if first else []) + [s for s in states if s is not first]:
            self.states[s["name"]] = len(p.states)
            p.states.append(s["name"])
        # state variables: after the top level, so any name clash is known
        for item in self.ast["items"]:
            if item["type"] != "state":
                continue
            own = self.state_vars[item["name"]] = {}
            for v in item.get("vars") or []:
                if v["type"] != "var":
                    continue
                self.define(v["name"], "var", v)
                if v["name"] in own:
                    raise self.err("'%s' is already declared in state '%s'"
                                   % (v["name"], item["name"]), v)
                own[v["name"]] = len(p.globals)
                p.globals.append(self.initial_value(v))
                self.global_types.append(self.type_code(v.get("vtype") or "int", v))
                p.global_names.append("%s.%s" % (item["name"], v["name"]))

    def collect_param(self, item):
        """A parameter's default and range: constants of its type (an int converts to a float)."""
        idx = self.params[item["name"]]
        t = self.global_types[idx]
        what = "the default of parameter '%s'" % item["name"]
        default = self.convert_const(self.param_const(item["value"], what), t, item["value"], what)
        lo = hi = None
        if item.get("lo") is not None:
            if t in (STR, BOOL):
                raise self.err("a %s parameter has no range ('%s')" % (TYPE_NAMES[t], item["name"]), item)
            lo = self.convert_const(self.param_const(item["lo"], "the range of '%s'" % item["name"]), t,
                                    item["lo"], "the lower bound of '%s'" % item["name"])
            hi = self.convert_const(self.param_const(item["hi"], "the range of '%s'" % item["name"]), t,
                                    item["hi"], "the upper bound of '%s'" % item["name"])
            if not V.binary("<=", lo, hi):
                raise self.err("the range of '%s' is empty: %s..%s" % (item["name"], V.show(lo), V.show(hi)), item)
            if not V.in_range(default, lo, hi):
                raise self.err("the default of '%s' (%s) is outside its range %s..%s"
                               % (item["name"], V.show(default), V.show(lo), V.show(hi)), item)
        self.prog.globals[idx] = default
        note = item.get("note")
        self.prog.param_info[idx] = (item["name"], note or None, lo, hi)

    def param_const(self, e, what):
        v = self.try_fold(e)
        if v is None:
            names = [n for n in self.names_in(e) if n in self.params]
            if names:
                raise self.err("%s must be a constant: a parameter ('%s') is not" % (what, names[0]), e)
            raise self.err("%s must be a constant expression" % what, e)
        return v

    @classmethod
    def names_in(cls, e):
        if not isinstance(e, dict):
            return []
        out = [e["name"]] if e.get("type") == "name" else []
        for k in ("left", "right", "operand"):
            out += cls.names_in(e.get(k))
        for a in e.get("args") or []:
            out += cls.names_in(a)
        return out

    def result_types(self, f):
        """A function's results: None, one type code, or a tuple of codes ('-> float, int')."""
        if not f.get("returns"):
            return None
        codes = tuple(self.type_code(t.strip(), f) for t in f["returns"].split(","))
        if len(codes) > MAX_RESULTS:
            raise self.err("a function returns at most %d values" % MAX_RESULTS, f)
        return codes[0] if len(codes) == 1 else codes

    @staticmethod
    def n_results(ret):
        return 0 if ret is None else len(ret) if isinstance(ret, tuple) else 1

    def global_index(self, name, node=None):
        """Slot of a state variable of the current state, else of a global, else None.

        Functions see no variables at all: data comes in as parameters and goes out
        with 'return' (or 'raise_event'), so only event handlers change program state.
        """
        if name in self.params:
            return self.params[name]       # read-only: target_type refuses assignments
        own = self.state_vars.get(self.cur_state) or {}
        if name in own:
            if self.in_boot:
                raise self.err("'on boot' runs before '%s' is entered, and entering resets its variables: "
                               "use '%s' in 'on enter' instead" % (self.cur_state, name), node)
            return own[name]
        if name in self.globals and self.routine.kind == "rule":
            raise self.err("a rule can use only parameters and constants, not the variable '%s'" % name, node)
        if name in self.globals and self.routine.kind == "func":
            raise self.err("functions cannot use global variables: pass '%s' in as a parameter, "
                           "or return a value and let the event handler store it" % name, node)
        return self.globals.get(name)

    def var_type(self, name, node):
        """Type of a readable variable/constant name, else raise."""
        r = self.routine
        if name in r.locals and r.visible(name):
            return r.types[r.locals.index(name)]
        gi = self.global_index(name, node)
        if gi is not None:
            return self.global_types[gi]
        if name in self.consts:
            return V.type_of(self.consts[name])
        if name in self.states or name in self.events or name in self.funcs or name in self.externs:
            raise self.err("'%s' is not a value" % name, node)
        raise self.other_state_var(name, node) or self.err("unknown name '%s'" % name, node)

    def other_state_var(self, name, node):
        owners = [st for st, vs in self.state_vars.items() if name in vs]
        if not owners:
            return None
        return self.err("'%s' is a variable of state %s, only visible in %s handlers"
                        % (name, " and ".join("'%s'" % o for o in owners),
                           "that state's" if len(owners) == 1 else "those states'"), node)

    def param_types(self, item):
        types = item.get("ptypes")
        if types is None:      # written without types: int (also the AST of older tools)
            types = ["int"] * len(item.get("params") or [])
        return [self.type_code(t, item) for t in types]

    def initial_value(self, item):
        t = self.type_code(item.get("vtype") or "int", item)
        if item.get("value") is None:
            return V.zero(t)
        if t == JSON:
            ok, c = self.const_json(item["value"])
            if not ok:
                raise self.err("a json variable starts with a constant, e.g. {\"a\": 1} or [] "
                               "(set other values in a handler)", item["value"])
            return None if c is None else J.JText(J.text(c))
        return self.convert_const(self.const_value(item["value"]), t, item["value"],
                                  "the initial value of '%s'" % item["name"])

    def check_params(self, params, node):
        if len(params) > MAX_PARAMS:
            raise self.err("too many parameters (max %d)" % MAX_PARAMS, node)
        seen = set()
        for prm in params:
            if prm in seen:
                raise self.err("duplicate parameter '%s'" % prm, node)
            seen.add(prm)

    def const_json(self, e):
        """(True, value) for a constant json expression (a literal of constants), else
        (False, None)."""
        t = e["type"]
        if t == "null":
            return True, None
        if t == "jarr":
            a = J.JArr()
            for it in e["items"]:
                ok, v = self.const_json(it)
                if not ok:
                    return False, None
                a.items.append(v)
            a.cap = len(a.items)
            return True, a
        if t == "jobj":
            o = J.JObj()
            for en in e["entries"]:
                k = self.try_fold(en["key"])
                ok, v = self.const_json(en["value"])
                if not ok or V.type_of(k) != STR:
                    return False, None
                if k.b in o.d:
                    raise self.err("key %s is given twice" % V.quote(k.b), en["key"])
                o.d[k.b] = [k, v]
            o.cap = len(o.d)
            return True, o
        v = self.try_fold(e)
        if v is None or V.type_of(v) not in JSON_SCALARS:
            return False, None
        return True, v

    def const_value(self, e):
        v = self.try_fold(e)
        if v is None:
            raise self.err("value must be a constant expression", e)
        return v

    def try_fold(self, e):
        """Evaluate a constant expression (a typed value), or return None."""
        t = e["type"]
        if t in ("null", "jarr", "jobj", "index"):
            return None
        if t == "num":
            v = e["value"]
            return v if isinstance(v, float) else intops.wrap(v)
        if t == "bool":
            return bool(e["value"])
        if t == "str":
            return V.Str(e["value"])
        if t == "name":
            if self.routine and e["name"] in self.routine.locals:
                return None
            return self.consts.get(e["name"])
        if t == "unary":
            v = self.try_fold(e["operand"])
            if v is None:
                return None
            vt = V.type_of(v)
            if e["op"] == "-" and vt == FLOAT:
                return -v
            if e["op"] == "not":
                return (not v) if vt == BOOL else None
            if vt != INT:
                return None          # a type error: reported when compiled
            return intops.UNARY[e["op"]](v)
        if t == "binary":
            a = self.try_fold(e["left"])
            if a is None:
                return None
            b = self.try_fold(e["right"])
            if b is None:
                return None
            op = e["op"]
            ta, tb = V.type_of(a), V.type_of(b)
            if JSON in (ta, tb):
                return None
            if op in ("and", "or", "xor"):
                if not ta == tb == BOOL:
                    return None
                return (a and b) if op == "and" else (a or b) if op == "or" else (a != b)
            rt = V.binary_type(op, ta, tb)
            if rt is None:
                return None
            if rt[1]:
                a = float(a)
            if rt[2]:
                b = float(b)
            try:
                r = V.binary(op, a, b)
            except intops.DivZero:
                raise self.err("division by zero in constant expression", e)
            return V.Str(r) if isinstance(r, bytes) else r
        if t == "callx" and e["name"] not in self.funcs and e["name"] not in self.externs:
            args = []
            for a in e.get("args") or []:
                v = self.try_fold(a)
                if v is None:
                    return None
                args.append(v)
            hit = self.resolve_builtin(e["name"], [V.type_of(a) for a in args], e, quiet=True)
            if hit is None:
                return None
            idx, ptypes, _ret = hit
            if idx == "identity":
                return args[0]
            if idx >= V.JSON_BUILTINS:
                return None
            if V.BUILTINS[idx][0] in V.IMPURE:
                return None
            args = [float(a) if pt == FLOAT and V.type_of(a) == INT else a for a, pt in zip(args, ptypes)]
            try:
                r = V.call_builtin(idx, args)
            except V.ValueFault:
                raise self.err("invalid value in constant expression '%s'" % e["name"], e)
            return V.Str(r) if isinstance(r, bytes) else r
        return None

    # -- program -------------------------------------------------------------------
    def compile(self):
        self.collect()
        func_offsets = {}
        seen_handlers = set()
        for item in self.ast["items"]:
            t = item["type"]
            if t == "func":
                func_offsets[item["name"]] = self.compile_func(item)
            elif t == "state":
                for h in item["handlers"]:
                    if h["type"] == "comment":
                        continue
                    self.compile_handler(h, item, seen_handlers)
                if self.state_vars[item["name"]] and \
                        (item["name"], EV_ENTER) not in seen_handlers:
                    self.compile_reset_handler(item)
        self.compile_rules()
        self.magic_number_warnings()
        self.dbg.warnings.sort(key=lambda w: w["line"])
        p = self.prog
        p.funcs = [None] * len(self.funcs)
        for name, (idx, argc, node, _pt, _ret) in self.funcs.items():
            nlocals = node["_nlocals"]
            p.funcs[idx] = (name, argc, nlocals, func_offsets[name])
            del node["_nlocals"]
        p.code = bytes(self.code)
        p.lines = [(pc, self.dbg.pc_line.get(pc, 0), nid) for pc, nid in sorted(self.dbg.pc_node.items())]
        self.check_defaults()
        return p

    def compile_rules(self):
        """The rules become one check routine: it returns 0 if every rule holds, else the
        (1-based) number of the first broken one (SPEC 4.5)."""
        rules = [i for i in self.ast["items"] if i["type"] == "require"]
        if not rules:
            return
        start = self.begin_routine("rule", "check", [], [], rules[0])
        for k, item in enumerate(rules, 1):
            self.cur_stmt = self.cur_node = item
            self.dbg.stmt_of[item["id"]] = item["id"]
            self.dbg.node_lines[item["id"]] = item.get("line", 0)
            self.dbg.stmt_starts[len(self.code)] = item["id"]
            ok = Label()
            self.cjump(item["cond"], ok, True)
            self.push_const(k, item)
            self.emit("RET", node=item)
            self.place(ok)
            self.finish_labels([ok])
        self.emit("RET0", node=rules[-1])
        self.end_routine(start, rules[0])
        self.prog.check = start

    def check_defaults(self):
        """The defaults must keep every rule: run the check routine on them."""
        if self.prog.check is None:
            return
        from .vm import VM
        vm = VM(self.prog, {})
        r = vm.run_check()
        if r == 0:
            return
        rules = [i for i in self.ast["items"] if i["type"] == "require"]
        if r > 0:
            raise self.err("the defaults break this rule: %s" % rules[r - 1]["message"], rules[r - 1])
        from .bytecode import FAULTS
        raise self.err("checking the rules on the defaults faulted: %s" % FAULTS.get(-r, -r), rules[0])

    MAGIC_OK = (-1, 0, 1)    # idioms, not magic: n > 0, x == 1, i != -1

    def magic_number_warnings(self):
        """A literal number compared directly hides its meaning: suggest a named const."""
        from .printer import expr_to_str

        def walk(o):
            if isinstance(o, list):
                for x in o:
                    walk(x)
                return
            if not isinstance(o, dict):
                return
            if o.get("type") == "binary" and o["op"] in COMPARE_OPS:
                for side in (o["left"], o["right"]):
                    if side["type"] == "num" and side["value"] not in self.MAGIC_OK:
                        lit = expr_to_str(side)
                        self.dbg.warnings.append({
                            "msg": "magic number %s in '%s': name it, e.g. 'const NAME = %s'"
                                   % (lit, expr_to_str(o), lit),
                            "line": side.get("line") or o.get("line", 0), "col": 1})
            for k, v in o.items():
                if k != "note" and isinstance(v, (dict, list)):
                    walk(v)

        for item in self.ast["items"]:
            if item["type"] == "func":
                walk(item["body"])
            elif item["type"] == "state":
                walk(item["handlers"])

    def begin_routine(self, kind, name, params, types, node, state=None, returns=None):
        self.routine = Routine(kind, name, params, types, returns)
        self.cur_stmt = node
        self.cur_node = node
        self.dbg.stmt_of[node["id"]] = node["id"]
        return len(self.code)

    def predeclare(self, body, node):
        """Locals are routine-scoped and start at their type's zero value: give every
        declaration in the body its slot now, and initialise the non-int ones (a stack slot
        starts as int 0), so a local declared in a branch that did not run still has a value
        of its type."""
        found = []

        def walk(stmts, nested):
            for st in stmts or []:
                if st["type"] == "local":
                    found.append((st, nested))
                elif st["type"] == "if":
                    for br in st["branches"]:
                        walk(br["body"], True)
                    walk(st.get("else_body"), True)
                elif st["type"] == "while":
                    walk(st["body"], True)
                elif st["type"] == "for":
                    found.append((st, True))
                    walk(st["body"], True)
        walk(body, False)
        for st, nested in found:
            if st["type"] == "for":
                self.declare_for(st, node)
                continue
            if st["name"] in (self.state_vars.get(self.cur_state) or {}):
                raise self.err("local '%s' would hide the state variable of the same name" % st["name"], st)
            if st["name"] in self.params:
                raise self.err("local '%s' would hide the parameter of the same name" % st["name"], st)
            if st["name"] in self.globals or st["name"] in self.consts:
                raise self.err("local '%s' would hide a global of the same name" % st["name"], st)
            t = self.type_code(st.get("vtype") or "int", st)
            idx = self.routine.declare(st["name"], t, st, self)
            # a declaration at the top of the body runs before any code that can see it
            if t != INT and nested:
                self.push_const(V.zero(t), node)
                self.emit("STOREL", idx, node)

    def declare_for(self, st, node):
        """A for loop: its variable (a json local; one already declared json is reused) and
        two hidden slots, the value it goes over and the position."""
        r = self.routine
        name = st["var"]
        if name in r.locals:
            if name not in r.loopvars:
                raise self.err("'%s' is already declared: a loop variable is a new name" % name, st)
        else:
            r.loopvars.add(name)
            self.check_local_name(name, st)
            idx = r.declare(name, JSON, st, self)
            self.push_const(None, node)
            self.emit("STOREL", idx, node)
        r.declare("$for%d" % st["id"], JSON, st, self)
        r.declare("$i%d" % st["id"], INT, st, self)

    def check_local_name(self, name, st):
        if name in (self.state_vars.get(self.cur_state) or {}):
            raise self.err("local '%s' would hide the state variable of the same name" % name, st)
        if name in self.params:
            raise self.err("local '%s' would hide the parameter of the same name" % name, st)
        if name in self.globals or name in self.consts:
            raise self.err("local '%s' would hide a global of the same name" % name, st)

    def end_routine(self, start, node, state=None):
        self.dbg.routines.append({
            "start": start, "end": len(self.code), "kind": self.routine.kind,
            "name": self.routine.name, "state": state, "locals": list(self.routine.locals),
            "types": [TYPE_NAMES[t] for t in self.routine.types], "node": node["id"],
        })
        n = len(self.routine.locals)
        self.routine = None
        return n

    def compile_func(self, f):
        _idx, _argc, _node, ptypes, ret = self.funcs[f["name"]]
        start = self.begin_routine("func", f["name"], f["params"], ptypes, f, returns=ret)
        self.predeclare(f["body"], f)
        self.block(f["body"])
        if not self.ends_flow(f["body"]):
            if isinstance(ret, tuple):    # falling off the end returns the zero value of each result
                for t in ret:
                    self.push_const(V.zero(t), f)
                self.emit("RETN", len(ret), node=f)
            elif ret is None or ret == INT:
                self.emit("RET0", node=f)
            else:               # falling off the end returns the zero value of the type
                self.push_const(V.zero(ret), f)
                self.emit("RET", node=f)
        f["_nlocals"] = self.end_routine(start, f)
        return start

    def compile_handler(self, h, state, seen):
        ev = h["event"]
        sname = state["name"] if state else None
        if ev in ("enter", "exit", "params"):
            evi, argc, eparams, etypes = BUILTIN_EVENTS.index(ev), 0, [], []
        elif ev == "boot":
            if self.states[sname] != 0:
                initial = next(n for n, i in self.states.items() if i == 0)
                raise self.err("'on boot' goes in the initial state ('%s'): it runs once at start, "
                               "before that state is entered" % initial, h)
            evi, argc, eparams, etypes = EV_BOOT, 0, [], []
        elif ev in self.events:
            evi, argc, eparams, etypes = self.events[ev]
        elif ev in self.timers:
            evi, argc, eparams, etypes = self.timers[ev][1], 0, [], []
        else:
            raise self.err("unknown event '%s' (declare it with 'event %s')" % (ev, ev), h)
        key = (sname, evi)
        if key in seen:
            raise self.err("duplicate handler for '%s'%s" % (ev, (" in state " + sname) if sname else ""), h)
        seen.add(key)
        params = h.get("params")
        if params is None:
            params = list(eparams)
        self.check_params(params, h)
        for prm in params:
            if prm in (self.state_vars.get(sname) or {}):
                raise self.err("parameter '%s' would hide the state variable of the same name" % prm, h)
            if prm in self.params:
                raise self.err("'%s' would hide the program parameter of the same name" % prm, h)
        if len(params) > argc:
            raise self.err("event '%s' has only %d parameter(s)" % (ev, argc), h)
        label = ("%s.on %s" % (sname, ev)) if sname else ("on " + ev)
        start = self.begin_routine("handler", label, params, etypes[:len(params)], h, sname)
        # pad locals so all event args fit (unnamed ones get hidden names)
        while len(self.routine.locals) < argc:
            self.routine.types.append(etypes[len(self.routine.locals)])
            self.routine.locals.append("$arg%d" % len(self.routine.locals))
        self.cur_state = sname
        self.in_boot = ev == "boot"
        self.predeclare(h["body"], h)
        if ev == "enter":
            self.reset_state_vars(state)
        self.block(h["body"])
        self.cur_state = None
        self.in_boot = False
        if not self.ends_flow(h["body"]):
            self.emit("RET0", node=h)
        nlocals = self.end_routine(start, h, sname)
        self.prog.handlers.append((self.states[sname], evi, argc, nlocals, start))

    def reset_state_vars(self, state):
        """Entering a state sets its variables back to their initial values."""
        for v in state.get("vars") or []:
            if v["type"] != "var":
                continue
            saved = (self.cur_stmt, self.cur_node)
            self.cur_stmt = self.cur_node = v
            self.dbg.stmt_of[v["id"]] = v["id"]
            self.dbg.node_lines[v["id"]] = v.get("line", 0)
            self.dbg.stmt_starts[len(self.code)] = v["id"]
            idx = self.state_vars[state["name"]][v["name"]]
            if self.global_types[idx] == JSON and v.get("value") is not None:
                self.json_value(v["value"], "'%s' is json:" % v["name"])
            else:
                if v.get("value") is not None:
                    self.track(v["value"])
                    self.track_subtree(v["value"])
                self.push_const(self.prog.globals[idx], v)
            self.emit("STOREG", idx, v)
            self.cur_stmt, self.cur_node = saved

    def compile_reset_handler(self, state):
        """A state with variables but no 'on enter' gets one that only resets them."""
        sname = state["name"]
        first = next(v for v in state["vars"] if v["type"] == "var")
        start = self.begin_routine("handler", "%s.on enter" % sname, [], [], first, sname)
        self.reset_state_vars(state)
        self.emit("RET0", node=first)
        nlocals = self.end_routine(start, first, sname)
        self.prog.handlers.append((self.states[sname], EV_ENTER, 0, nlocals, start))

    @staticmethod
    def ends_flow(body):
        real = [s for s in body if s["type"] != "comment"]
        return bool(real) and real[-1]["type"] in ("return", "goto")

    # -- statements ------------------------------------------------------------------
    def block(self, body):
        for s in body or []:
            self.stmt(s)

    def stmt(self, s):
        t = s["type"]
        if t == "comment":
            return
        saved = (self.cur_stmt, self.cur_node)
        self.cur_stmt = s
        self.cur_node = s
        self.dbg.stmt_of[s["id"]] = s["id"]
        self.dbg.node_lines[s["id"]] = s.get("line", 0)
        self.dbg.stmt_starts[len(self.code)] = s["id"]
        getattr(self, "stmt_" + t)(s)
        self.cur_stmt, self.cur_node = saved

    def stmt_assign(self, s):
        name = s["target"]
        self.store(name, s, self.target_type(name, s), s["value"])

    def target_type(self, name, s):
        r = self.routine
        if name in r.locals and r.visible(name):
            return r.types[r.locals.index(name)]
        if name in self.params:
            raise self.err("cannot assign to parameter '%s': parameters are set by the host" % name, s)
        gi = self.global_index(name, s)
        if gi is not None:
            return self.global_types[gi]
        if name in self.consts:
            raise self.err("cannot assign to constant '%s'" % name, s)
        raise self.other_state_var(name, s) or \
            self.err("unknown variable '%s' (declare it with a type, e.g. 'int %s = 0')" % (name, name), s)

    def store(self, name, s, t, value):
        if t == JSON:
            self.json_value(value, "'%s' is json:" % name)
        else:
            self.expr(value, t, "'%s' is %s:" % (name, TYPE_NAMES[t]))
        r = self.routine
        if name in r.locals and r.visible(name):
            self.emit("STOREL", r.locals.index(name), s)
        else:
            self.emit("STOREG", self.global_index(name, s), s)

    def stmt_local(self, s):
        idx = self.routine.locals.index(s["name"])
        t = self.routine.types[idx]
        if s.get("value") is not None and t == JSON:
            self.json_value(s["value"], "'%s' is json:" % s["name"])
        elif s.get("value") is not None:
            self.expr(s["value"], t, "'%s' is %s:" % (s["name"], TYPE_NAMES[t]))
        else:
            self.push_const(V.zero(t), s)
        self.routine.declared.add(s["name"])
        self.emit("STOREL", idx, s)

    LOG_OPS = {"debug": "LOGD", "info": "LOGI", "warning": "LOGW", "error": "LOGE"}

    def stmt_log(self, s):
        """warning "text {expr} ...": the values go to the host with the message template.
        The VM never builds the text (it works without run-time strings or float formatting)."""
        pieces, _texts = V.split_template(s["text"])
        args = s.get("args") or []
        if len(args) > V.MAX_LOG_ARGS:
            raise self.err("a message can show at most %d values" % V.MAX_LOG_ARGS, s)
        for e in args:
            self.value_type(e)                        # any type, but it must be a value
            self.expr(e)
        self.emit(self.LOG_OPS[s["level"]], self.string(V.log_template(pieces).encode("utf-8", "surrogateescape")), s)

    def stmt_call(self, s):
        if s["name"] in ("append", "remove") and s["name"] not in self.funcs and s["name"] not in self.externs:
            return self.stmt_jpath(s)
        _kind, _idx, _pt, ret = self.call_target(s)
        self.call(s, s)
        for _ in range(max(1, self.n_results(ret))):    # a call without results pushes int 0
            self.emit("POP", node=s)

    def stmt_massign(self, s):
        """a, b, c = f(...): the results of a function, assigned in order."""
        call = s["value"]
        targets = s["targets"]
        if call.get("name") not in self.funcs:
            raise self.err("'%s' is not a function of this program: only a func with several results "
                           "can be assigned to several variables" % call.get("name"), s)
        _kind, _idx, _pt, ret = self.call_target(call)
        n = self.n_results(ret)
        if n != len(targets):
            raise self.err("'%s' returns %d value%s, but %d variable%s are assigned"
                           % (call["name"], n, "" if n == 1 else "s", len(targets), "" if len(targets) == 1 else "s"), s)
        dup = next((t for i, t in enumerate(targets) if t in targets[:i]), None)
        if dup:
            raise self.err("'%s' is assigned twice" % dup, s)
        ttypes = [self.target_type(t, s) for t in targets]
        self.track(call)
        self.call(call, s)
        r = self.routine
        for name, tt, rt in reversed(list(zip(targets, ttypes, ret))):     # the last result is on top
            if rt != tt and not (tt == JSON and rt in JSON_SCALARS):
                if rt == INT and tt == FLOAT:
                    self.emit("BUILTIN", 0, node=s)                       # float(int)
                else:
                    raise self.err("'%s' is %s, but result %d of %s() is %s"
                                   % (name, TYPE_NAMES[tt], targets.index(name) + 1, call["name"],
                                      TYPE_NAMES[rt]), s)
            if name in r.locals and r.visible(name):
                self.emit("STOREL", r.locals.index(name), s)
            else:
                self.emit("STOREG", self.global_index(name, s), s)

    def stmt_if(self, s):
        end = Label()
        labels = [end]
        branches = s["branches"]
        for i, br in enumerate(branches):
            nxt = Label()
            labels.append(nxt)
            self.cjump(br["cond"], nxt, False)
            self.block(br["body"])
            last = (i == len(branches) - 1)
            if not last or s.get("else_body") is not None:
                if not self.ends_flow(br["body"]):
                    self.emit("JMP", end, s)
            self.place(nxt)
        if s.get("else_body") is not None:
            self.block(s["else_body"])
        self.place(end)
        self.finish_labels(labels)

    def stmt_while(self, s):
        top = Label()
        end = Label()
        self.place(top)
        self.dbg.stmt_starts[top.pc] = s["id"]
        self.cjump(s["cond"], end, False)
        self.block(s["body"])
        self.emit("JMP", top, s)
        self.place(end)
        self.finish_labels([top, end])

    def stmt_goto(self, s):
        if s["state"] not in self.states:
            raise self.err("unknown state '%s'" % s["state"], s)
        self.emit("GOTO", self.states[s["state"]], s)

    def stmt_emit(self, s):
        name = s["event"]
        if name in self.timers:
            raise self.err("cannot emit timer event '%s' (use start)" % name, s)
        if name not in self.events:
            raise self.err("unknown event '%s'" % name, s)
        idx, argc, params, ptypes = self.events[name]
        args = s.get("args") or []
        if len(args) != argc:
            raise self.err("event '%s' takes %d argument(s), got %d" % (name, argc, len(args)), s)
        for a, prm, pt in zip(args, params, ptypes):
            self.expr(a, pt, "%s(%s %s):" % (name, TYPE_NAMES[pt], prm))
        self.emit("EMIT", idx, s)

    def timer_index(self, s):
        if s["timer"] not in self.timers:
            raise self.err("unknown timer '%s' (declare it with 'timer %s')" % (s["timer"], s["timer"]), s)
        return self.timers[s["timer"]][0]

    def stmt_start(self, s):
        idx = self.timer_index(s)
        self.expr(s["ms"], INT, "the timer duration (ms):")
        self.emit("TEVERY" if s.get("every") else "TSTART", idx, s)

    def stmt_stop(self, s):
        self.emit("TSTOP", self.timer_index(s), s)

    def stmt_return(self, s):
        v = s.get("value")
        ret = self.routine.returns
        if s.get("values"):
            if self.routine.kind == "handler":
                raise self.err("event handlers cannot return a value", s)
            n = self.n_results(ret)
            if not isinstance(ret, tuple) or n != len(s["values"]):
                raise self.err("'%s' returns %d value%s, not %d" % (self.routine.name, n, "" if n == 1 else "s",
                                                                    len(s["values"])), s)
            for i, (e, t) in enumerate(zip(s["values"], ret)):
                self.expr(e, t, "result %d of '%s' is %s:" % (i + 1, self.routine.name, TYPE_NAMES[t]))
                self.copy_out(e, t)
            self.emit("RETN", len(ret), node=s)
            return
        if isinstance(ret, tuple):
            raise self.err("'%s' returns %d values: return %s" % (self.routine.name, len(ret),
                                                              ", ".join("..." for _ in ret)), s)
        if v is None:
            if self.routine.kind == "func" and ret is not None:
                raise self.err("'%s' must return a %s value" % (self.routine.name, TYPE_NAMES[ret]), s)
            self.emit("RET0", node=s)
            return
        if self.routine.kind == "handler":
            raise self.err("event handlers cannot return a value", s)
        if self.routine.returns is None:
            raise self.err("'%s' returns nothing: declare its type, e.g. 'func %s(...) -> int:'"
                           % (self.routine.name, self.routine.name), s)
        self.expr(v, self.routine.returns, "'%s' returns %s:" % (self.routine.name, TYPE_NAMES[self.routine.returns]))
        self.copy_out(v, self.routine.returns)
        self.emit("RET", node=s)

    def copy_out(self, e, t):
        """A json result is copied unless it is fresh or belongs to the returning routine."""
        if t == JSON and not self.fresh(e) and not self.local_rooted(e):
            self.emit("JCOPY", node=e)

    # -- json statements ---------------------------------------------------------------
    def json_target(self, name, s):
        """-> (local?, slot) of a json variable changed in place."""
        t = self.target_type(name, s)
        if t != JSON:
            raise self.err("'%s' is %s: only a json variable has entries" % (name, TYPE_NAMES[t]), s)
        r = self.routine
        if name in r.locals and r.visible(name):
            return True, r.locals.index(name)
        return False, self.global_index(name, s)

    def path_keys(self, keys, s):
        if len(keys) > MAX_PATH:
            raise self.err("a json path has at most %d keys" % MAX_PATH, s)
        for k in keys:
            kt = self.value_type(k)
            if kt not in (INT, STR, JSON):
                raise self.err("a key is a str (object) or an int (array), not %s" % TYPE_NAMES[kt], k)
            self.expr(k)

    def stmt_jset(self, s):
        local, slot = self.json_target(s["target"], s)
        self.path_keys(s["keys"], s)
        self.json_value(s["value"], "a json entry:")
        self.emit("JSETL" if local else "JSETG", (slot, len(s["keys"])), s)

    @staticmethod
    def split_path(e):
        keys = []
        while e["type"] == "index":
            keys.insert(0, e["key"])
            e = e["obj"]
        return e, keys

    def stmt_jpath(self, s):
        """append(path, value) and remove(path, key): change a json variable in place."""
        name = s["name"]
        args = s.get("args") or []
        if len(args) != 2:
            raise self.err("%s() takes 2 arguments: %s" % (
                name, "append(list, value)" if name == "append" else "remove(json, key or index)"), s)
        root, keys = self.split_path(args[0])
        if root["type"] != "name":
            raise self.err("the first argument of %s() is a json variable, or a path into one "
                           "such as j[\"list\"]" % name, args[0])
        for k in keys:
            self.track(k)
        local, slot = self.json_target(root["name"], s)
        if name == "append":
            self.path_keys(keys, s)
            self.json_value(args[1], "append(list, value):")
            self.emit("JAPPL" if local else "JAPPG", (slot, len(keys)), s)
        else:
            self.path_keys(keys + [args[1]], s)
            self.emit("JREML" if local else "JREMG", (slot, len(keys) + 1), s)

    def stmt_for(self, s):
        r = self.routine
        it = s["iter"]
        t = self.value_type(it)
        if t != JSON:
            raise self.err("for goes over a json array or object, not %s" % TYPE_NAMES[t], it)
        snap = r.locals.index("$for%d" % s["id"])
        var = r.locals.index(s["var"])
        self.expr(it, JSON)
        copy_it, copy_var = self.for_needs_copy(s)
        if not self.fresh(it) and copy_it:
            self.emit("JCOPY", node=s)
        self.emit("STOREL", snap, s)
        self.emit("PUSH8", 0, s)
        self.emit("STOREL", snap + 1, s)
        top, end = Label(), Label()
        self.place(top)
        self.dbg.stmt_starts[top.pc] = s["id"]
        self.emit("JNEXT", (snap, end), s)
        if s["var"] in r.declared:
            raise self.err("loop variable '%s' is already in use by an enclosing loop" % s["var"], s)
        r.declared.add(s["var"])
        if copy_var:                       # the body changes it: its own copy
            self.emit("JCOPY", node=s)
        self.emit("STOREL", var, s)
        self.block(s["body"])
        self.emit("JMP", top, s)
        self.place(end)
        self.finish_labels([top, end])
        # the loop variable ends with the loop; neither it nor the hidden value keeps a
        # reference into what the loop went over
        r.declared.discard(s["var"])
        self.emit("PUSHN", None, s)
        self.emit("STOREL", var, s)
        self.emit("PUSHN", None, s)
        self.emit("STOREL", snap, s)

    def for_needs_copy(self, s):
        """-> (copy the value gone over, copy each element).  The loop goes over the value as
        it was: it is copied unless the body cannot change it (the body does not write that
        variable and, for a global, calls no function).  The loop variable gets its own copy
        of each element if the body changes it."""
        root, _keys = self.split_path(s["iter"])
        name = root.get("name")
        r = self.routine
        is_local = name in r.locals and r.visible(name)
        written, calls = set(), [False]

        def walk(o):
            if isinstance(o, list):
                for x in o:
                    walk(x)
                return
            if not isinstance(o, dict):
                return
            ty = o.get("type")
            if ty in ("assign",):
                written.add(o["target"])
            elif ty == "jset":
                written.add(o["target"])
            elif ty == "massign":
                written.update(o["targets"])
            elif ty in ("local", "for"):
                written.add(o.get("name") or o.get("var"))
            elif ty in ("call", "callx"):
                if o["name"] in ("append", "remove") and o.get("args"):
                    written.add(self.split_path(o["args"][0])[0].get("name"))
                if o["name"] in self.funcs or o["name"] in self.externs:
                    calls[0] = True
            for k, v in o.items():
                if k != "note" and isinstance(v, (dict, list)):
                    walk(v)
        walk(s["body"])
        return (root["type"] != "name" or name in written or (calls[0] and not is_local),
                s["var"] in written)

    # -- expressions -----------------------------------------------------------------
    def mark(self, e, pc):
        self.dbg.value_marks[pc] = e["id"]

    def track(self, e):
        self.dbg.stmt_of[e["id"]] = self.cur_stmt["id"]
        self.dbg.node_lines[e["id"]] = e.get("line", 0)

    def typeof(self, e):
        """Static type of an expression (INT, FLOAT, STR, TIME or VOID); raises on errors."""
        t = e["type"]
        if t == "num":
            return FLOAT if isinstance(e["value"], float) else INT
        if t == "bool":
            return BOOL
        if t == "str":
            return STR
        if t == "null":
            return JSON
        if t == "jarr":
            for it in e["items"]:
                self.json_ok(it)
            return JSON
        if t == "jobj":
            for en in e["entries"]:
                kt = self.value_type(en["key"])
                if kt not in (STR, JSON):
                    raise self.err("an object key is a str, not %s" % TYPE_NAMES[kt], en["key"])
                self.json_ok(en["value"])
            return JSON
        if t == "index":
            ot = self.value_type(e["obj"])
            if ot != JSON:
                raise self.err("only a json value has entries ([...]); this is %s" % TYPE_NAMES[ot], e)
            kt = self.value_type(e["key"])
            if kt not in (INT, STR, JSON):
                raise self.err("a key is a str (object) or an int (array), not %s" % TYPE_NAMES[kt], e["key"])
            return JSON
        if t == "name":
            return self.var_type(e["name"], e)
        if t in ("callx", "call"):
            ret = self.call_target(e)[3]
            if isinstance(ret, tuple):
                raise self.err("'%s' returns %d values: assign them with %s = %s(...)"
                               % (e["name"], len(ret), ", ".join("abcdefgh"[i] for i in range(len(ret))),
                                  e["name"]), e)
            return ret
        if t == "unary":
            ot = self.value_type(e["operand"])
            if e["op"] == "not":
                if ot == INT and self.coerce:          # not x  ->  x == 0
                    inner = e["operand"]
                    e.update({"type": "binary", "op": "==", "left": inner,
                              "right": {"id": self.new_id(), "type": "num", "value": 0, "text": "0",
                                        "line": e.get("line", 0)}})
                    del e["operand"]
                    self.coerced.append(e)
                    return BOOL
                if ot != BOOL:
                    ot = self.need_bool(e["operand"], ot, "'not' needs a condition (bool)")
                return BOOL
            if e["op"] == "-" and ot in (INT, FLOAT):
                return ot
            if ot != INT:
                ot = self.need_number(e["operand"], ot, "'%s' needs an int operand" % e["op"])
            return INT
        if t == "binary":
            op = e["op"]
            lt, rt = self.value_type(e["left"]), self.value_type(e["right"])
            if op in ("and", "or", "xor"):
                if lt != BOOL:
                    self.need_bool(e["left"], lt, "'%s' needs conditions (bool)" % op)
                if rt != BOOL:
                    self.need_bool(e["right"], rt, "'%s' needs conditions (bool)" % op)
                return BOOL
            if JSON in (lt, rt):
                if op in ("==", "!="):
                    self.json_ok(e["left"])
                    self.json_ok(e["right"])
                    return BOOL
                if op == "+":
                    raise self.err("cannot use '+' on json: json_text(j) gives its text, or "
                                   "convert it, e.g. int(j)", e)
                raise self.err("cannot use '%s' on json: convert it first, e.g. int(j) or float(j)" % op, e)
            r = V.binary_type(op, lt, rt)
            if r is None and self.coerce and BOOL in (lt, rt) and {lt, rt} <= {BOOL, INT, FLOAT}:
                # a truth value used as a number (format 5 code): int(...) it
                for side, st in (("left", lt), ("right", rt)):
                    if st == BOOL:
                        self.wrap_int(e[side])
                return self.typeof(e)
            if r is None:
                hint = ""
                if BOOL in (lt, rt) and {lt, rt} & {INT, FLOAT}:
                    hint = ": a bool is true or false, not a number (int(b) gives 0 or 1)"
                raise self.err("cannot use '%s' on %s and %s%s" % (op, TYPE_NAMES[lt], TYPE_NAMES[rt], hint), e)
            return r[0]
        raise self.err("unknown expression type '%s'" % t, e)

    # -- bool checks (and, with coerce=True, the format-5 -> 6 rewrite of flowscript migrate) ----
    def json_ok(self, e):
        """e's value can be a json value (an int, float, str or bool converts)."""
        t = self.value_type(e)
        if t == TIME:
            raise self.err("a time does not convert to json: write str(t)", e)
        if t != JSON and t not in JSON_SCALARS:
            raise self.err("%s does not convert to json" % TYPE_NAMES[t], e)
        return t

    def fresh(self, e):
        """A json value nothing else refers to (storing it needs no copy)."""
        t = e["type"]
        if t in ("null", "jarr", "jobj"):
            return True
        if t == "index":
            return False
        if self.value_type(e) != JSON:
            return True                      # a scalar
        if t in ("callx", "call"):
            name = e["name"]
            if name in self.funcs or name in self.externs:
                return True                  # results are copied out (copy_out)
            if name == "json":
                return self.value_type(e["args"][0]) != JSON
            return name in ("keys", "json_parse")
        return False

    def local_rooted(self, e):
        """A json value inside a local of this routine (it ends with the call)."""
        e, _keys = self.split_path(e)
        r = self.routine
        return (e["type"] == "name" and e["name"] in r.locals and r.visible(e["name"])
                and e["name"] not in r.loopvars)

    def json_value(self, e, what="value"):
        """e as a json value to be stored: copied unless fresh."""
        self.expr(e, JSON, what)
        if not self.fresh(e):
            self.emit("JCOPY", node=e)

    def need_bool(self, e, t, msg):
        """e (of type t) is used as a condition: an error, or with coerce, 'e != 0'."""
        if self.coerce and t == INT:
            self.wrap_truth(e)
            return BOOL
        hint = ": compare it, e.g. x != 0" if t in (INT, FLOAT) else ""
        raise self.err("%s, not %s%s" % (msg, TYPE_NAMES[t], hint), e)

    def need_number(self, e, t, msg):
        if self.coerce and t == BOOL:
            self.wrap_int(e)
            return INT
        raise self.err("%s, not %s" % (msg, TYPE_NAMES[t]), e)

    def new_id(self):
        self.next_id += 1
        return self.next_id

    def _rewrap(self, e, outer):
        inner = dict(e)
        e.clear()
        e.update(outer(inner))
        self.coerced.append(e)

    def wrap_truth(self, e):
        """e (an int) becomes 'e != 0' in place."""
        self._rewrap(e, lambda inner: {
            "id": self.new_id(), "type": "binary", "op": "!=", "line": inner.get("line", 0),
            "left": inner, "right": {"id": self.new_id(), "type": "num", "value": 0, "text": "0",
                      "line": inner.get("line", 0)}})

    def wrap_int(self, e):
        """e (a bool) becomes 'int(e)' in place (a literal true/false: 1/0)."""
        if e.get("type") == "bool":
            v = 1 if e["value"] else 0
            e.update({"type": "num", "value": v, "text": str(v)})
            self.coerced.append({"type": "callx", "line": e.get("line", 0)})
            return
        self._rewrap(e, lambda inner: {
            "id": self.new_id(), "type": "callx", "name": "int", "line": inner.get("line", 0), "args": [inner]})

    def value_type(self, e):
        t = self.typeof(e)
        if t is VOID:
            raise self.err("'%s' returns nothing, so it has no value" % e.get("name", "?"), e)
        return t

    def expr(self, e, want=None, what="value"):
        """Compile e in value context; convert it to type `want` (int -> float) if given.
        Returns the type of the value left on the stack."""
        t = self.value_type(e)
        if self.coerce and t == BOOL and want in (INT, FLOAT):
            self.wrap_int(e)
            t = INT
        elif self.coerce and t == INT and want == BOOL:
            self.wrap_truth(e)
            t = BOOL
        if want == JSON and t != JSON:
            self.json_ok(e)
        elif want is not None and t != want and not (t == INT and want == FLOAT):
            hint = ""
            if t == JSON:
                hint = ": convert it, e.g. %s(j)" % TYPE_NAMES[want]
            if t == INT and want == BOOL:
                hint = ": compare it, e.g. x != 0"
            elif t == BOOL and want in (INT, FLOAT):
                hint = ": a bool is true or false, not a number (int(b) gives 0 or 1)"
            raise self.err("%s got %s, expected %s%s" % (what, TYPE_NAMES[t], TYPE_NAMES[want], hint), e)
        self.track(e)
        saved = self.cur_node
        self.cur_node = e
        folded = self.try_fold(e)
        if folded is not None:
            t = V.type_of(folded) if want == JSON else t
            if want == FLOAT and V.type_of(folded) == INT:
                folded = float(folded)
                t = FLOAT
            self.mark(e, self.push_const(folded, e))
            self.track_subtree(e)
            self.cur_node = saved
            return t
        self.expr_code(e, t)
        self.cur_node = saved
        if want == FLOAT and t == INT:
            self.promote(e)
            t = FLOAT
        return t

    def promote(self, e):
        self.emit("BUILTIN", 0, e)        # float(int)

    def expr_code(self, e, t):
        et = e["type"]
        if et == "str":
            self.mark(e, self.emit("PUSHS", self.string(e["value"])))
        elif et == "null":
            self.mark(e, self.emit("PUSHN"))
        elif et == "jarr":
            self.mark(e, self.emit("JARR", len(e["items"])))
            for it in e["items"]:
                self.json_value(it)
                self.cur_node = e
                self.emit("JADD")
        elif et == "jobj":
            seen = set()
            self.mark(e, self.emit("JOBJ", len(e["entries"])))
            for en in e["entries"]:
                k = self.try_fold(en["key"])
                if k is not None and V.type_of(k) == STR:
                    if k.b in seen:
                        raise self.err("key %s is given twice" % V.quote(k.b), en["key"])
                    seen.add(k.b)
                self.expr(en["key"])
                self.json_value(en["value"])
                self.cur_node = e
                self.emit("JPUT")
        elif et == "index":
            self.expr(e["obj"])
            self.expr(e["key"])
            self.cur_node = e
            self.mark(e, self.emit("JGET"))
        elif et == "name":
            name = e["name"]
            r = self.routine
            if name in r.locals and r.visible(name):
                pc = self.emit("LOADL", r.locals.index(name))
            else:
                pc = self.emit("LOADG", self.global_index(name, e))
            self.mark(e, pc)
        elif et in ("callx", "call"):
            self.mark(e, self.call(e, e))
        elif et == "unary":
            self.expr(e["operand"])
            op = {"-": "NEG", "~": "BNOT", "not": "NOT"}[e["op"]]
            self.mark(e, self.emit(op))
        elif et == "binary":
            op = e["op"]
            if op in ("and", "or"):
                f, end = Label(), Label()
                self.cjump(e, f, False)
                self.cur_node = e
                self.mark(e, self.emit("PUSHB", 1))
                self.emit("JMP", end)
                self.place(f)
                self.mark(e, self.emit("PUSHB", 0))
                self.place(end)
                self.finish_labels([f, end])
            elif op == "xor":
                self.expr(e["left"])
                self.expr(e["right"])
                self.cur_node = e
                self.mark(e, self.emit("NE"))
            elif JSON in (self.value_type(e["left"]), self.value_type(e["right"])):
                self.expr(e["left"])
                self.expr(e["right"])
                self.cur_node = e
                self.mark(e, self.emit("JEQ"))
                if op == "!=":
                    self.emit("NOT")
            else:
                rt, pl, pr = V.binary_type(op, self.value_type(e["left"]), self.value_type(e["right"]))
                self.expr(e["left"], FLOAT if pl else None)
                self.expr(e["right"], FLOAT if pr else None)
                self.cur_node = e
                self.mark(e, self.emit("CONCAT" if op == "+" and rt == STR else BIN_OPS[op]))
        else:
            raise self.err("unknown expression type '%s'" % et, e)

    def track_subtree(self, e):
        for k in ("left", "right", "operand", "obj", "key"):
            if isinstance(e.get(k), dict):
                self.track(e[k])
                self.track_subtree(e[k])
        for a in (e.get("args") or []) + (e.get("items") or []) + \
                [x for en in e.get("entries") or [] for x in (en["key"], en["value"])]:
            if isinstance(a, dict):
                self.track(a)
                self.track_subtree(a)

    def resolve_builtin(self, name, argtypes, node, quiet=False):
        """-> (builtin id or "identity", param types, return type), None if not a builtin."""
        cands = [(i, b) for i, b in enumerate(V.BUILTINS) if b[0] == name]
        if not cands and name != "json":
            return None
        if len(argtypes) == 1 and (name, argtypes[0]) in V.IDENTITY:
            return "identity", (argtypes[0],), argtypes[0]
        if name == "json" and len(argtypes) == 1 and (argtypes[0] in JSON_SCALARS or argtypes[0] == JSON):
            return "identity", (argtypes[0],), JSON
        if name == "json":
            if quiet:
                return None
            if argtypes == [TIME]:
                raise self.err("a time does not convert to json: write str(t)", node)
            raise self.err("json() takes one value (int, float, str, bool or json)", node)
        exact = [c for c in cands if list(c[1][1]) == list(argtypes)]
        if exact:
            i, b = exact[0]
            return i, b[1], b[2]
        loose = [c for c in cands if len(c[1][1]) == len(argtypes) and all(
            a == p or (a == INT and p == FLOAT) or (p == JSON and a in JSON_SCALARS and name in JSON_WRAPS)
            for a, p in zip(argtypes, c[1][1]))]
        if loose:
            i, b = loose[0]
            return i, b[1], b[2]
        if quiet:
            return None
        if name == "bool":
            raise self.err("there is no bool(): compare instead, e.g. x != 0 (bool(j) converts a json value)", node)
        sigs = ", ".join("%s(%s)" % (name, ", ".join(TYPE_NAMES[p] for p in b[1])) for _i, b in cands)
        raise self.err("no %s() takes (%s); there is %s" % (name, ", ".join(TYPE_NAMES[a] for a in argtypes), sigs), node)

    def call_target(self, e):
        """-> (kind, index, param types, return type) for a call expression/statement."""
        name = e["name"]
        args = e.get("args") or []
        if self.routine is not None and self.routine.kind == "rule":
            if name in self.funcs or name in self.externs:
                raise self.err("a rule can use only parameters, constants and built-in functions, not '%s()'"
                               % name, e)
            if name in V.IMPURE:
                raise self.err("a rule cannot use %s(): it must give the same answer every time" % name, e)
        if name in self.funcs:
            idx, argc, _node, ptypes, ret = self.funcs[name]
            kind = "CALL"
        elif name in self.externs:
            idx, argc, ptypes, ret = self.externs[name]
            kind = "XCALL"
        else:
            hit = self.resolve_builtin(name, [self.value_type(a) for a in args], e)
            if hit is None:
                if name in V.LOG_LEVELS:
                    raise self.err("to log, write %s \"message {value}\" without parentheses" % name, e)
                if name == "bool":
                    raise self.err("bool() converts only json: compare instead, e.g. x != 0", e)
                if name in ("append", "remove"):
                    raise self.err("%s(...) is a statement: it changes a json variable and has no value" % name, e)
                raise self.err("unknown function '%s' (declare host functions with 'extern %s(...)')" % (name, name), e)
            return ("BUILTIN", hit[0], hit[1], hit[2])
        if len(args) != argc:
            raise self.err("'%s' takes %d argument(s), got %d" % (name, argc, len(args)), e)
        return kind, idx, ptypes, ret

    def call(self, e, node):
        kind, idx, ptypes, _ret = self.call_target(e)
        args = e.get("args") or []
        for i, (a, pt) in enumerate(zip(args, ptypes)):
            if pt == JSON and kind == "CALL":
                self.json_value(a, "argument %d of %s() (json):" % (i + 1, e["name"]))
            else:
                self.expr(a, pt, "argument %d of %s() (%s):" % (i + 1, e["name"], TYPE_NAMES[pt]))
        saved = self.cur_node
        self.cur_node = node
        if idx == "identity":
            pc = len(self.code) - 1 if self.code else 0
        else:
            pc = self.emit(kind, idx)
        self.cur_node = saved
        return pc

    def cjump(self, e, label, jump_if):
        """Compile a condition: jump to label if truth(e) == jump_if, else fall through."""
        self.track(e)
        ct = self.value_type(e)
        if ct != BOOL:
            self.need_bool(e, ct, "a condition must be a bool (true or false)")
        t = e["type"]
        folded = self.try_fold(e)
        if folded is not None:
            self.track_subtree(e)
            if bool(folded) == jump_if:
                self.emit("JMP", label, e)
            return
        if t == "unary" and e["op"] == "not":
            self.cjump(e["operand"], label, not jump_if)
            return
        if t == "binary" and e["op"] in ("and", "or"):
            is_and = e["op"] == "and"
            if is_and != jump_if:
                # and/jump-if-false or or/jump-if-true: both operands jump directly
                self.cjump(e["left"], label, jump_if)
                self.cjump(e["right"], label, jump_if)
            else:
                skip = Label()
                self.cjump(e["left"], skip, not jump_if)
                self.cjump(e["right"], label, jump_if)
                self.place(skip)
                self.finish_labels([skip])
            return
        self.expr(e)
        self.emit("JNZ" if jump_if else "JZ", label, e)


def max_node_id(node):
    """The largest node "id" in an AST (new nodes get ids above it)."""
    best = 0
    stack = [node]
    while stack:
        n = stack.pop()
        if isinstance(n, dict):
            if isinstance(n.get("id"), int):
                best = max(best, n["id"])
            stack.extend(n.values())
        elif isinstance(n, list):
            stack.extend(n)
    return best


def compile_ast(ast):
    c = Compiler(ast)
    try:
        prog = c.compile()
    except RecursionError:
        raise FlowError("expression is nested too deeply")
    return prog, c.dbg


def compile_source(src):
    ast = parse(src)
    prog, dbg = compile_ast(ast)
    return ast, prog, dbg
