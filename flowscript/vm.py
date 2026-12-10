"""Reference FlowScript virtual machine (Python).

Behaviour is normative: the C VM (c/flowscript.c) must produce identical traces.
"""

import struct

from .bytecode import Program, BY_CODE, OPERAND_SIZE, EV_BOOT, EV_ENTER, EV_EXIT, EV_PARAMS, FAULTS
from .intops import wrap, DivZero
from . import values as V
from .values import INT, FLOAT, STR, TIME, BOOL, NONE_TYPE, Str, Time
from .blocks import compile_block

STACK_SIZE = 64
MAX_FRAMES = 16
QUEUE_SIZE = 16
BUDGET = 10000
LEAVING = -2             # timer owner while its state is being left (see dispatch)
MAX_CHAIN = 256          # dispatches in a row without the VM becoming idle
STR_BYTES = V.STR_BYTES  # memory for run-time strings
# The check routine (SPEC 4.5) only computes: an instruction that would change the program or
# reach the host (only in a corrupt image) faults with 5 there.  BUILTIN 11 is now().
CHECK_FORBIDDEN = {0x11, 0x53, 0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68}
BUILTIN_NOW = 11

# step() results
IDLE = "idle"            # nothing to do
DISPATCHED = "dispatch"  # a handler was started (no instruction executed)
RUNNING = "running"      # an instruction was executed, handler still active
DONE = "done"            # an instruction was executed and the handler finished
FAULT = "fault"          # the instruction faulted, handler aborted


class Fault(Exception):
    def __init__(self, code):
        super().__init__(FAULTS.get(code, "fault"))
        self.code = code


class ParamError(ValueError):
    """A parameter change was rejected (SPEC 4.5); nothing changed.

    reason:  "busy" (a handler is running), "arg" (unknown parameter or wrong type),
             "range", "rule", "fault" (the check routine faulted) or "mem" (no room for a str)
    why:     arg: the change's position; range: the parameter; rule: the rule (0-based);
             fault / mem: the fault code
    param:   the parameter's name (arg with a known parameter, range), else None
    rule:    the rule's number (0-based), else None
    fault:   the fault code (fault, mem), else None
    message: the rule's message or a description
    """

    def __init__(self, reason, why, message, param=None):
        super().__init__(message)
        self.reason, self.why, self.message, self.param = reason, why, message, param
        self.rule = why if reason == "rule" else None
        self.fault = why if reason in ("fault", "mem") else None


