"""Profiles and decision maps of a recorded run, from the recording alone (nothing is added to
the running VM): replay it step by step and count.

    prof = flowscript.profile(source, recording_bytes)
    prof.handlers["idle.on tick"]      # HandlerStats(runs, instructions, max_instructions, faults)
    prof.decisions                     # [Decision(id, line, text, evaluated, branches)]
    print(prof.report())
    svg = flowscript.to_svg(source, heat=prof.heat)     # the flowchart with hit counts

`flowscript profile app.fs RUN.rec [--svg OUT.svg] [--json]` is the same from the command line.
fsd counts the same per handler live, for every runner (``flowscript ctl profile R``).
A recording comes from ``Machine(record=...)``, ``flowscript run --record``, the C VM's
record sink, ``fsd`` (``flowscript ctl tail R record``) or a device's '#FS:' console lines.
"""

import json
from collections import namedtuple, Counter

from .printer import expr_to_str
from .vm import DISPATCHED, RUNNING, DONE, FAULT

__all__ = ["profile", "Profile", "HandlerStats", "Decision"]

HandlerStats = namedtuple("HandlerStats", "runs instructions max_instructions faults")
Decision = namedtuple("Decision", "id line text evaluated branches")   # branches: [(label, taken)]


class Profile:
    """What a recorded run did, counted.

    handlers:  {"STATE.on EVENT": HandlerStats} per handler (instructions include the functions
               it called)
    routines:  {"func NAME" | "STATE.on EVENT": instructions executed in that routine itself}
    calls:     {function name: calls}
    externs:   {name: calls}
    nodes:     {statement node id: times it ran}
    decisions: [Decision] for every if / elif chain that ran: its conditions as branches
               ("yes" counts per condition, "else"/"no" for the rest)
    steps, budget: the VM steps replayed; the per-handler instruction budget (max_instructions
               against it shows the headroom)
    heat:      for ``to_svg(heat=...)``
    """

    def __init__(self, program):
        self.program = program
        self.handlers = {}
        self.routines = Counter()
        self.calls = Counter()
        self.externs = Counter()
        self.nodes = Counter()
        self.decisions = []
        self.steps = 0
        self.budget = 0
        self.heat = {}

    def to_dict(self):
        return {
            "handlers": {k: v._asdict() for k, v in self.handlers.items()},
            "routines": dict(self.routines), "calls": dict(self.calls), "externs": dict(self.externs),
            "nodes": {str(k): v for k, v in self.nodes.items()},
            "decisions": [{"id": d.id, "line": d.line, "text": d.text, "evaluated": d.evaluated,
                           "branches": [list(b) for b in d.branches]} for d in self.decisions],
            "steps": self.steps, "budget": self.budget,
        }

    def to_json(self):
        return json.dumps(self.to_dict(), indent=1)

    def report(self):
        """A plain-text summary: handlers by cost, extern calls, decisions."""
        out = []
        name = self.program.name or "program"
        out.append("%s: %d steps replayed" % (name, self.steps))
        if self.handlers:
            out.append("")
            out.append("%-32s %8s %12s %8s %8s %6s" % ("handler", "runs", "instructions", "avg", "max", "faults"))
            for k, h in sorted(self.handlers.items(), key=lambda kv: -kv[1].instructions):
                avg = h.instructions / h.runs if h.runs else 0
                out.append("%-32s %8d %12d %8.1f %8d %6d" % (k[:32], h.runs, h.instructions, avg,
                                                            h.max_instructions, h.faults))
            worst = max(h.max_instructions for h in self.handlers.values())
            if self.budget:
                out.append("largest run: %d instructions, %.1f%% of the budget (%d)"
                           % (worst, 100.0 * worst / self.budget, self.budget))
        funcs = {k: v for k, v in self.routines.items() if k.startswith("func ")}
        if funcs:
            out.append("")
            out.append("%-32s %8s %12s" % ("function", "calls", "instructions"))
            for k, v in sorted(funcs.items(), key=lambda kv: -kv[1]):
                out.append("%-32s %8d %12d" % (k[5:][:32], self.calls.get(k[5:], 0), v))
        if self.externs:
            out.append("")
            out.append("extern calls:")
            for k, v in sorted(self.externs.items(), key=lambda kv: -kv[1]):
                out.append("  %-30s %10d" % (k, v))
        if self.decisions:
            out.append("")
            out.append("decisions:")
            for d in self.decisions:
                out.append("  line %d: %s  (%d times)" % (d.line, d.text, d.evaluated))
                for label, n in d.branches:
                    pct = 100.0 * n / d.evaluated if d.evaluated else 0.0
                    out.append("      %-36s %8d  %5.1f%%" % (label[:36], n, pct))
        never = self.never_ran()
        if never:
            out.append("")
            out.append("never ran: " + ", ".join(never))
        return "\n".join(out) + "\n"

    def never_ran(self):
        """The handlers and functions that the run never entered."""
        dbg = self.program.debug_info
        return [("func " + r["name"]) if r["kind"] == "func" else r["name"]
                for r in dbg.routines if r["kind"] in ("func", "handler")
                and self.routines.get(("func " + r["name"]) if r["kind"] == "func" else r["name"], 0) == 0]


