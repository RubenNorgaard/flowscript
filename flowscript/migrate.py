"""Rewrite an older FlowScript program for the current language.

    new_source, notes = flowscript.migrate(old_source)

Two steps, each a no-op on a program that doesn't need it:

**0.1 -> 0.2** (``any_state:``), where only states handle events:

* ``on boot`` moves into the initial state;
* every other ``any_state`` handler is copied into each state that has no handler of its own
  for that event (in 0.1 a state's own handler replaced the shared one);
* a program without states gets a single ``state main:`` holding the handlers;
* comments directly in ``any_state`` go above the initial state.

Timers are worth a look afterwards: in 0.2 every timer belongs to the state that started it
and stops when that state is left, while timers started by ``any_state`` handlers used to
keep running across states.

**int truth values -> bool** (0.10, SPEC 3): conditions are bools now, so

* an int variable that only ever holds a truth value (``true``/``false``, 0/1, a comparison
  or logic) and is only used as one (in conditions, ``and``/``or``/``xor``/``not``, compared
  with 0/1 or another truth value, assigned to another such variable, shown in a log)
  becomes ``bool``: ``int busy = 0`` -> ``bool busy = false``, ``busy = 1`` ->
  ``busy = true``, ``if busy == 0:`` -> ``if not busy:``.  Values are followed through
  functions: a function's parameter or result that only passes truth values becomes bool
  too.  Program parameters, handler parameters and extern/event signatures are left
  alone: the host sees those;
* any other int used as a condition is compared: ``if count:`` -> ``if count != 0:``;
* a truth value used as a number becomes ``int(...)``: ``n = n + (a > b)`` ->
  ``n = n + int(a > b)``.

The program does exactly what it did (a log line shows ``true`` where it showed ``1`` for a
variable that became a bool).  ``notes`` says what changed and what to look at.  The result is
in the canonical format; it compiles.
"""

import copy

from .compiler import Compiler, max_node_id
from .parser import parse
from .printer import Printer, to_source

__all__ = ["migrate"]

CMP = ("==", "!=", "<", "<=", ">", ">=")
LOGIC = ("and", "or", "xor")


def migrate(source):
    """Older FlowScript source -> (current source, [notes])."""
    ast = parse(source, legacy=True)
    notes = _any_state(ast)
    restructured = any(i["type"] == "any_state" for i in parse(source, legacy=True)["items"])
    before = copy.deepcopy(ast)
    notes += _bools(ast)
    if not notes and not restructured:
        return source, []                       # nothing to do: the source as it was
    if not restructured:
        patched = _patch(source, before, ast)
        if patched is not None:
            return patched, notes
    return to_source(ast), notes


def _split_comment(line):
    """line -> (code, trailing comment with the spaces before it)."""
    quote = False
    i = 0
    while i < len(line):
        c = line[i]
        if quote and c == "\\":
            i += 2
            continue
        if c == '"':
            quote = not quote
        elif c == "#" and not quote:
            code = line[:i].rstrip()
            return code, line[len(code):]
        i += 1
    return line.rstrip(), ""


def _patch(source, before, after):
    """Only the lines the bool step changed are rewritten (in the canonical format, with
    their indentation and comments kept); everything else stays as written.  None if the
    lines can't be matched up (then the whole program is printed)."""
    a, b = Printer(), Printer()
    a.program(before)
    b.program(after)
    if len(a.lines) != len(b.lines) or a.tags != b.tags:
        return None
    src = source.split("\n")
    done = set()
    for old, new, tag in zip(a.lines, b.lines, a.tags):
        if old == new:
            continue
        if not tag or tag > len(src) or tag in done:
            return None
        done.add(tag)
        line = src[tag - 1]
        code, comment = _split_comment(line)
        if not code.strip() or _split_comment(old)[0].strip().split()[0] != code.strip().split()[0]:
            return None                         # not the line it seemed to be
        src[tag - 1] = line[:len(line) - len(line.lstrip())] + new.strip() + comment
    return "\n".join(src)


# ---- 0.1 -> 0.2: any_state ----------------------------------------------------------------
def _starts(stmts, acc):
    for s in stmts or []:
        if s["type"] == "start":
            acc.append(s)
        for key in ("body", "else_body"):
            _starts(s.get(key), acc)
        for br in s.get("branches") or []:
            _starts(br["body"], acc)
    return acc