class VM:
    """
    externs:  dict name -> callable(vm, args) -> value. Values are int, float, values.Str
              (.b bytes, .text) and values.Time (.ms); a str extern may also return a
              Python str/bytes. An extern declared without a return type may return anything.
    clock:    callable(vm) -> int ms since 1970 (UTC) for now(); default: always 0
    on_emit:  callable(vm, event_name, args) or None
    on_fault: callable(vm, code, pc) or None
    on_log:   callable(vm, level, template, values) or None: a log statement (level 0 debug,
              1 info, 2 warning, 3 error; template a str with '{}' per value, '{{' '}}' braces;
              values.format_log renders it).  Without it, log statements do nothing.
    on_timer: callable(vm, timer, start, ms, periodic) or None. When set the host runs the
              timers: the VM asks it to start/stop them and the host calls
              timer_expired() when one fires; tick() then does nothing.
    """

    blocks = True    # run straight-line code compiled to Python (blocks.py); False: interpret
                     # every instruction (the results are the same, only slower)
    block_after = 16  # times the interpreter reaches a pc before the block there is compiled

    def __init__(self, prog, externs=None, on_emit=None, on_fault=None, on_timer=None, on_log=None, record=None,
                 stack_size=STACK_SIZE, max_frames=MAX_FRAMES, queue_size=QUEUE_SIZE, budget=BUDGET,
                 max_chain=MAX_CHAIN, str_bytes=None, clock=None, observe=None, str_slots=None, str_len=None):
        from . import record as R
        if isinstance(prog, (bytes, bytearray)):
            self.image_hash = R.image_hash(prog)
            prog = Program.from_bytes(prog)
            self.image_strings = prog.strings
        elif getattr(prog, "image", None):     # loaded from bytes: those exact bytes
            self.image_hash = R.image_hash(prog.image)
            self.image_strings = prog.strings
        else:
            image = prog.to_bytes(debug=False)
            self.image_hash = R.image_hash(image)
            self.image_strings = None          # the image's string table, built when first needed
            self._image = image
        self.prog = prog
        self.code = prog.code
        # format 6: comparisons and logic give bools; format 5: int 0/1
        self.bools = getattr(prog, "format", 6) >= 6
        self._decoded = {}         # pc -> (opcode, name, operand, next pc)
        self._strs = {}            # string index -> its Str (PUSHS)
        self._blocks = {}          # pc -> times reached (int), its block (fn, length) or None
        self._handler_for = {}     # (state, event) -> prog.find_handler(state, event)
        self._event_ids = {}       # event name -> index
        self.externs = externs or {}
        self.on_emit = on_emit
        self.on_fault = on_fault
        self.on_timer = on_timer
        self.on_log = on_log
        self.stack_size = stack_size
        self.max_frames = max_frames
        self.queue_size = queue_size
        self.budget = budget
        self.max_chain = max_chain
        if str_bytes is None:                  # str_slots/str_len: the old settings (deprecated)
            str_bytes = (STR_BYTES if str_slots is None and str_len is None
                         else V.str_bytes_of(16 if str_slots is None else str_slots,
                                             64 if str_len is None else str_len))
        self.str_bytes = str_bytes
        self.heap = {}            # run-time strings in string memory: id -> Str, oldest first
        self.str_used = 0         # the memory they take (FS_STR_BYTES counts against this)
        self.clock = clock
        self.bound = []
        for ext in prog.externs:
            self.bound.append(self.externs.get(ext[0]))
        self.rec = None
        self.obs = None
        self._roots = ()          # extra string roots while a parameter change is checked
        self.started = False      # start() or restore() ran: a parameter change queues 'params'
        self.ret_value = 0        # what the last routine returned at its base frame (check routine)
        self.globals = list(prog.globals)
        self._reset()
        self.rec = R.Recorder(self, record) if record else None
        if observe:
            from .observe import Observer
            self.obs = Observer(self, observe)

    def unbound_externs(self):
        return [self.prog.externs[i][0] for i, f in enumerate(self.bound) if f is None]

    def reset(self):
        """Back to the initial values (globals, no state, empty queue).  Call start() again."""
        self._reset()
        if self.obs:
            self.obs.dirty.clear()
        if self.rec:
            self.rec.reset()

    def _reset(self, keep_params=True):
        for i, t in enumerate(getattr(self, "timers", [])):
            if t[0] and self.on_timer:
                self.on_timer(self, i, 0, 0, 0)
        # the parameters (globals 0..n-1) are the host's configuration: they keep their values
        n = len(self.prog.param_info) if keep_params else 0
        params = self.globals[:n]
        self.globals = list(self.prog.globals)
        for i, v in enumerate(params):
            self.globals[i] = v                # a parameter's run-time string stays
        self.started = False
        self.stack = []
        self.frames = []          # [return_pc, base]
        self.pc = 0
        self.queue = []           # (event, args)
        self.state = None         # current state index or None
        self.pending = None       # requested goto_state target
        self.transition = None    # target being entered (after exit handler)
        self.in_exit = False
        self.handler = None       # active handler tuple
        self.steps = 0            # instructions executed in this handler
        # active, periodic, period, remaining, owner (state whose handler started it, or None)
        self.timers = [[False, False, 0, 0, None] for _ in self.prog.timers]
        self.boot_pending = False
        self.cur_pc = -1
        self.faults = 0
        self.chain = 0            # dispatches since the VM was last idle
        self.collect()            # only the parameters' strings stay

    # -- host API ------------------------------------------------------------------
    def start(self):
        """Queue boot and the entry into the initial state."""
        self.boot_pending = True
        self.started = True
        if self.prog.states:
            self.pending = 0
        if self.rec:
            self.rec.start()
        if self.obs:
            self.obs.start()
        return self

    # -- snapshots and recording (record.py) ------------------------------------------------
    def snapshot(self):
        """The state while idle (state, globals, timers) as bytes; RuntimeError when busy."""
        from . import record as R
        return R.snapshot(self)

    def restore(self, data):
        """Resume from a snapshot of this image (instead of start()).  ValueError if it doesn't fit."""
        from . import record as R
        try:
            R.restore(self, data)
        except V.ValueFault as f:
            raise ValueError("the snapshot's strings do not fit (fault %d)" % f.code)
        if self.rec:
            self.rec.keyframe()             # a recording says where the run continues from
        if self.obs:
            self.obs.keyframe()

    def record_keyframe(self):
        """Recording: a keyframe (session + snapshot), where a viewer can start replaying.
        Observing: a full picture (state, every global).  RuntimeError while busy."""
        if (self.rec or self.obs) and (self.handler is not None or self.has_work()):
            raise RuntimeError("not idle: take a keyframe after run()")
        if self.rec:
            self.rec.keyframe()
        if self.obs:
            self.obs.keyframe()

    def record_flush(self):
        """Recording: hand over the steps counted so far (e.g. before sending a packet)."""
        if self.rec:
            self.rec.flush()

    def string_table(self):
        """The string table of the image as the C VM sees it (names and initial values included)."""
        if self.image_strings is None:
            self.image_strings = Program.from_bytes(self._image).strings
        return self.image_strings

    def post(self, event, *args):
        """Queue an event. Arguments are converted to the event's parameter types (an int
        is accepted for a float, a Python str/bytes for a str). Returns False if the queue
        or the string memory is full (a fault is reported). Raises TypeError for a wrong type."""
        if isinstance(event, str):
            idx = self._event_ids.get(event)
            if idx is None:
                idx = self.prog.event_index(event)
                if idx < 0:
                    raise KeyError("unknown event %r" % event)
                self._event_ids[event] = idx
            event = idx
        return self._post(event, args, record=bool(self.rec))

    def _post(self, event, args, record=False):
        pc = self.cur_pc if self.handler is not None else -1
        if len(self.queue) >= self.queue_size:
            if record:
                self.rec.postfail(7)
            self.report_fault(7, pc)
            return False
        _name, argc, ptypes = self.prog.events[event]
        entry = (event, [0] * argc)
        self.queue.append(entry)              # a root while its strings are allocated
        try:
            for i in range(argc):
                v = args[i] if i < len(args) else V.zero(ptypes[i])
                entry[1][i] = self.host_value(v, ptypes[i])
        except V.ValueFault as f:
            self.queue.remove(entry)
            if f.code == V.TYPE_MISMATCH:
                raise TypeError("event %s: argument has the wrong type" % _name)
            if record:
                self.rec.postfail(f.code)
            self.report_fault(f.code, pc)
            return False
        if record:
            self.rec.post(event, entry[1])
        return True

    def host_value(self, v, t):
        """A value from the host as type t (allocates a str). Raises ValueFault."""
        if t == STR and isinstance(v, (str, bytes)):
            return self.alloc(v.encode("utf-8") if isinstance(v, str) else v)
        try:
            vt = V.type_of(v)
        except TypeError:
            raise V.ValueFault(V.TYPE_MISMATCH)
        if t == FLOAT and vt == INT:
            return float(v)
        if t == BOOL and vt == INT:           # a host may give an int for a bool (non-zero: true)
            return v != 0
        if t == INT and vt == BOOL:           # ... and a bool for an int
            return int(v)
        if vt != t:
            raise V.ValueFault(V.TYPE_MISMATCH)
        if vt == INT:
            return wrap(int(v))
        if vt == STR and v.rt and self.heap.get(id(v)) is not v:
            raise V.ValueFault(V.TYPE_MISMATCH)       # a stale run-time string
        return v

    def set_global(self, index, value):
        """Debugger/host: set a global (converted to its current type).  Parameters are refused:
        they change with set_params(), through their ranges and rules."""
        if index < len(self.prog.param_info):
            raise ValueError("'%s' is a parameter: change it with set_params()" % self.prog.param_info[index][0])
        old = self.globals[index]
        self.globals[index] = self.host_value(value, V.type_of(old))
        if self.obs:
            self.obs.changed(index, old, self.globals[index])
        if self.rec:
            self.rec.setg(index, self.globals[index])

    # -- parameters (SPEC 4.5) ---------------------------------------------------------------
    def param_index(self, name):
        i = self.prog.param_index(name)
        if i < 0:
            raise KeyError("unknown parameter %r" % name)
        return i

    def set_params(self, changes):
        """One parameter change: changes is a list of (parameter index or name, value).  All
        are applied or none: raises ParamError (nothing changed).  Accepted: the values are
        stored and, once started, the event 'params' is queued."""
        if self.handler is not None:
            raise ParamError("busy", 0, "a handler is running: change parameters between handlers")
        prog = self.prog
        n = len(prog.param_info)
        old = self.globals[:n]
        new = list(old)
        idx = []
        self._roots = new                      # the new strings stay alive while more are made
        try:
            for pos, (i, v) in enumerate(changes):
                if isinstance(i, str):
                    j = prog.param_index(i)
                    if j < 0:
                        raise ParamError("arg", pos, "unknown parameter %r" % i)
                    i = j
                if not 0 <= i < n:
                    raise ParamError("arg", pos, "unknown parameter %r" % (i,))
                t = V.type_of(prog.globals[i])
                try:
                    new[i] = self.host_value(v, t)
                except V.ValueFault as f:
                    if f.code == V.TYPE_MISMATCH:
                        raise ParamError("arg", pos, "parameter '%s' is %s, not %r"
                                         % (prog.param_info[i][0], V.TYPE_NAMES[t], v), prog.param_info[i][0])
                    raise ParamError("mem", f.code, "no room for the text of '%s' (%s)"
                                     % (prog.param_info[i][0], FAULTS[f.code]), prog.param_info[i][0])
                idx.append(i)
            for i in idx:
                name, _h, lo, hi = prog.param_info[i]
                if lo is not None and not V.in_range(new[i], lo, hi):
                    raise ParamError("range", i, "%s = %s is outside its range %s..%s"
                                     % (name, V.show(new[i]), V.show(lo), V.show(hi)), name)
            self._roots = old                  # rejected, the old values come back
            self.globals[:n] = new
            r = self.run_check()
            if r > 0:
                self.globals[:n] = old
                raise ParamError("rule", r - 1, prog.rules[r - 1])
            if r < 0:
                self.globals[:n] = old
                raise ParamError("fault", -r, "checking the rules faulted: %s" % FAULTS.get(-r, -r))
        finally:
            self._roots = ()
        if self.obs:
            for i in range(n):
                self.obs.changed(i, old[i], new[i])
            self.obs.flush()
        if self.rec:
            self.rec.params([(i, new[i]) for i in idx])
        if self.started:
            self._post(EV_PARAMS, ())

    def run_check(self):
        """Run the check routine on the parameters' current values: 0 if every rule holds,
        k > 0 if rule k (1-based) is broken, -fault if it faulted.  Changes nothing else."""
        if self.prog.check is None:
            return 0
        saved = (self.handler, self.stack, self.frames, self.pc, self.steps, self.cur_pc, self.in_exit, self.obs)
        self.handler = (None, -1, 0, 0, self.prog.check)
        self.stack, self.frames, self.pc, self.steps, self.obs = [], [[-1, 0]], self.prog.check, 0, None
        self.ret_value = 0
        code = self.code
        try:
            while self.handler is not None:
                pc = self.pc
                if 0 <= pc < len(code) and (code[pc] in CHECK_FORBIDDEN or (
                        code[pc] == 0x54 and pc + 1 < len(code) and code[pc + 1] == BUILTIN_NOW)):
                    self.cur_pc = pc
                    self.steps += 1
                    raise Fault(4 if self.steps > self.budget else 5)
                self.execute()
            r = self.ret_value
            if V.type_of(r) != INT:
                r = -10
            elif r < 0 or r > len(self.prog.rules):
                r = -5                          # a corrupt routine: no such rule
        except Fault as f:
            r = -f.code
        (self.handler, self.stack, self.frames, self.pc, self.steps, self.cur_pc, self.in_exit,
         self.obs) = saved
        return r

    # -- strings -------------------------------------------------------------------------
    def alloc(self, b):
        """A new run-time string (SPEC 7.1). Raises ValueFault 12 (can never fit) or 11 (the
        strings in use leave no room for it)."""
        need = V.str_cost(len(b))
        if len(b) > V.STR_MAX or need > self.str_bytes:
            raise V.ValueFault(V.STRING_TOO_LONG)
        if self.str_used + need > self.str_bytes:
            self.collect()
            if self.str_used + need > self.str_bytes:
                raise V.ValueFault(V.OUT_OF_STRINGS)
        s = Str(b, True)
        self.heap[id(s)] = s
        self.str_used += need
        return s

    def collect(self):
        """Keep the run-time strings a global, the stack or the queue refers to; the memory in
        use becomes exactly theirs (the C VM compacts)."""
        live = set()
        for v in self.globals + self.stack + list(self._roots):
            if isinstance(v, Str) and v.rt:
                live.add(id(v))
        for _ev, args in self.queue:
            for v in args:
                if isinstance(v, Str) and v.rt:
                    live.add(id(v))
        self.heap = {k: s for k, s in self.heap.items() if k in live}
        self.str_used = sum(V.str_cost(len(s.b)) for s in self.heap.values())

    def strings_in_use(self):
        """Run-time strings in string memory (until the next collection, also garbage)."""
        return len(self.heap)

    def timer_index(self, timer):
        if isinstance(timer, str):
            for i, ev in enumerate(self.prog.timers):
                if self.prog.events[ev][0] == timer:
                    return i
            raise KeyError("unknown timer %r" % timer)
        return timer

    def timer_expired(self, timer):
        """Host-managed timers: the host's timer fired. Returns True if the event was queued."""
        t = self.timers[self.timer_index(timer)]
        if not t[0]:
            return False                        # stopped by the script meanwhile: ignore
        if self.rec:
            self.rec.expired(self.timer_index(timer))
        if not t[1]:
            t[0] = False
        return self._post(self.prog.timers[self.timer_index(timer)], ())

    def stop_timer(self, i):
        if self.timers[i][0]:
            self.timers[i][0] = False
            if self.on_timer:
                self.on_timer(self, i, 0, 0, 0)

    def tick(self, ms):
        if self.rec:
            self.rec.tick(ms)
        if self.on_timer:
            return
        for i, t in enumerate(self.timers):
            if not t[0]:
                continue
            t[3] -= ms
            if t[3] <= 0:
                self._post(self.prog.timers[i], ())
                if t[1]:
                    t[3] += t[2]
                    if t[3] <= 0:
                        t[3] = t[2]
                else:
                    t[0] = False

    def run(self, max_steps=1000000):
        """Run until idle. Returns number of steps (each exactly as step() would do it)."""
        n = 0
        while n < max_steps:
            if self.handler is None:
                if self.step() == IDLE:
                    break
                n += 1
            else:
                n += self.run_handler(max_steps - n)
        return n

    def run_handler(self, max_steps=1000000):
        """Run the active handler until it ends (done or fault), at most max_steps
        instructions.  Returns the number run: the same as that many step() calls."""
        n = 0
        rec = self.rec
        blocks = self._blocks if self.blocks and self.obs is None else None  # observing: one at a time
        execute = self.execute
        while n < max_steps and self.handler is not None:
            if blocks is not None:
                pc = self.pc
                b = blocks.get(pc, 0)
                if b.__class__ is int:              # not hot yet: count
                    if b < self.block_after:
                        blocks[pc] = b + 1
                        b = None
                    else:
                        b = blocks[pc] = compile_block(self, pc)
                if b is not None:
                    room = min(max_steps - n, self.budget - self.steps)
                    if room >= b[1]:
                        r = b[0](self, self.stack, room)
                        if r >= 0:
                            k = r & 0xFFFFFFFF
                            self.pc = r >> 32
                        else:                       # the interpreter runs instruction i next
                            x = -1 - r
                            k = x >> 16
                            self.pc = b[0].pcs[x & 0xFFFF]
                        self.steps += k
                        n += k
                        if rec:
                            rec.steps += k
                        if r >= 0:
                            continue
                        if n >= max_steps:
                            break
            if rec:
                rec.steps += 1
            try:
                execute()
            except Fault as f:
                self.report_fault(f.code, self.cur_pc)
                self.finish()
            n += 1
        return n

    @property
    def active(self):
        return self.handler is not None

    # -- dispatch --------------------------------------------------------------------
    def begin(self, h, args):
        _st, _ev, argc, nlocals, off = h
        self.handler = h
        self.stack = list(args[:argc]) + [0] * (argc - len(args))
        self.stack += [0] * (nlocals - len(self.stack))
        self.frames = [[-1, 0]]
        self.pc = off
        self.steps = 0
        if self.obs:
            self.obs.handler(h, self.stack[:argc])

    def dispatch(self):
        """Start the next handler. Returns True if one was started or a transition progressed."""
        p = self.prog
        # A transition marked the old state's timers LEAVING; the new state's 'on enter' has
        # run (or there was none), so the ones it did not start again stop now.
        for i, t in enumerate(self.timers):
            if t[0] and t[4] == LEAVING:
                self.stop_timer(i)
        if self.boot_pending:
            self.boot_pending = False
            h = self.find_handler(0 if p.states else None, EV_BOOT)   # 'on boot' lives in the initial state
            if h is not None:
                self.begin(h, [])
                return True
        if self.pending is not None:
            self.transition = self.pending
            self.pending = None
            if self.state is not None:
                h = self.find_handler(self.state, EV_EXIT)
                if h is not None and h[0] == self.state:
                    self.in_exit = True
                    self.begin(h, [])
                    return True
        if self.transition is not None:
            # Leaving: the old state's timers stop once the new state has been entered, unless
            # its 'on enter' starts them again (a periodic timer restarted with the same period
            # keeps running, phase and all).  Before the first entry, the timers belong to the
            # initial state ('on boot'): they go too if the program starts in another state.
            old = self.state if self.state is not None else 0
            if not (self.state is None and self.transition == old):
                for t in self.timers:
                    if t[0] and t[4] == old:
                        t[4] = LEAVING
            self.state = self.transition
            self.transition = None
            if self.obs:
                self.obs.state()
            h = self.find_handler(self.state, EV_ENTER)
            if h is not None and h[0] == self.state:
                self.begin(h, [])
            return True
        while self.queue:
            ev, args = self.queue.pop(0)
            h = self.find_handler(self.state, ev)
            if h is not None:
                self.begin(h, args)
                return True
        return False

    def find_handler(self, state, event):
        """prog.find_handler, remembered (the program does not change)."""
        key = (state, event)
        h = self._handler_for.get(key, False)
        if h is False:
            h = self._handler_for[key] = self.prog.find_handler(state, event)
        return h

    def finish(self):
        self.handler = None
        self.frames = []
        self.stack = []
        self.in_exit = False
        if self.obs:
            self.obs.flush()

    def report_fault(self, code, pc):
        self.faults += 1
        if self.obs:
            self.obs.fault(code, pc)
        if self.on_fault:
            self.on_fault(self, code, pc)

    # -- execution -------------------------------------------------------------------
    def has_work(self):
        return (self.boot_pending or self.pending is not None or self.transition is not None
                or bool(self.queue) or any(t[0] and t[4] == LEAVING for t in self.timers))

    def step(self):
        if self.rec:
            self.rec.steps += 1
        if self.handler is None:
            if self.chain >= self.max_chain and self.has_work():
                # the script keeps itself busy (goto_state/emit loop): drop the pending work
                self.pending = self.transition = None
                self.boot_pending = False
                self.queue = []
                self.chain = 0
                self.report_fault(9, -1)
                if self.obs:
                    self.obs.flush()
                return IDLE
            if self.dispatch():
                self.chain += 1
                return DISPATCHED
            self.chain = 0
            if self.obs:
                self.obs.flush()
            return IDLE
        try:
            return self.execute()
        except Fault as f:
            self.report_fault(f.code, self.cur_pc)
            self.finish()
            return FAULT

    def pop(self):
        if not self.stack or len(self.stack) <= 0:
            raise Fault(2)
        return self.stack.pop()

    def push(self, v):
        if len(self.stack) >= self.stack_size:
            raise Fault(1)
        self.stack.append(v)

    def execute(self):
        pc = self.pc
        self.cur_pc = pc
        self.steps += 1
        if self.steps > self.budget:
            raise Fault(4)
        d = self._decoded.get(pc)
        if d is None:
            d = self._decode(pc)
        fast, name, arg, npc = d
        self.pc = npc
        if fast is not None:
            return fast(self, arg)
        return self._execute_op(name, arg, npc)

    def _decode(self, pc):
        """Decode the instruction at pc (cached: the code never changes).  Fault 5 if invalid.
        -> (fast handler or None, name, operand, next pc)"""
        code = self.code
        if pc >= len(code):
            raise Fault(5)
        op = code[pc]
        ent = BY_CODE.get(op)
        if ent is None:
            raise Fault(5)
        name, kind = ent
        if pc + OPERAND_SIZE[kind] >= len(code):  # operand cut off by end of code
            raise Fault(5)
        if kind in ("f64", "i64"):
            arg = struct.unpack_from("<d" if kind == "f64" else "<q", code, pc + 1)[0]
            npc = pc + 9
        elif kind is None:
            arg = None
            npc = pc + 1
        elif kind == "u16":
            arg = code[pc + 1] | (code[pc + 2] << 8)
            npc = pc + 3
        elif kind == "u8":
            arg = code[pc + 1]
            npc = pc + 2
        elif kind == "i8":
            arg = struct.unpack_from("<b", code, pc + 1)[0]
            npc = pc + 2
        elif kind == "i32":
            arg = struct.unpack_from("<i", code, pc + 1)[0]
            npc = pc + 5
        d = (_FAST.get(op), name, arg, npc)     # the fast handler, or None: _execute_op
        self._decoded[pc] = d
        return d

    def _execute_op(self, name, arg, npc):
        push, pop = self.push, self.pop

        if name in ("PUSH", "PUSH8"):
            push(arg)
        elif name == "PUSHB":
            push(arg != 0)
        elif name == "PUSHF":
            push(arg)
        elif name == "PUSHT":
            push(Time(arg))
        elif name == "PUSHS":
            if arg >= len(self.prog.strings):
                raise Fault(5)
            push(Str(self.prog.strings[arg].encode("utf-8", "surrogateescape")))
        elif name == "POP":
            pop()
        elif name == "DUP":
            v = pop()
            push(v)
            push(v)
        elif name == "LOADG":
            if arg >= len(self.globals):
                raise Fault(5)
            push(self.globals[arg])
        elif name == "STOREG":
            if arg >= len(self.globals):
                raise Fault(5)
            v = pop()
            if self.obs:
                self.obs.changed(arg, self.globals[arg], v)
            self.globals[arg] = v
        elif name == "LOADL":
            i = self.frames[-1][1] + arg
            if i >= len(self.stack):
                raise Fault(5)
            push(self.stack[i])
        elif name == "STOREL":
            v = pop()
            i = self.frames[-1][1] + arg
            if i >= len(self.stack):
                raise Fault(5)
            self.stack[i] = v
        elif name in BINOPS:
            if len(self.stack) < 2:
                raise Fault(2)
            a, b = self.stack[-2], self.stack[-1]
            op = BINOPS[name]
            ta, tb = V.type_of(a), V.type_of(b)
            if op in ("&", "|", "^", "<<", ">>") and not (ta == tb == INT):
                raise Fault(10)
            if (name == "CONCAT") != (ta == STR and tb == STR and op == "+"):
                raise Fault(10)             # strings are joined by CONCAT, numbers by ADD
            try:
                r = V.binary(op, a, b)
            except DivZero:
                raise Fault(3)
            except V.ValueFault as f:
                raise Fault(f.code)
            if isinstance(r, bytes):
                r = self.alloc_or_fault(r)      # the operands are still on the stack (roots)
            elif r.__class__ is bool and not self.bools:
                r = int(r)
            del self.stack[-2:]
            push(r)
        elif name == "NEG":
            v = pop()
            t = V.type_of(v)
            if t == INT:
                push(wrap(-v))
            elif t == FLOAT:
                push(-v)
            else:
                raise Fault(10)
        elif name == "BNOT":
            push(wrap(~self.pop_int()))
        elif name == "NOT":
            push(self.truth(not self.pop_truth()))
        elif name == "BOOL":
            push(self.truth(self.pop_truth()))
        elif name == "JMP":
            self.pc = arg
        elif name == "JZ":
            if not self.pop_truth():
                self.pc = arg
        elif name == "JNZ":
            if self.pop_truth():
                self.pc = arg
        elif name == "CALL":
            if arg >= len(self.prog.funcs):
                raise Fault(5)
            _n, argc, nlocals, off = self.prog.funcs[arg]
            if len(self.frames) >= self.max_frames:
                raise Fault(6)
            base = len(self.stack) - argc
            if base < 0:
                raise Fault(2)
            for _ in range(nlocals - argc):
                push(0)
            self.frames.append([npc, base])
            self.pc = off
        elif name == "RETN":
            if arg > 16:                            # MAX_RESULTS in the C VM
                raise Fault(5)
            if len(self.stack) < arg:
                raise Fault(2)
            vals = self.stack[len(self.stack) - arg:] if arg else []
            del self.stack[len(self.stack) - arg:]
            ret_pc, base = self.frames.pop()
            del self.stack[base:]
            if not self.frames:
                self.finish()
                return DONE
            self.pc = ret_pc
            for v in vals:
                push(v)
        elif name in ("RET", "RET0"):
            v = pop() if name == "RET" else 0
            ret_pc, base = self.frames.pop()
            del self.stack[base:]
            if not self.frames:
                self.ret_value = v
                self.finish()
                return DONE
            self.pc = ret_pc
            push(v)
        elif name == "XCALL":
            if arg >= len(self.bound):
                raise Fault(5)
            _xn, argc, ptypes, ret = self.prog.externs[arg]
            if len(self.stack) < argc:
                raise Fault(2)
            args = self.stack[len(self.stack) - argc:] if argc else []
            self.check_types(args, ptypes)
            fn = self.bound[arg]
            if fn is None:
                raise Fault(8)
            r = fn(self, list(args))      # the arguments stay on the stack (roots) meanwhile
            if ret == NONE_TYPE:
                r = 0
            else:
                try:
                    r = self.host_value(r, ret)
                except V.ValueFault as f:
                    if self.rec:
                        self.rec.xfault(arg, f.code, r)
                    if self.obs:
                        self.obs.call(arg, list(args), refused=f.code, refused_value=r)
                    raise Fault(f.code)
                if self.rec:
                    self.rec.result(arg, r)
            if self.obs:
                self.obs.call(arg, list(args), r)
            del self.stack[len(self.stack) - argc:]
            push(r)
        elif name == "BUILTIN":
            if arg >= len(V.BUILTINS):
                raise Fault(5)
            _bn, ptypes, _ret = V.BUILTINS[arg]
            argc = len(ptypes)
            if len(self.stack) < argc:
                raise Fault(2)
            args = self.stack[len(self.stack) - argc:] if argc else []
            self.check_types(args, ptypes)
            try:
                r = V.call_builtin(arg, args, self._now)
            except V.ValueFault as f:
                raise Fault(f.code)
            if isinstance(r, bytes):
                r = self.alloc_or_fault(r)
            del self.stack[len(self.stack) - argc:]
            push(r)
        elif name == "GOTO":
            if arg >= len(self.prog.states):
                raise Fault(5)
            if not self.in_exit:
                self.pending = arg
            self.finish()
            return DONE
        elif name == "EMIT":
            if arg >= len(self.prog.events):
                raise Fault(5)
            _en, argc, ptypes = self.prog.events[arg]
            if len(self.stack) < argc:
                raise Fault(2)
            args = list(self.stack[len(self.stack) - argc:]) if argc else []
            self.check_types(args, ptypes)
            if self.obs:
                self.obs.raised(arg, args)
            if self.on_emit:
                self.on_emit(self, self.prog.events[arg][0], list(args))
            self._post(arg, args)
            del self.stack[len(self.stack) - argc:]
        elif name in ("TSTART", "TEVERY"):
            if arg >= len(self.timers):
                raise Fault(5)
            ms = self.pop_int()
            t = self.timers[arg]
            if name == "TEVERY" and t[0] and t[1] and t[2] == ms:
                t[4] = self.handler[0]      # already running with this period: keep it (and its phase)
                return RUNNING
            t[0] = True
            t[1] = name == "TEVERY"
            t[2] = ms
            t[3] = ms
            t[4] = self.handler[0]
            if self.on_timer:
                self.on_timer(self, arg, 1, ms, 1 if t[1] else 0)
        elif name in ("LOGD", "LOGI", "LOGW", "LOGE"):
            if arg >= len(self.prog.strings):
                raise Fault(5)
            template = self.prog.strings[arg]
            n = V.template_args(template)
            if n > 16:                              # MAX_LOG_ARGS in the C VM
                raise Fault(5)
            if len(self.stack) < n:
                raise Fault(2)
            if self.obs:
                self.obs.log(("LOGD", "LOGI", "LOGW", "LOGE").index(name), template,
                             self.stack[len(self.stack) - n:] if n else [])
            if self.on_log:
                self.on_log(self, ("LOGD", "LOGI", "LOGW", "LOGE").index(name), template,
                            self.stack[len(self.stack) - n:] if n else [])
            del self.stack[len(self.stack) - n:]
        elif name == "TSTOP":
            if arg >= len(self.timers):
                raise Fault(5)
            self.stop_timer(arg)
        elif name == "NOP":
            pass
        else:
            raise Fault(5)
        return RUNNING

    def pop_int(self):
        v = self.pop()
        if V.type_of(v) != INT:
            raise Fault(10)
        return v

    def pop_truth(self):
        """A condition: a bool, or an int (non-zero: true)."""
        v = self.pop()
        if v.__class__ is not bool and V.type_of(v) != INT:
            raise Fault(10)
        return bool(v)

    def truth(self, b):
        """The result of a comparison or logic operator: a bool (format 5: int 0/1)."""
        return b if self.bools else int(b)

    def _now(self):
        ms = V.wrap64(self.clock(self)) if self.clock else 0
        if self.rec:
            self.rec.clock(ms)
        return ms

    def check_types(self, args, ptypes):
        for v, t in zip(args, ptypes):
            if V.type_of(v) != t:
                raise Fault(10)

    def alloc_or_fault(self, b):
        try:
            return self.alloc(b)
        except V.ValueFault as f:
            raise Fault(f.code)

    # -- introspection -----------------------------------------------------------------
    def state_name(self):
        return None if self.state is None else self.prog.states[self.state]


