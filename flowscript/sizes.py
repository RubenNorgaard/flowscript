"""Size report: where the bytes of a compiled program go, and how much RAM the C VM needs.

Three separate budgets matter on a device:

* the **image** (.fsb) – the C VM uses it in place (never copied), so it lives wherever the
  host keeps the download, typically flash;
* the **RAM** of the ``fs_vm`` struct – fixed by the ``FS_*`` macros the firmware is built
  with, so the report computes the smallest settings this program can run with;
* the **C interpreter code** (flowscript.c) – fixed, independent of the program.
"""

from .bytecode import Program, decode, BUILTIN_EVENTS, features, FEATURES, FLAG_STR, FLAG_JSON
from .values import BUILTINS, template_args

# C VM defaults (c/flowscript.h)
DEFAULTS = {
    "FS_STACK_SIZE": 64, "FS_MAX_FRAMES": 16, "FS_QUEUE_SIZE": 16, "FS_MAX_EXTERNS": 64,
    "FS_MAX_GLOBALS": 256, "FS_MAX_TIMERS": 16, "FS_MAX_EVENT_ARGS": 8,
    "FS_MEM_BYTES": 1152, "FS_MAX_PARAMS": 16,
}
SWITCHES = ("FS_NO_FLOAT", "FS_NO_TIME", "FS_NO_STR", "FS_NO_TEXT", "FS_NO_JSON")   # c/flowscript.h switches
# VM code + constants in bytes kept by a Cortex-M4 link (clang -Os, --gc-sections; the host
# does not call fs_format/fs_parse_*), by the switches that are set.  Measured with
# c/codesize.py.  Builds with floats also link soft-float and libm routines.  Monitor mode
# (fs_set_observe_sink, SPEC 10.5) adds about 2.9 KB when the host uses it (codesize.py --observe).
# Parameter changes (fs_set_params, fs_param_*, SPEC 4.5) add about 1.9 KB when the host
# calls them (codesize.py --params).
VM_CODE_BYTES = {
    (): 36370,
    ('FS_NO_FLOAT',): 20692,
    ('FS_NO_TIME',): 32994,
    ('FS_NO_STR',): 19534,
    ('FS_NO_TEXT',): 34798,
    ('FS_NO_JSON',): 23314,
    ('FS_NO_RECORD',): 32424,
    ('FS_NO_FLOAT', 'FS_NO_TIME'): 16116,
    ('FS_NO_FLOAT', 'FS_NO_STR'): 17816,
    ('FS_NO_FLOAT', 'FS_NO_TEXT'): 19144,
    ('FS_NO_FLOAT', 'FS_NO_JSON'): 20692,
    ('FS_NO_FLOAT', 'FS_NO_RECORD'): 17620,
    ('FS_NO_TIME', 'FS_NO_STR'): 16714,
    ('FS_NO_TIME', 'FS_NO_TEXT'): 32908,
    ('FS_NO_TIME', 'FS_NO_JSON'): 19926,
    ('FS_NO_TIME', 'FS_NO_RECORD'): 29166,
    ('FS_NO_STR', 'FS_NO_TEXT'): 17492,
    ('FS_NO_STR', 'FS_NO_JSON'): 19534,
    ('FS_NO_STR', 'FS_NO_RECORD'): 16500,
    ('FS_NO_TEXT', 'FS_NO_JSON'): 20104,
    ('FS_NO_TEXT', 'FS_NO_RECORD'): 30836,
    ('FS_NO_JSON', 'FS_NO_RECORD'): 20270,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_STR'): 13620,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_TEXT'): 16116,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_JSON'): 16116,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_RECORD'): 13274,
    ('FS_NO_FLOAT', 'FS_NO_STR', 'FS_NO_TEXT'): 16686,
    ('FS_NO_FLOAT', 'FS_NO_STR', 'FS_NO_JSON'): 17816,
    ('FS_NO_FLOAT', 'FS_NO_STR', 'FS_NO_RECORD'): 14838,
    ('FS_NO_FLOAT', 'FS_NO_TEXT', 'FS_NO_JSON'): 19144,
    ('FS_NO_FLOAT', 'FS_NO_TEXT', 'FS_NO_RECORD'): 16076,
    ('FS_NO_FLOAT', 'FS_NO_JSON', 'FS_NO_RECORD'): 17620,
    ('FS_NO_TIME', 'FS_NO_STR', 'FS_NO_TEXT'): 15800,
    ('FS_NO_TIME', 'FS_NO_STR', 'FS_NO_JSON'): 16714,
    ('FS_NO_TIME', 'FS_NO_STR', 'FS_NO_RECORD'): 13562,
    ('FS_NO_TIME', 'FS_NO_TEXT', 'FS_NO_JSON'): 18204,
    ('FS_NO_TIME', 'FS_NO_TEXT', 'FS_NO_RECORD'): 29102,
    ('FS_NO_TIME', 'FS_NO_JSON', 'FS_NO_RECORD'): 17060,
    ('FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_JSON'): 17492,
    ('FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_RECORD'): 14458,
    ('FS_NO_STR', 'FS_NO_JSON', 'FS_NO_RECORD'): 16500,
    ('FS_NO_TEXT', 'FS_NO_JSON', 'FS_NO_RECORD'): 17012,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_STR', 'FS_NO_TEXT'): 13620,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_STR', 'FS_NO_JSON'): 13620,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_STR', 'FS_NO_RECORD'): 11110,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_TEXT', 'FS_NO_JSON'): 16116,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_TEXT', 'FS_NO_RECORD'): 13274,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_JSON', 'FS_NO_RECORD'): 13274,
    ('FS_NO_FLOAT', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_JSON'): 16686,
    ('FS_NO_FLOAT', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_RECORD'): 13708,
    ('FS_NO_FLOAT', 'FS_NO_STR', 'FS_NO_JSON', 'FS_NO_RECORD'): 14838,
    ('FS_NO_FLOAT', 'FS_NO_TEXT', 'FS_NO_JSON', 'FS_NO_RECORD'): 16076,
    ('FS_NO_TIME', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_JSON'): 15800,
    ('FS_NO_TIME', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_RECORD'): 12648,
    ('FS_NO_TIME', 'FS_NO_STR', 'FS_NO_JSON', 'FS_NO_RECORD'): 13562,
    ('FS_NO_TIME', 'FS_NO_TEXT', 'FS_NO_JSON', 'FS_NO_RECORD'): 15338,
    ('FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_JSON', 'FS_NO_RECORD'): 14458,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_JSON'): 13620,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_RECORD'): 11110,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_STR', 'FS_NO_JSON', 'FS_NO_RECORD'): 11110,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_TEXT', 'FS_NO_JSON', 'FS_NO_RECORD'): 13274,
    ('FS_NO_FLOAT', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_JSON', 'FS_NO_RECORD'): 13708,
    ('FS_NO_TIME', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_JSON', 'FS_NO_RECORD'): 12648,
    ('FS_NO_FLOAT', 'FS_NO_TIME', 'FS_NO_STR', 'FS_NO_TEXT', 'FS_NO_JSON', 'FS_NO_RECORD'): 11110,
}


def cell_layout(cfg):
    """(sizeof, alignof) of fs_cell, the payload the VM stores (its type tag is a separate byte)."""
    if not cfg.get("FS_NO_FLOAT") or not cfg.get("FS_NO_TIME"):
        return (8, 8)                                    # double f / int64 t
    return (4, 4)                                        # int32 i, s


def stored_value_bytes(cfg):
    """RAM per value held by the VM (globals, stack, queued event arguments): cell + tag."""
    return cell_layout(cfg)[0] + 1


def queue_entry_layout(cfg):
    n = cfg["FS_MAX_EVENT_ARGS"]
    csize, calign = cell_layout(cfg)
    return _layout([(csize * n, calign), (2, 2), (n, 1)])   # args, event, types


def vm_code_bytes(cfg, record=True):
    """Code kept by a device link with these switches; record=False adds FS_NO_RECORD."""
    key = tuple(k for k in SWITCHES if cfg.get(k)) + (() if record else ("FS_NO_RECORD",))
    return VM_CODE_BYTES[key]

# net stack effect of instructions that just fall through (CALL/XCALL/EMIT/RET handled apart)
_EFFECT = {
    "NOP": 0, "PUSH": 1, "PUSH8": 1, "PUSHS": 1, "PUSHF": 1, "PUSHT": 1, "PUSHB": 1, "POP": -1, "DUP": 1,
    "LOADG": 1, "STOREG": -1, "LOADL": 1, "STOREL": -1,
    "NEG": 0, "BNOT": 0, "NOT": 0, "BOOL": 0, "TSTART": -1, "TEVERY": -1, "TSTOP": 0,
    "JMP": 0, "JZ": -1, "JNZ": -1,
    # json: a literal pushes its container, JADD/JPUT fill it; JNEXT pushes the next item
    "PUSHN": 1, "JARR": 1, "JOBJ": 1, "JADD": -1, "JPUT": -2, "JGET": -1, "JCOPY": 0, "JEQ": -1,
    "JNEXT": 1,
}
for _op in ("ADD", "CONCAT", "SUB", "MUL", "DIV", "MOD", "BAND", "BOR", "BXOR", "SHL", "SHR",
            "EQ", "NE", "LT", "LE", "GT", "GE"):
    _EFFECT[_op] = -1


# ---------------------------------------------------------------------------------------
# C struct layout (mirrors struct fs_vm in c/flowscript.h)

def _layout(fields):
    """fields: (size, align) in declaration order -> (sizeof, alignof) with C padding."""
    off = 0
    max_align = 1
    for size, align in fields:
        off = (off + align - 1) // align * align
        off += size
        max_align = max(max_align, align)
    return (off + max_align - 1) // max_align * max_align, max_align


def fs_vm_size(cfg, ptr=4):
    """sizeof(fs_vm) for the given FS_* settings; ptr = pointer size (4 on Cortex-M)."""
    P = (ptr, ptr)
    i32 = (4, 4)
    u16 = (2, 2)
    u8 = (1, 1)
    csize, calign = cell_layout(cfg)
    qentry, qalign = queue_entry_layout(cfg)
    timer, talign = _layout([u8, u8, (2, 2), i32, (8, 8)])
    fields = [P, P] + [P] * 11 + [i32, i32] + [u16] * 13 + [u8] * 4     # ..., prog_version, loaded..json
    fields += [(ptr * cfg["FS_MAX_EXTERNS"], ptr), P, P, P, P]      # bound, on_emit/fault/timer/log
    fields += [] if cfg.get("FS_NO_RECORD") else [P, P, P]           # on_record, on_observe, obs_ops
    fields += [] if cfg.get("FS_NO_TIME") else [P]               # clock
    fields += [P]                                                # user
    fields += [(csize * cfg["FS_MAX_GLOBALS"], calign), (csize * cfg["FS_STACK_SIZE"], calign), i32,
               (8 * cfg["FS_MAX_FRAMES"], 4)]
    fields += [i32] * 7 + [u8, u8] + [i32] * 4                       # ..., chain
    fields += [u8, u8, i32, (csize, calign), u8, u16,                  # started .. n_keep
               (csize * cfg["FS_MAX_PARAMS"], calign), (cfg["FS_MAX_PARAMS"], 1)]   # keep, keep_t
    fields += [] if cfg.get("FS_NO_RECORD") else [i32]               # rec_steps
    fields += [(qentry * cfg["FS_QUEUE_SIZE"], qalign), i32, i32,
               (timer * cfg["FS_MAX_TIMERS"], talign),
               (cfg["FS_MAX_GLOBALS"], 1), (cfg["FS_STACK_SIZE"], 1)]     # gtypes, stypes
    fields += [] if cfg.get("FS_NO_RECORD") else [((cfg["FS_MAX_GLOBALS"] + 7) // 8, 1)]   # obs_dirty
    if not cfg.get("FS_NO_STR"):
        fields += [i32, (cfg["FS_MEM_BYTES"] // 4 * 4, 4)]           # str_top, strmem
    return _layout(fields)[0]


def makes_strings(prog):
    """Can this program create run-time strings (so it needs string memory)?
    Yes if it joins strings (CONCAT), calls str() / substr(), has an extern returning
    a str or an event with a str parameter (the host's strings are copied in)."""
    return bool(features(prog) & FLAG_STR)


def _pcs(prog):
    pc = 0
    while pc < len(prog.code):
        yield pc
        pc += decode(prog.code, pc)[2]


# ---------------------------------------------------------------------------------------
# bytecode analysis

def _routines(prog):
    """[(kind, name, argc, nlocals, start, end)] in code order."""
    out = []
    for name, argc, nlocals, off in prog.funcs:
        out.append(("func", name, argc, nlocals, off))
    for st, ev, argc, nlocals, off in prog.handlers:
        evn = prog.events[ev][0]
        name = ("on %s" % evn) if st is None else ("%s: on %s" % (prog.states[st], evn))
        out.append(("handler", name, argc, nlocals, off))
    if getattr(prog, "check", None) is not None:      # the rules' check routine runs like a handler
        out.append(("handler", "check (rules)", 0, 0, prog.check))
    out.sort(key=lambda r: r[4])
    res = []
    for i, r in enumerate(out):
        end = out[i + 1][4] if i + 1 < len(out) else len(prog.code)
        res.append(r + (max(end, r[4]),))
    return res


def _func_results(prog):
    """Values each function leaves on its caller's stack: n for RETN n, else 1 (RET0 pushes 0)."""
    starts = sorted({f[3] for f in prog.funcs} | {h[4] for h in prog.handlers} | {len(prog.code)}
                    | ({prog.check} if prog.check is not None else set()))
    out = []
    for f in prog.funcs:
        end = next((x for x in starts if x > f[3]), len(prog.code))
        n, pc = 1, f[3]
        while pc < end:
            name, arg, size = decode(prog.code, pc)
            if name == "RETN":
                n = arg
                break
            pc += size
        out.append(n)
    return out


def _local_peak(prog, start, nlocals, results=None):
    """Walk one routine. Returns (peak depth relative to its base, call sites).

    call sites: [(depth_before_call, func_index)].
    """
    code = prog.code
    seen = {}
    work = [(start, nlocals)]
    peak = nlocals
    calls = []
    while work:
        pc, d = work.pop()
        while 0 <= pc < len(code):
            if seen.get(pc, -1) >= d:
                break
            seen[pc] = d
            name, arg, size = decode(code, pc)
            npc = pc + size
            if name in ("RET", "RET0", "RETN", "GOTO", "???"):
                break
            if name == "CALL":
                if arg >= len(prog.funcs):
                    break
                calls.append((d, arg))
                d = d - prog.funcs[arg][1] + (results[arg] if results else 1)
            elif name == "XCALL":
                if arg >= len(prog.externs):
                    break
                d = d - prog.externs[arg][1] + 1
            elif name == "BUILTIN":
                if arg >= len(BUILTINS):
                    break
                d = d - len(BUILTINS[arg][1]) + 1
            elif name == "EMIT":
                if arg >= len(prog.events):
                    break
                d -= prog.events[arg][1]
            elif name in ("LOGD", "LOGI", "LOGW", "LOGE"):
                if arg >= len(prog.strings):
                    break
                d -= template_args(prog.strings[arg])
            elif name[:4] in ("JSET", "JAPP", "JREM"):     # (variable, number of keys)
                d -= arg[1] + (0 if name.startswith("JREM") else 1)
            elif name == "JNEXT":                         # (slot, end): at the end, nothing pushed
                work.append((arg[1], d))
                d += 1
            else:
                d += _EFFECT.get(name, 0)
            peak = max(peak, d)
            if name in ("JZ", "JNZ"):
                work.append((arg, d))
            elif name == "JMP":
                npc = arg
            pc = npc
    return peak, calls


def stack_analysis(prog):
    """Worst-case stack slots and call frames per routine (None = unbounded: recursion)."""
    funcs = {}
    results = _func_results(prog)
    for i, (name, argc, nlocals, off) in enumerate(prog.funcs):
        funcs[i] = _local_peak(prog, off, nlocals, results)
    memo = {}

    def total(i, path=()):
        """(stack peak relative to the func's base, frames incl. its own) or None."""
        if i in path:
            return None
        if i in memo:
            return memo[i]
        peak, calls = funcs[i]
        frames = 1
        for d, callee in calls:
            t = total(callee, path + (i,))
            if t is None:
                memo[i] = None
                return None
            peak = max(peak, d - prog.funcs[callee][1] + t[0])
            frames = max(frames, 1 + t[1])
        memo[i] = (peak, frames)
        return memo[i]

    result = []
    for kind, name, argc, nlocals, start, end in _routines(prog):
        if kind == "func":
            idx = [i for i, f in enumerate(prog.funcs) if f[3] == start and f[0] == name][0]
            t = total(idx)
        else:
            peak, calls = _local_peak(prog, start, nlocals, results)
            frames = 1
            t = (peak, frames)
            for d, callee in calls:
                c = total(callee)
                if c is None:
                    t = None
                    break
                t = (max(t[0], d - prog.funcs[callee][1] + c[0]), max(t[1], 1 + c[1]))
        result.append({"kind": kind, "name": name, "stack": t[0] if t else None,
                       "frames": t[1] if t else None})
    return result


def _usage(prog):
    used = {"XCALL": set(), "CALL": set(), "GOTO": set(), "EMIT": set(), "PUSHS": set(),
            "LOADG": set(), "STOREG": set(), "TIMER": set()}
    pc = 0
    while pc < len(prog.code):
        name, arg, size = decode(prog.code, pc)
        if name in used:
            used[name].add(arg)
        elif name in ("TSTART", "TEVERY"):
            used["TIMER"].add(arg)
        pc += size
    return used


# ---------------------------------------------------------------------------------------

def _sbytes(s):
    return 2 + len(s.encode("utf-8", "surrogateescape")) + 1


def size_report(prog, debug=False, image=None):
    """Everything as a JSON-ready dict (used by the CLI and the debugger).

    image: the original .fsb bytes when reporting on an existing file (prog loaded from it).
    """
    if image is not None:
        debug = bool(Program.from_bytes(image).lines) or debug
    else:
        image = prog.to_bytes(debug=debug)
    full = Program.from_bytes(image)          # string table as it is really written
    strings = full.strings

    sections = [("header", 40, "magic, version, counts, check routine")]
    sections.append(("strings", sum(_sbytes(s) for s in strings),
                     "%d strings (2-byte length + text + NUL each)" % len(strings)))
    sections.append(("globals", 9 * len(prog.globals), "%d initial values x 9 (type + 8 bytes)" % len(prog.globals)))
    if prog.param_info:
        sections.append(("params", 24 * len(prog.param_info),
                         "%d x 24 (name, help, flags, range)" % len(prog.param_info)))
    if prog.rules:
        sections.append(("rules", 2 * len(prog.rules), "%d x 2 (message)" % len(prog.rules)))
    xs = 12 if getattr(prog, "format", 6) >= 6 else 8
    sections.append(("externs", xs * len(prog.externs), "%d x %d (name, argc, return and parameter types)"
                     % (len(prog.externs), xs)))
    sections.append(("events", 6 * len(prog.events),
                     "%d x 6 (incl. built-in boot/enter/exit/params)" % len(prog.events)))
    sections.append(("states", 2 * len(prog.states), "%d x 2" % len(prog.states)))
    sections.append(("timers", 2 * len(prog.timers), "%d x 2" % len(prog.timers)))
    sections.append(("funcs", 6 * len(prog.funcs), "%d x 6" % len(prog.funcs)))
    sections.append(("handlers", 8 * len(prog.handlers), "%d x 8" % len(prog.handlers)))
    sections.append(("code", len(prog.code), "bytecode"))
    dbg_bytes = (len(prog.to_bytes(debug=True)) - len(prog.to_bytes(debug=False))) if prog.lines else None
    if debug:
        sections.append(("debug", len(image) - sum(s[1] for s in sections),
                         "line table + global-name indices (the names are in strings)"))
    assert sum(s[1] for s in sections) == len(image), "size report out of sync with to_bytes"

    # what each string is used for
    roles = {i: [] for i in range(len(strings))}
    idx = {s: i for i, s in enumerate(strings)}
    if prog.name:
        roles[idx[prog.name]].append("program name")
    for n, *_rest in prog.externs:
        roles[idx[n]].append("extern")
    for i, (n, *_rest) in enumerate(prog.events):
        roles[idx[n]].append("built-in event" if i < len(BUILTIN_EVENTS) else "event")
    for n, h, _lo, _hi in full.param_info:
        roles[idx[n]].append("parameter")
        if h is not None:
            roles[idx[h]].append("parameter help")
    for m in prog.rules:
        roles[idx[m]].append("rule message")
    for n in prog.states:
        roles[idx[n]].append("state")
    for f in prog.funcs:
        roles[idx[f[0]]].append("func")
    used = _usage(prog)
    for i, s in enumerate(prog.strings):
        if i in used["PUSHS"]:
            roles[idx[s]].append("literal")
    if debug:
        for n in prog.global_names:
            if n in idx:
                roles[idx[n]].append("global name (debug)")
    string_rows = sorted(({"text": s, "bytes": _sbytes(s), "roles": roles[i]}
                          for i, s in enumerate(strings)), key=lambda r: -r["bytes"])
    by_role = {}
    for r in string_rows:
        key = r["roles"][0] if r["roles"] else "unused"
        by_role[key] = by_role.get(key, 0) + r["bytes"]

    routines = [{"kind": k, "name": n, "start": s, "bytes": e - s}
                for k, n, _a, _l, s, e in _routines(prog)]
    stacks = {r["name"]: r for r in stack_analysis(prog)}
    for r in routines:
        r["stack"] = stacks[r["name"]]["stack"]
        r["frames"] = stacks[r["name"]]["frames"]

    # RAM: smallest FS_* settings that run this program
    handler_rows = [r for r in routines if r["kind"] == "handler"]
    unbounded = [r["name"] for r in handler_rows if r["stack"] is None]
    deep_stack = max(handler_rows, key=lambda r: r["stack"] or 0) if handler_rows else None
    deep_frames = max(handler_rows, key=lambda r: r["frames"] or 0) if handler_rows else None
    minimum = dict(DEFAULTS)
    why = {}
    shown = dict(minimum)
    shown["FS_QUEUE_SIZE"] = None
    if not unbounded and handler_rows:
        minimum["FS_STACK_SIZE"] = max(1, deep_stack["stack"])
        why["FS_STACK_SIZE"] = "deepest: %s" % deep_stack["name"]
        minimum["FS_MAX_FRAMES"] = max(1, deep_frames["frames"])
        why["FS_MAX_FRAMES"] = "deepest call chain: %s" % deep_frames["name"]
    elif unbounded:
        why["FS_STACK_SIZE"] = why["FS_MAX_FRAMES"] = "recursion (%s): no static bound" % unbounded[0]
        shown["FS_STACK_SIZE"] = shown["FS_MAX_FRAMES"] = None
    minimum["FS_MAX_GLOBALS"] = max(1, len(prog.globals))
    minimum["FS_MAX_EXTERNS"] = max(1, len(prog.externs))
    minimum["FS_MAX_TIMERS"] = max(1, len(prog.timers))
    minimum["FS_MAX_PARAMS"] = max(1, len(prog.param_info))
    minimum["FS_MAX_EVENT_ARGS"] = max([1] + [e[1] for e in prog.events])
    # feature switches: leave out what the program never uses
    need = features(prog)
    switches = []
    for flag, what, macro in FEATURES:
        needed = bool(need & flag)
        switches.append({"macro": macro, "allowed": not needed, "feature": what})
        if not needed:
            minimum[macro] = 1
    if need & FLAG_JSON:
        why["FS_MEM_BYTES"] = "the program uses json: size for its largest values"
    elif makes_strings(prog):
        why["FS_MEM_BYTES"] = "the program makes strings: size for its text"
    else:
        minimum["FS_MEM_BYTES"] = 4
        why["FS_MEM_BYTES"] = "left out with FS_NO_STR"
    for k in ("FS_STACK_SIZE", "FS_MAX_FRAMES", "FS_MAX_GLOBALS", "FS_MAX_EXTERNS",
              "FS_MAX_TIMERS", "FS_MAX_EVENT_ARGS", "FS_MEM_BYTES", "FS_MAX_PARAMS"):
        if not (unbounded and k in ("FS_STACK_SIZE", "FS_MAX_FRAMES")):
            shown[k] = minimum[k]
    if minimum.get("FS_NO_STR"):              # no string memory at all: its size does not matter
        shown["FS_MEM_BYTES"] = None
    flags = ["-D%s" % sw["macro"] for sw in switches if sw["allowed"]]
    why["FS_QUEUE_SIZE"] = "depends on how many events the host posts between runs"
    ram = {
        "rows": [{"macro": k, "default": DEFAULTS[k], "minimum": shown[k], "why": why.get(k, "")}
                 for k in ("FS_STACK_SIZE", "FS_MAX_FRAMES", "FS_MAX_GLOBALS", "FS_MAX_EXTERNS",
                           "FS_MAX_TIMERS", "FS_MAX_EVENT_ARGS", "FS_MAX_PARAMS", "FS_MEM_BYTES",
                           "FS_QUEUE_SIZE")],
        "default_bytes": fs_vm_size(DEFAULTS),
        "minimum_bytes": fs_vm_size(minimum),
        "queue_entry_bytes": queue_entry_layout(minimum)[0],
        "value_bytes": stored_value_bytes(DEFAULTS), "minimum_value_bytes": stored_value_bytes(minimum),
        "switches": switches,
        "cflags": " ".join(flags + ["-D%s=%d" % (k, shown[k]) for k in sorted(shown)
                                    if shown[k] is not None and shown[k] != DEFAULTS[k]]),
        "unbounded": unbounded,
    }

    # hints
    hints = []
    names = lambda pairs: [n for n, _a in pairs]
    for i, (n, *_rest) in enumerate(prog.externs):
        if i not in used["XCALL"]:
            hints.append("extern '%s' is never called: removing it saves %d bytes "
                         "(and the firmware need not bind it)" % (n, 4 + _sbytes(n)))
    for i, f in enumerate(prog.funcs):
        if i not in used["CALL"]:
            r = [x for x in routines if x["kind"] == "func" and x["name"] == f[0]]
            hints.append("func '%s' is never called: removing it saves %d bytes"
                         % (f[0], 6 + _sbytes(f[0]) + (r[0]["bytes"] if r else 0)))
    handled = {ev for _s, ev, _a, _l, _o in prog.handlers}
    for i, (n, *_rest) in enumerate(prog.events):
        if i < len(BUILTIN_EVENTS) or i in prog.timers:
            continue
        if i not in handled and i not in used["EMIT"]:
            hints.append("event '%s' is neither handled nor emitted: removing it saves %d bytes"
                         % (n, 4 + _sbytes(n)))
    for ti, ev in enumerate(prog.timers):
        if ti not in used["TIMER"]:
            hints.append("timer '%s' is never started" % prog.events[ev][0])
    gnames = prog.global_names or ["#%d" % i for i in range(len(prog.globals))]
    for i, n in enumerate(gnames):
        if i not in used["LOADG"]:
            hints.append("global '%s' is never read: removing it saves 4 bytes of image and RAM, "
                         "plus its stores" % n)
        elif i not in used["STOREG"]:
            hints.append("global '%s' is never assigned: a const would save 4 bytes of image and "
                         "RAM and 1 byte per use" % n)
    for i, n in enumerate(prog.states):
        if i and i not in used["GOTO"]:
            hints.append("state '%s' is never entered (no goto_state to it)" % n)
    NAME_ROLES = {"extern", "event", "built-in event", "state", "func", "program name"}
    name_bytes = sum(r["bytes"] for r in string_rows if NAME_ROLES & set(r["roles"]))
    if debug:
        dbg_only = sum(r["bytes"] for r in string_rows if r["roles"] == ["global name (debug)"])
        dbg_bytes = [x[1] for x in sections if x[0] == "debug"][0] + dbg_only
    if name_bytes:
        hints.append("names (externs, events, states, funcs) take %d bytes; they are stored for "
                     "binding by name and for fs_state_name(), so shorter names give a smaller "
                     "image" % name_bytes)
    if debug and dbg_bytes:
        hints.append("the debug section adds %d bytes: compile without -g for the device" % dbg_bytes)
    if unbounded:
        hints.append("recursion in %s: the stack/frame need cannot be computed; a fault "
                     "(stack overflow / call depth) stops it at run time" % ", ".join(unbounded))
    hints.append("RAM settings marked 'minimum' are also load-time limits: fs_load rejects later "
                 "downloads that need more, so size them for the largest program you plan to ship")

    return {
        "name": prog.name, "image_bytes": len(image), "debug": debug,
        "debug_bytes": dbg_bytes,
        "sections": [{"name": n, "bytes": b, "detail": d} for n, b, d in sections],
        "routines": routines, "strings": string_rows, "strings_by_role": by_role,
        "ram": ram, "vm_code_bytes": vm_code_bytes(DEFAULTS),
        "minimum_vm_code_bytes": vm_code_bytes(minimum),
        "minimum_vm_code_bytes_no_record": vm_code_bytes(minimum, record=False), "hints": hints,
    }


def _bar(n, total, width=24):
    if not total:
        return ""
    k = int(round(width * n / float(total)))
    return "#" * k


def format_report(rep, title=""):
    out = []
    w = out.append
    total = rep["image_bytes"]
    w("FlowScript size report%s" % ((" — " + title) if title else ""))
    w("")
    w("IMAGE  %d bytes  (.fsb; the C VM reads it in place, e.g. from flash)%s"
      % (total, "  [+%d with -g]" % rep["debug_bytes"] if rep["debug_bytes"] and not rep["debug"] else ""))
    for s in rep["sections"]:
        if not s["bytes"]:
            continue
        w("  %-9s %6d  %3d%%  %-24s %s" % (s["name"], s["bytes"], round(100.0 * s["bytes"] / total),
                                          _bar(s["bytes"], total), s["detail"]))
    w("")
    code = sum(r["bytes"] for r in rep["routines"])
    w("CODE BY ROUTINE  %d bytes" % code)
    w("  %-30s %6s  %5s  %6s" % ("", "bytes", "stack", "frames"))
    for r in sorted(rep["routines"], key=lambda r: -r["bytes"]):
        st = "-" if r["stack"] is None else str(r["stack"])
        fr = "-" if r["frames"] is None else str(r["frames"])
        w("  %-30s %6d  %5s  %6s  %s" % (("func " if r["kind"] == "func" else "") + r["name"],
                                         r["bytes"], st, fr, _bar(r["bytes"], code, 20)))
    w("")
    w("STRINGS  %d bytes  (%s)" % (sum(r["bytes"] for r in rep["strings"]),
                                    ", ".join("%s %d" % kv for kv in sorted(
                                        rep["strings_by_role"].items(), key=lambda kv: -kv[1]))))
    for r in rep["strings"][:12]:
        w("  %4d  %-32s %s" % (r["bytes"], '"%s"' % r["text"], ", ".join(r["roles"])))
    if len(rep["strings"]) > 12:
        w("  ... %d more" % (len(rep["strings"]) - 12))
    w("")
    ram = rep["ram"]
    w("RAM  sizeof(fs_vm) on a 32-bit target: %d bytes with the defaults, %d bytes with the "
      "minimum settings" % (ram["default_bytes"], ram["minimum_bytes"]))
    w("  %-18s %8s %8s" % ("", "default", "minimum"))
    for r in ram["rows"]:
        w("  %-18s %8d %8s  %s" % (r["macro"], r["default"],
                                   "-" if r["minimum"] is None else r["minimum"], r["why"]))
    w("  each queue entry costs %d bytes" % ram["queue_entry_bytes"])
    if ram["cflags"]:
        w("  build flags: %s" % ram["cflags"])
    w("")
    w("  values: %d bytes each with the defaults, %d with the switches above"
      % (ram["value_bytes"], ram["minimum_value_bytes"]))
    w("")
    w("FEATURES  (C VM switches: leave out what the program never uses)")
    for sw in ram["switches"]:
        w("  %-12s %s" % (sw["macro"], "allowed: the program uses no %s" % sw["feature"]
                          if sw["allowed"] else "not allowed: the program uses %s" % sw["feature"]))
    w("")
    w("C VM CODE  ~%.1f KB (flowscript.c, Cortex-M4 -Os, linked) with all features, ~%.1f KB with the "
      "switches this program allows" % (rep["vm_code_bytes"] / 1024, rep["minimum_vm_code_bytes"] / 1024))
    if not any(sw["macro"] == "FS_NO_FLOAT" and sw["allowed"] for sw in ram["switches"]):
        w("  plus the C library's soft-float and libm routines")
    w("  recording (fs_set_record_sink) is included; -DFS_NO_RECORD leaves it out: ~%.1f KB"
      % (rep["minimum_vm_code_bytes_no_record"] / 1024))
    if rep["hints"]:
        w("")
        w("HINTS")
        for h in rep["hints"]:
            w("  - " + h)
    return "\n".join(out) + "\n"