def _any_state(ast):
    items = ast["items"]
    anys = [i for i in items if i["type"] == "any_state"]
    if not anys:
        return []
    if len(anys) > 1:
        raise ValueError("more than one any_state block (0.1 allowed only one)")
    a = anys[0]
    pos = items.index(a)
    states = [i for i in items if i["type"] == "state"]
    handlers = [h for h in a["handlers"] if h["type"] == "on"]
    loose = [h for h in a["handlers"] if h["type"] == "comment"]
    notes = []
    for h in handlers:
        for st in _starts(h["body"], []):
            notes.append("line %d: timer '%s' was started in any_state's 'on %s' and kept running across "
                         "states; it now stops when its state is left. To keep a periodic timer running, "
                         "start it with the same period in every state's 'on enter'."
                         % (st.get("line", 0), st["timer"], h["event"]))
    if not states:
        main = {"id": a["id"], "type": "state", "line": a["line"], "name": "main", "vars": [],
                "handlers": a["handlers"]}
        if a.get("note"):
            main["note"] = a["note"]
        items[pos] = main
        return notes
    initial = next((s for s in states if s.get("initial")), states[0])
    del items[pos]
    for h in handlers:
        if h["event"] == "boot":
            initial["handlers"].insert(0, copy.deepcopy(h))
            continue
        got = [s["name"] for s in states
               if not any(x["type"] == "on" and x["event"] == h["event"] for x in s["handlers"])]
        for s in states:
            if s["name"] in got:
                s["handlers"].append(copy.deepcopy(h))
        if len(got) > 1:
            notes.append("line %d: any_state's 'on %s' is now in %s; consider moving its body into a "
                         "func the states call" % (h.get("line", 0), h["event"], ", ".join(got)))
    if loose or a.get("note"):
        text = "\n".join(([a["note"]] if a.get("note") else []) + [c["text"] for c in loose])
        initial["note"] = text + ("\n" + initial["note"] if initial.get("note") else "")
    return notes


# ---- int truth values -> bool ---------------------------------------------------------------
#
# Every int that can hold a truth value is a *symbol*: a global or state variable, a local,
# a function parameter ("p", func, i) or a function result ("r", func, i).  Values are
# followed from symbol to symbol through declarations, assignments, call arguments, returns
# and multi-result assignments; a symbol becomes bool when every value that reaches it is a
# truth value and every use of it takes one, and its group (the symbols values pass between)
# is read as a truth value somewhere.  Handler parameters, program parameters, constants and
# what an extern or event takes stay as they are: the host sees those.

def _stmts(stmts):
    """Every statement, nested ones too."""
    for s in stmts or []:
        yield s
        for br in s.get("branches") or []:
            yield from _stmts(br["body"])
        yield from _stmts(s.get("body") if s["type"] != "if" else None)
        yield from _stmts(s.get("else_body"))


def _is01(e):
    return e["type"] == "num" and not isinstance(e["value"], float) and e["value"] in (0, 1)


def _bool_lit(e):
    """0/1 (or true/false) -> a bool literal node, in place."""
    if _is01(e):
        v = e["value"] == 1
        e.pop("text", None)
        e["type"], e["value"] = "bool", v


def _rtypes(f):
    return [t.strip() for t in (f.get("returns") or "").split(",") if t.strip()]