BINOPS = {
    "ADD": "+", "CONCAT": "+", "SUB": "-", "MUL": "*", "DIV": "/", "MOD": "%",
    "BAND": "&", "BOR": "|", "BXOR": "^", "SHL": "<<", "SHR": ">>",
    "EQ": "==", "NE": "!=", "LT": "<", "LE": "<=", "GT": ">", "GE": ">=",
}


# ---- fast paths for the hot instructions ---------------------------------------------------
# Each does exactly what VM._execute_op does for the instruction (same results, same
# faults in the same order); anything unusual falls back to it.  vm.pc is already the
# next instruction.
from .bytecode import OPCODES as _OPC
from .intops import BINARY as _IBIN


def _push(vm, v):
    st = vm.stack
    if len(st) >= vm.stack_size:
        raise Fault(1)
    st.append(v)
    return RUNNING


def _op_push(vm, arg):
    return _push(vm, arg)


def _op_loadg(vm, arg):
    g = vm.globals
    if arg >= len(g):
        raise Fault(5)
    return _push(vm, g[arg])


def _op_storeg(vm, arg):
    g = vm.globals
    if arg >= len(g):
        raise Fault(5)
    st = vm.stack
    if not st:
        raise Fault(2)
    v = st.pop()
    if vm.obs:
        vm.obs.changed(arg, g[arg], v)
    g[arg] = v
    return RUNNING