def _walk(stmts, fn):
    for s in stmts or []:
        fn(s)
        if s["type"] == "if":
            for b in s["branches"]:
                _walk(b["body"], fn)
            _walk(s.get("else_body"), fn)
        elif s["type"] in ("while", "for"):
            _walk(s["body"], fn)


def _first(body):
    return next((s["id"] for s in body or [] if s["type"] != "comment"), None)


def profile(program, recording, **limits):
    """Replay ``recording`` (bytes: binary frames or '#FS:' text lines) of ``program`` (source or
    a compiled ``Program`` with its source) and count what it did.  Returns a ``Profile``."""
    from .api import compile as _compile
    from .record import Replay
    from .transport import recording_bytes
    if isinstance(program, str):
        program = _compile(program)
    dbg = getattr(program, "debug_info", None)
    if dbg is None or program.ast is None:
        raise ValueError("profile needs the program compiled from source (for the node map)")
    prof = Profile(program)
    routine_name = {}
    for r in dbg.routines:
        routine_name[r["start"]] = ("func " + r["name"]) if r["kind"] == "func" else r["name"]
    starts = sorted(routine_name)
    func_at = {r["start"]: r["name"] for r in dbg.routines if r["kind"] == "func"}

    def routine_of(pc):
        lo, hi, found = 0, len(starts) - 1, None
        while lo <= hi:                                 # the routine starting at or before pc
            mid = (lo + hi) // 2
            if starts[mid] <= pc:
                found = starts[mid]
                lo = mid + 1
            else:
                hi = mid - 1
        return routine_name.get(found)

    runs = {}
    cur = {"name": None, "n": 0}
    stmt_starts = dbg.stmt_starts

    def end_run(faulted):
        name = cur["name"]
        if name is None:
            return
        r, i, mx, f = runs.get(name, (0, 0, 0, 0))
        runs[name] = (r + 1, i + cur["n"], max(mx, cur["n"]), f + (1 if faulted else 0))
        cur["name"], cur["n"] = None, 0

    def on_step(rv):
        prof.steps += 1
        vm = rp.vm
        if rv == DISPATCHED:
            if vm.handler is not None:
                cur["name"], cur["n"] = routine_of(vm.pc), 0
            return
        if rv in (RUNNING, DONE, FAULT):
            pc = vm.cur_pc
            cur["n"] += 1
            prof.routines[routine_of(pc)] += 1
            if pc in func_at:
                prof.calls[func_at[pc]] += 1
            sid = stmt_starts.get(pc)
            if sid is not None:
                prof.nodes[sid] += 1
            if rv != RUNNING:
                end_run(rv == FAULT)

    def on_extern(name, args, result):
        prof.externs[name] += 1

    rp = Replay(program, on_step=on_step, on_extern=on_extern, **limits)
    prof.budget = getattr(rp.vm, "budget", 0)
    if isinstance(recording, (bytes, bytearray)):
        recording = [bytes(recording)]
    for chunk in recording_bytes(recording):
        rp.feed(chunk)
    end_run(False)
    prof.handlers = {k: HandlerStats(*v) for k, v in runs.items()}

    # decisions: an if chain's conditions, from the hits of each branch's first statement
    heat = dict(prof.nodes)

    def decide(s):
        if s["type"] != "if":
            return
        evaluated = prof.nodes.get(s["id"], 0)
        if not evaluated:
            return
        branches, left = [], evaluated
        for i, b in enumerate(s["branches"]):
            first = _first(b["body"])
            last = i + 1 == len(s["branches"])
            if first is not None:
                yes = prof.nodes.get(first, 0)
            elif last and _first(s.get("else_body")) is not None:
                yes = left - prof.nodes.get(_first(s.get("else_body")), 0)
            else:
                yes = None                      # an empty branch with nothing after it to tell
            if yes is None:
                break
            branches.append(("yes: " + expr_to_str(b["cond"]), yes))
            heat["yes:%d:%d" % (s["id"], i)] = yes
            heat["no:%d:%d" % (s["id"], i)] = left - yes
            left -= yes
        else:
            branches.append(("else" if s.get("else_body") else "no", left))
        prof.decisions.append(Decision(s["id"], s.get("line", 0), "if " + expr_to_str(s["branches"][0]["cond"]),
                                       evaluated, branches))

    for it in program.ast["items"]:
        if it["type"] == "func":
            _walk(it["body"], decide)
        elif it["type"] == "state":
            for h in it["handlers"]:
                if h["type"] == "on":
                    _walk(h["body"], decide)
    for r in dbg.routines:                          # handler / function heads: their runs
        if r["kind"] == "handler":
            heat[r["node"]] = prof.handlers.get(r["name"], HandlerStats(0, 0, 0, 0)).runs
        elif r["kind"] == "func":
            heat[r["node"]] = prof.calls.get(r["name"], 0)
    prof.heat = heat
    prof.decisions.sort(key=lambda d: d.line)
    return prof