class _Flow:
    """The symbols of a program and how values pass between them."""

    def __init__(self, ast):
        self.funcs = {it["name"]: it for it in ast["items"] if it["type"] == "func"}
        self.types = {}         # symbol -> declared type
        self.decls = {}         # symbol -> declaration nodes (variables)
        self.key = {}           # id(name/callx node) -> its symbol (None: not one)
        self.inflow = []        # (symbol, expression): the value reaches the symbol
        self.uses = []          # (symbol, context) for every read of a symbol
        self.links = []         # (symbol or None, symbol): must have one type (multi-result assignment)
        glob = {}
        for it in ast["items"]:
            if it["type"] == "var":
                self._declare(("g", it["name"]), it, glob)
        for name, f in self.funcs.items():
            for i, t in enumerate(_rtypes(f)):
                self.types[("r", name, i)] = t
            for i, t in enumerate(f.get("ptypes") or []):
                self.types[("p", name, i)] = t or "int"
        for it in ast["items"]:
            if it["type"] == "require":
                self.expr(it["cond"], "truth", glob)
            elif it["type"] == "var" and it.get("value") is not None:
                self.flow(("g", it["name"]), it["value"], glob)
            elif it["type"] in ("const", "param"):
                for k in ("value", "lo", "hi"):
                    if it.get(k) is not None:
                        self.expr(it[k], "other", glob)
            elif it["type"] == "func":
                scope = {p: ("p", it["name"], i) for i, p in enumerate(it.get("params") or [])}
                self.body(it["body"], scope, ("f", it["name"]), it["name"])
            elif it["type"] == "state":
                sv = dict(glob)
                for v in it.get("vars") or []:
                    if v["type"] == "var":
                        self._declare(("s", it["name"], v["name"]), v, sv)
                        if v.get("value") is not None:
                            self.flow(("s", it["name"], v["name"]), v["value"], glob)
                for i, h in enumerate(it["handlers"]):
                    if h["type"] == "on":
                        scope = dict(sv)
                        scope.update({p: None for p in h.get("params") or []})   # the host's
                        self.body(h["body"], scope, ("h", it["name"], i), None)

    def _declare(self, sym, node, scope):
        self.types[sym] = node.get("vtype") or "int"
        self.decls.setdefault(sym, []).append(node)
        scope[node["name"]] = sym

    def body(self, stmts, scope, where, func):
        scope = dict(scope)
        for s in _stmts(stmts):
            if s["type"] == "local":
                self._declare(("l", where, s["name"]), s, scope)
        for s in _stmts(stmts):
            t = s["type"]
            if t == "local":
                if s.get("value") is not None:
                    self.flow(scope[s["name"]], s["value"], scope)
            elif t == "assign":
                self.flow(scope.get(s["target"]), s["value"], scope)
            elif t == "massign":
                v = s["value"]
                if v.get("type") == "callx" and v["name"] in self.funcs:
                    self.args(v, scope)
                    for i, target in enumerate(s["targets"]):
                        self.links.append((scope.get(target), ("r", v["name"], i)))
                else:
                    self.expr(v, "other", scope)
            elif t == "if":
                for br in s["branches"]:
                    self.expr(br["cond"], "truth", scope)
            elif t == "while":
                self.expr(s["cond"], "truth", scope)
            elif t == "log":
                for a in s.get("args") or []:
                    self.expr(a, "log", scope)
            elif t == "call":
                self.args(s, scope)
            elif t == "emit":
                for a in s.get("args") or []:
                    self.expr(a, "other", scope)
            elif t == "return":
                vals = s.get("values") or ([s["value"]] if s.get("value") is not None else [])
                for i, v in enumerate(vals):
                    self.flow(("r", func, i) if func else None, v, scope)
            elif t == "start" and s.get("ms") is not None:
                self.expr(s["ms"], "other", scope)

    def flow(self, sym, e, scope):
        self.inflow.append((sym, e))
        if e["type"] in ("name", "callx"):
            self.expr(e, ("set", sym), scope)
        else:
            self.expr(e, "other", scope)

    def args(self, call, scope):
        name, args = call["name"], call.get("args") or []
        if name in self.funcs:
            for i, a in enumerate(args):
                self.flow(("p", name, i), a, scope)
        else:
            # int(x) and str(x) take a bool as well as an int
            ctx = "log" if name in ("int", "str") and len(args) == 1 else "other"
            for a in args:
                self.expr(a, ctx, scope)

    def expr(self, e, ctx, scope):
        t = e.get("type")
        if t == "name":
            sym = scope.get(e["name"])
            self.key[id(e)] = sym
            self.uses.append((sym, ctx))
        elif t == "callx":
            sym = ("r", e["name"], 0) if e["name"] in self.funcs else None
            self.key[id(e)] = sym
            self.uses.append((sym, ctx))
            self.args(e, scope)
        elif t == "unary":
            self.expr(e["operand"], "truth" if e["op"] == "not" else "other", scope)
        elif t == "binary":
            op = e["op"]
            if op in LOGIC:
                self.expr(e["left"], "truth", scope)
                self.expr(e["right"], "truth", scope)
            elif op in ("==", "!="):
                for a, b in ((e["left"], e["right"]), (e["right"], e["left"])):
                    self.expr(a, "eq01" if _is01(b) else ("eqtruth", b), scope)
            else:
                self.expr(e["left"], "other", scope)
                self.expr(e["right"], "other", scope)

    def truthy(self, e, cands):
        """Is e a truth value once the candidates are bools?  0 and 1 count (they become
        false and true where a candidate is set)."""
        t = e["type"]
        if t == "bool" or _is01(e):
            return True
        if t in ("name", "callx"):
            return self.key.get(id(e)) in cands
        if t == "unary":
            return e["op"] == "not"
        if t == "binary":
            return e["op"] in CMP or e["op"] in LOGIC
        return False

    def solve(self):
        cands = {s for s, t in self.types.items() if t == "int"}
        while True:
            bad = set()
            for sym, e in self.inflow:
                if sym in cands and not self.truthy(e, cands):
                    bad.add(sym)
            parent = {}

            def find(x):
                while parent.get(x, x) != x:
                    x = parent[x]
                return x

            def join(a, b):
                if a in cands and b in cands:
                    parent[find(a)] = find(b)

            read = set()
            for sym, ctx in self.uses:
                if sym not in cands:
                    continue
                if isinstance(ctx, tuple) and ctx[0] == "set":
                    ok = ctx[1] in cands
                    join(sym, ctx[1])
                elif isinstance(ctx, tuple):                        # == / != another value
                    ok = self.truthy(ctx[1], cands) and not _is01(ctx[1])
                    read.add(sym)
                else:
                    ok = ctx in ("truth", "log", "eq01")
                    if ctx != "log":
                        read.add(sym)
                if not ok:
                    bad.add(sym)
            for a, b in self.links:
                if (a in cands) != (b in cands):
                    bad.update(x for x in (a, b) if x is not None)
                else:
                    join(a, b)
            read = {find(x) for x in read}
            bad |= {s for s in cands if find(s) not in read}    # never read as a truth value
            if not bad & cands:
                return cands
            cands -= bad