def _op_loadl(vm, arg):
    st = vm.stack
    i = vm.frames[-1][1] + arg
    if i >= len(st):
        raise Fault(5)
    return _push(vm, st[i])


def _op_storel(vm, arg):
    st = vm.stack
    if not st:
        raise Fault(2)
    v = st.pop()
    i = vm.frames[-1][1] + arg
    if i >= len(st):
        raise Fault(5)
    st[i] = v
    return RUNNING


def _op_pop(vm, arg):
    st = vm.stack
    if not st:
        raise Fault(2)
    st.pop()
    return RUNNING


def _pop_truth(vm):
    st = vm.stack
    if not st:
        raise Fault(2)
    v = st.pop()
    c = v.__class__
    if c is not bool and c is not int and V.type_of(v) != INT:
        raise Fault(10)
    return v


def _op_jmp(vm, arg):
    vm.pc = arg
    return RUNNING


def _op_jz(vm, arg):
    if not _pop_truth(vm):
        vm.pc = arg
    return RUNNING


def _op_jnz(vm, arg):
    if _pop_truth(vm):
        vm.pc = arg
    return RUNNING


def _op_not(vm, arg):
    return _push(vm, vm.truth(not _pop_truth(vm)))


def _op_bool(vm, arg):
    return _push(vm, vm.truth(bool(_pop_truth(vm))))


def _op_pushb(vm, arg):
    return _push(vm, arg != 0)


_FLOAT_FAST = {
    "+": lambda a, b: a + b, "-": lambda a, b: a - b, "*": lambda a, b: a * b, "/": V.fdiv,
    "==": lambda a, b: int(a == b), "!=": lambda a, b: int(a != b), "<": lambda a, b: int(a < b),
    "<=": lambda a, b: int(a <= b), ">": lambda a, b: int(a > b), ">=": lambda a, b: int(a >= b),
}
_CMP_FAST = {                      # format 6: comparisons give bools
    "==": lambda a, b: a == b, "!=": lambda a, b: a != b, "<": lambda a, b: a < b,
    "<=": lambda a, b: a <= b, ">": lambda a, b: a > b, ">=": lambda a, b: a >= b,
}


def _binop(name):
    """ints, and + - * and comparisons on two floats, here; everything else as before."""
    op = BINOPS[name]
    ifn5 = _IBIN[op]
    ffn5 = _FLOAT_FAST.get(op)
    ifn6 = ffn6 = _CMP_FAST.get(op)
    if ifn6 is None:
        ifn6, ffn6 = ifn5, ffn5

    def run(vm, arg):
        st = vm.stack
        if len(st) >= 2:
            a, b = st[-2], st[-1]
            ta, tb = type(a), type(b)
            if ta is int and tb is int:
                try:
                    r = (ifn6 if vm.bools else ifn5)(a, b)
                except DivZero:
                    raise Fault(3)
            elif ta is float and tb is float and ffn5 is not None:
                r = (ffn6 if vm.bools else ffn5)(a, b)
            else:
                return vm._execute_op(name, arg, vm.pc)
            del st[-2:]
            return _push(vm, r)
        return vm._execute_op(name, arg, vm.pc)
    return run