def _bools(ast):
    fl = _Flow(ast)
    cands = fl.solve()
    notes = []
    for sym in sorted(cands, key=str):
        if sym[0] == "p":
            f = fl.funcs[sym[1]]
            f["ptypes"][sym[2]] = "bool"
            notes.append("line %d: %s() takes only true/false for '%s': it is a bool now"
                         % (f.get("line", 0), sym[1], f["params"][sym[2]]))
        elif sym[0] == "r":
            f = fl.funcs[sym[1]]
            rt = _rtypes(f)
            rt[sym[2]] = "bool"
            f["returns"] = ", ".join(rt)
            notes.append("line %d: %s() returns only true/false%s: it returns bool now"
                         % (f.get("line", 0), sym[1], "" if len(rt) == 1 else " as result %d" % (sym[2] + 1)))
        else:
            for d in fl.decls[sym]:
                d["vtype"] = "bool"
            notes.append("line %s: '%s' holds only true/false: it is a bool now"
                         % (", ".join(str(d.get("line", 0)) for d in fl.decls[sym]), sym[-1]))
    for sym, e in fl.inflow:
        if sym in cands:
            _bool_lit(e)
    _fold_eq01(ast, {k for k, sym in fl.key.items() if sym in cands})
    # coerce what is left: int conditions get '!= 0', truth values used as numbers 'int(...)'
    c = Compiler(ast, coerce=True)
    c.next_id = max(c.next_id, max_node_id(ast))
    c.compile()
    conds = sorted({n.get("line", 0) for n in c.coerced if n["type"] == "binary"})
    ints = sorted({n.get("line", 0) for n in c.coerced if n["type"] == "callx"})
    if conds:
        notes.append("line%s %s: an int used as a condition is compared now (x != 0)"
                     % ("s" if len(conds) > 1 else "", ", ".join(map(str, conds))))
    if ints:
        notes.append("line%s %s: a truth value used as a number is int(...) now"
                     % ("s" if len(ints) > 1 else "", ", ".join(map(str, ints))))
    return notes


def _fold_eq01(node, bools):
    """'b == 1' / 'b != 0' -> 'b', 'b == 0' / 'b != 1' -> 'not b' where b became a bool
    (bools: the ids of those name and call nodes)."""
    if isinstance(node, list):
        for n in node:
            _fold_eq01(n, bools)
        return
    if not isinstance(node, dict):
        return
    for v in list(node.values()):
        _fold_eq01(v, bools)
    if node.get("type") == "binary" and node["op"] in ("==", "!="):
        for a, b in ((node["left"], node["right"]), (node["right"], node["left"])):
            if id(a) in bools and _is01(b):
                keep = (node["op"] == "==") == (b["value"] == 1)
                line, ident = node.get("line", 0), node["id"]
                node.clear()
                if keep:
                    node.update(a)
                    node["id"] = ident
                else:
                    node.update({"id": ident, "type": "unary", "line": line, "op": "not", "operand": a})
                return