_PYTYPE = {INT: int, FLOAT: float, STR: Str, TIME: Time, BOOL: bool}


def _types_ok(args, ptypes):
    """The quick form of check_types: exact Python types (anything else: the full check)."""
    for a, t in zip(args, ptypes):
        if type(a) is not _PYTYPE[t]:
            return False
    return True


def _op_xcall(vm, arg):
    if arg >= len(vm.bound):
        raise Fault(5)
    _xn, argc, ptypes, ret = vm.prog.externs[arg]
    st = vm.stack
    if len(st) < argc:
        raise Fault(2)
    args = st[len(st) - argc:] if argc else []
    fn = vm.bound[arg]
    if fn is None or not _types_ok(args, ptypes):
        return vm._execute_op("XCALL", arg, vm.pc)      # faults exactly as before
    r = fn(vm, list(args))          # the arguments stay on the stack (roots) meanwhile
    if ret == NONE_TYPE:
        r = 0
    elif ret == FLOAT and type(r) is float:
        if vm.rec:
            vm.rec.result(arg, r)
    elif ret == INT and type(r) is int:
        r = wrap(r)
        if vm.rec:
            vm.rec.result(arg, r)
    else:
        try:
            r = vm.host_value(r, ret)
        except V.ValueFault as f:
            if vm.rec:
                vm.rec.xfault(arg, f.code, r)
            if vm.obs:
                vm.obs.call(arg, list(args), refused=f.code, refused_value=r)
            raise Fault(f.code)
        if vm.rec:
            vm.rec.result(arg, r)
    if vm.obs:
        vm.obs.call(arg, list(args), r)
    if argc:
        del st[len(st) - argc:]
    return _push(vm, r)


# built-ins without faults or text: float(int), abs, min, max (values.call_builtin's rules)
_BUILTIN_FAST = {
    0: lambda a: float(a[0]),
    24: lambda a: wrap(abs(a[0])),
    26: lambda a: a[1] if a[1] < a[0] else a[0], 27: lambda a: a[1] if a[1] > a[0] else a[0],
    28: lambda a: a[1] if a[1] < a[0] else a[0], 29: lambda a: a[1] if a[1] > a[0] else a[0],
}


def _op_builtin(vm, arg):
    fast = _BUILTIN_FAST.get(arg)
    if fast is None:
        return vm._execute_op("BUILTIN", arg, vm.pc)
    ptypes = V.BUILTINS[arg][1]
    argc = len(ptypes)
    st = vm.stack
    if len(st) < argc:
        raise Fault(2)
    args = st[len(st) - argc:]
    if not _types_ok(args, ptypes):
        return vm._execute_op("BUILTIN", arg, vm.pc)
    r = fast(args)
    del st[len(st) - argc:]
    return _push(vm, r)


def _op_pushs(vm, arg):
    cache = vm._strs
    s = cache.get(arg)
    if s is None:
        if arg >= len(vm.prog.strings):
            raise Fault(5)
        s = cache[arg] = Str(vm.prog.strings[arg].encode("utf-8", "surrogateescape"))
    return _push(vm, s)


def _op_neg(vm, arg):
    st = vm.stack
    if not st:
        raise Fault(2)
    v = st.pop()
    if type(v) is int:
        return _push(vm, wrap(-v))
    if type(v) is float:
        return _push(vm, -v)
    st.append(v)
    return vm._execute_op("NEG", arg, vm.pc)


def _op_call(vm, arg):
    funcs = vm.prog.funcs
    if arg >= len(funcs):
        raise Fault(5)
    _n, argc, nlocals, off = funcs[arg]
    if len(vm.frames) >= vm.max_frames:
        raise Fault(6)
    st = vm.stack
    base = len(st) - argc
    if base < 0:
        raise Fault(2)
    for _ in range(nlocals - argc):
        _push(vm, 0)
    vm.frames.append([vm.pc, base])
    vm.pc = off
    return RUNNING


def _op_ret(vm, arg):
    st = vm.stack
    if not st:
        raise Fault(2)
    v = st.pop()
    ret_pc, base = vm.frames.pop()
    del st[base:]
    if not vm.frames:
        vm.ret_value = v
        vm.finish()
        return DONE
    vm.pc = ret_pc
    return _push(vm, v)


def _op_ret0(vm, arg):
    ret_pc, base = vm.frames.pop()
    del vm.stack[base:]
    if not vm.frames:
        vm.ret_value = 0
        vm.finish()
        return DONE
    vm.pc = ret_pc
    return _push(vm, 0)


_FAST = {_OPC["PUSH"][0]: _op_push, _OPC["PUSH8"][0]: _op_push, _OPC["PUSHF"][0]: _op_push,
         _OPC["LOADG"][0]: _op_loadg, _OPC["STOREG"][0]: _op_storeg,
         _OPC["LOADL"][0]: _op_loadl, _OPC["STOREL"][0]: _op_storel, _OPC["POP"][0]: _op_pop,
         _OPC["JMP"][0]: _op_jmp, _OPC["JZ"][0]: _op_jz, _OPC["JNZ"][0]: _op_jnz,
         _OPC["NOT"][0]: _op_not, _OPC["BOOL"][0]: _op_bool, _OPC["PUSHB"][0]: _op_pushb,
         _OPC["XCALL"][0]: _op_xcall, _OPC["BUILTIN"][0]: _op_builtin, _OPC["PUSHS"][0]: _op_pushs,
         _OPC["NEG"][0]: _op_neg, _OPC["CALL"][0]: _op_call, _OPC["RET"][0]: _op_ret,
         _OPC["RET0"][0]: _op_ret0}
for _name in BINOPS:
    if _name != "CONCAT":
        _FAST[_OPC[_name][0]] = _binop(_name)
