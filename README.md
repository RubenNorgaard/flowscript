# FlowScript

FlowScript is a small event-driven language for the **flow control** of a bigger system.
The system software (C firmware, a Python service, …) stays fixed and stable; the logic
is written in FlowScript, compiled to compact bytecode and downloaded to the device.

The language is designed so that **every statement is one flowchart node** and **every
condition is a logic-gate circuit**. Script and flowchart are two views of the same
model, so you can edit either one.

```
 ┌────────── source (.fs) ──────────┐       ┌───────── flowchart ─────────┐
 │ state driving:                   │       │      ⬡ on report             │
 │   on report:                     │ parse │            │                 │
 │     if speed > LIMIT and not low:│ ────▶ │  [speed>LIMIT]─┐             │
 │       send_position(2)           │ ◀──── │  [low]─NOT─────AND──▶ ◇ yes  │
 │                                  │ format│            ▱ send_position(2)│
 └──────────────────────────────────┘       └──────────────────────────────┘
                 │ compile
                 ▼
 bytecode (.fsb) ──▶  C VM (firmware)   flowscript.c, no malloc, ~20 KB Thumb-2
                 └─▶  Python VM          reference implementation + debugger
```

## Quick start

```sh
python3 -m flowscript debug examples/gps_tracker.fs     # 3-view debugger in the browser
python3 -m flowscript compile examples/gps_tracker.fs   # -> examples/gps_tracker.fsb
python3 -m flowscript disasm examples/gps_tracker.fsb
python3 -m flowscript run examples/gps_tracker.fs examples/gps_tracker.scenario
python3 -m flowscript fmt examples/gps_tracker.fs       # canonical formatting
python3 -m flowscript mermaid examples/gps_tracker.fs   # Mermaid flowchart export
python3 -m flowscript size examples/gps_tracker.fs      # where the bytes go + RAM needed
python3 -m flowscript params examples/gps_tracker.fs    # the settings a script takes
python3 -m flowscript ast examples/gps_tracker.fs       # the visual model as JSON
cat /dev/ttyACM0 | python3 -m flowscript view app.fs > run.log   # follow a device live (+ save)

cd c && make && ./fsrun ../examples/gps_tracker.fsb ../examples/gps_tracker.scenario
```

Requirements: Python 3.9+ (stdlib only), any C99 compiler. No other dependencies.

## Using FlowScript from Python

```sh
pip install flowscript-vm          # imports as `flowscript`; adds the `flowscript` command
```

A Python service can compile scripts, run them (from source or bytecode) and draw them:

```python
import time
import flowscript

program = flowscript.compile(source)          # flowscript.CompileError(.line, .col) on errors
for w in program.warnings:                     # compiles, but probably not as intended
    print(w.line, w.message)

machine = flowscript.Machine(
    program,                                   # or bytecode: flowscript.load(path_or_bytes)
    externs={"diag": diagnostics.__setitem__}, # one Python callable per `extern`
    params={"stop_pct": 2.5},                  # the script's `param` settings (default: theirs)
    clock=time.time,                           # what now() returns (seconds, or a datetime)
    on_event=lambda name, args: ...,           # every raise_event
    on_log=lambda level, message, template, values: log.log(LEVELS[level], message),
                                               # every log statement (warning "x is {x}")
    on_fault=lambda fault: log.warning(fault), # also kept in machine.faults
)
machine.start()                                # on boot, then enter the initial state
machine.send("tick")                           # post an event and run until idle
machine.advance(1000)                          # let timers run for 1 s (or run them yourself:
                                               #   on_timer=... and machine.timer_expired(name))
machine.state                                  # "trading"
machine["aggression"], machine.globals         # variables by name

data = program.to_bytes()                      # the .fsb image the C VM runs; program.save(path)
```

### Parameters

A script declares the settings it can be configured with, with their types, defaults,
ranges, help and the rules they must keep. One image then runs with any configuration:

```flowscript
# a daily loss of this much of the capital stops the trading (%)
param float stop_pct = 2.0 in 0.0..100.0
param int calm_for = 60s in 1s..1h      # calm this long before quoting
param str venue = "lead"

require stop_pct > 0 or venue == "paper": "a live venue needs a stop"
```

The script reads them by name, like constants (functions too, and in log messages:
`{stop_pct}`), and cannot assign them. The host reads `program.params`
(`Param(name, type, default, lo, hi, help)`) and `program.rules`, for a settings form or a
`--help`, and changes them in one go:

```python
try:
    machine.set_params(stop_pct=3.0, venue="lead2")   # all or nothing
except flowscript.ParamError as e:
    print("rejected:", e.message)               # a value out of range, a broken rule, a wrong type
machine.run()                                   # once started, a change queues the event `params`
```

A state that cares handles `on params:`; the values are already in place. The compiler
checks the defaults against every range and rule, so they are always a valid
configuration. Parameters are part of snapshots and recordings, and `reset()` keeps them.
On the command line: `flowscript params FILE` lists them and
`flowscript run FILE --param stop_pct=3` sets them.

Values cross the boundary as plain Python: `int`, `float`, `str` and timezone-aware
`datetime` for FlowScript's `time`. The Python VM is the reference implementation: a
program behaves exactly as on the C VM, including faults (a faulting handler is aborted
and reported; the machine carries on).

### Snapshots and remote viewing

The VM is deterministic, and the Python and C VMs are bit-identical, so a running
program can be followed elsewhere from its inputs alone (events, ticks, extern results,
clock reads): a few bytes per input. A viewer that has the same program re-runs them and
sees everything: the current state, every variable, every log line.

```python
frames = []
machine = flowscript.Machine(program, externs=..., record=frames.append)   # or a socket's send
machine.start()
...
machine.record_keyframe()                      # now and then: where a late viewer can join

viewer = flowscript.Replay(program, on_log=lambda lv, msg, *_: print(lv, msg))
viewer.feed(b"".join(frames))                  # bytes as they arrive, in any chunks
viewer.state, viewer["aggression"]
svg = flowscript.to_svg(program, view="states", state=viewer.state)

snap = machine.snapshot()                      # state, variables, timers: a few dozen bytes
other = flowscript.Machine(program, externs=...)
other.restore(snap)                            # continues exactly where it was
```

A recording is tied to its image by the image's CRC-32, and a `-g` image (with names) is a
different image from the stripped one. `Replay(program)` with a program compiled from
source follows either: it takes the image the recording names. Given bytes, it replays
exactly those, so give it the bytes the device loaded. The formats are in SPEC section 10.

### Following a device: `flowscript view`

A device usually has one console, so the C VM's recording shares it with everything else:
one `#FS:<hex>` line per frame (SPEC 10.4), written by `fs_record_text()` in the record
sink (see *Embedding the C VM*). `flowscript view` reads that output from a pipe, so it
needs no serial library, and shows the program live in the browser: the state diagram
with the current state, every variable with a sparkline, log statements, faults, raised
events, extern calls and the device's other console lines, with a timeline to go back to
any point.

```sh
# the port, raw and without echo (stty and cat share one open port: macOS and Linux alike)
(stty raw -echo; cat) < /dev/cu.usbmodem1 | flowscript view app.fs > run1.log

flowscript view app.fs run1.log          # later: the same page, from the saved copy
flowscript replay app.fs run1.log        # or the trace, as text
```

When stdout is redirected, `view` writes its input there as it arrives, with `#T:<ms>`
lines giving the arrival time, so `> FILE` keeps a timestamped copy (`tee` keeps a raw
one). A viewer that starts while the device runs joins at its next keyframe: call
`fs_record_keyframe()` every few seconds. If the device runs bytecode that was not
compiled from FILE.fs, the page says so (the image hashes differ); `--image DEVICE.fsb`
replays that image and keeps FILE.fs for the diagram. Reading a binary recording works
too, and `flowscript replay FILE.fs REC|-` reads both formats.

Given the port itself instead of a pipe (`flowscript view app.fs /dev/cu.usbmodem1`), the
viewer also talks to a device that runs the device runtime (FSD.md section 7, esp/): a
parameter's value in the variables list can be clicked and changed while the program runs
(the viewer sends `params NAME VALUE`, and the device's answer, `#FR ok` or why it refused,
shows in the events), a viewer that starts while the program runs asks it for a keyframe,
and a board that resets or is unplugged is picked up again when it comes back.

**Monitor mode.** A recording replays the run, so the viewer needs the device's exact
image: the same bytecode, from the same compiler. For watching a device that is more than
needed. With `fs_set_observe_sink()` instead of (or besides) `fs_set_record_sink()` the VM
streams what happens rather than its inputs (SPEC 10.5): state changes, the variables a
handler changed, handlers run with their arguments, log statements, raised events,
extern calls with their results, faults. `flowscript view` shows that directly: the
source only names the variables (numbered in declaration order, so any compiler's build
of it fits) and draws the diagrams. You lose what only a re-run can show (stepping,
locals, timers); switch the sink back to a recording to debug.

| | recording (debug) | observations (monitor) |
|---|---|---|
| the viewer needs | the device's exact image | the source (any compiler) |
| shows | everything, re-run: also stepping, locals, timers | state, variables, handlers, logs, events, calls, faults |
| C sink | `fs_set_record_sink` | `fs_set_observe_sink` |
| Python | `Machine(record=...)`, `Replay` | `Machine(observe=...)`, `Monitor` |

### Upgrading scripts to 0.10: bool

0.10 adds the type `bool`. Comparisons and `and`/`or`/`xor`/`not` give one, and a
condition must be one, so an int is no longer a truth value. `flowscript migrate FILE.fs
[-w]` (or `flowscript.migrate(source)`) rewrites a script:

* an int variable or function that only holds or returns truth values (`int busy = 0`,
  `busy = x > 3`, `return a and b`) and is only used as one becomes a `bool`, and
  `busy == 1` / `busy != 0` become `busy`, `busy == 0` becomes `not busy`;
* any other int used as a condition is compared: `if count:` becomes `if count != 0:`;
* a truth value used as a number is converted: `n = n + (a > b)` becomes
  `n = n + int(a > b)`.

What the host sees (extern and event signatures, parameters, function parameters) is left
as it is; change those by hand when the host side changes too. Hosts can keep passing
ints: where the program expects a bool, the VMs take an int (non-zero is true), and an int
the program expects may be given as a bool. Bytecode is now format 6; 0.10 still loads
and runs format-5 images unchanged, so deployed images keep working.

### Upgrading scripts from 0.1

0.2 dropped `any_state`: only states handle events, `on boot` lives in the initial state,
and functions can return several results instead. `flowscript.migrate(source)` (or
`flowscript migrate FILE.fs [-w]`) rewrites a 0.1 program: `on boot` moves into the
initial state and each shared handler is copied into the states that didn't override it.
It returns notes on what may behave differently, chiefly timers started from
`any_state`, which now stop when their state is left. Bytecode is format version 3:
recompile `.fsb` files.

### Host profiles: does a script fit its host?

A host profile (`.fsh`) lists the externs and events a host offers, in FlowScript, with
their documentation (SPEC 11). Check a script against it before you deploy it:

```flowscript
flow tracker_firmware
# Battery voltage in millivolts.  @read
extern battery_mv() -> int
# Send the current position to the server.  @action
extern send_position(int reason)
# The user button was pressed.
event button
```

```
$ flowscript check gps_tracker.fs --host hosts/tracker.fsh
gps_tracker.fs fits tracker_firmware
$ flowscript check typo.fs --host hosts/tracker.fsh
typo.fs: line 9: the host has no extern battery_mV (did you mean battery_mv?)
typo.fs: line 10: extern send_position(int reason, int now): the host has send_position(int reason)
```

```python
host = flowscript.HostProfile.load("hosts/tracker.fsh")
host.check(program)              # [] or [Problem(line, message), ...]
host.externs["battery_mv"]       # Extern(name, params, returns, kind, doc, line)
```

An extern's tag says how a runner outside the host provides it: `@read` returns a value
the host knows, `@action` hands a call to the host, `@pure` depends on its arguments
alone. Events a script raises itself (`raise_event`) need no host.
`examples/hosts/tracker.fsh` is the profile of the tracker example.

### Running many scripts: `fsd`

`fsd` is a small C daemon that runs many programs at once on one Unix socket.
* It keeps each runner's state across restarts, using snapshots.
* It binds externs by their kind in the host profile: values pushed by adapters (`@read`),
  calls pushed to them (`@action`), its own library (`@pure`), and a per-runner table
  (`@store`).
* It runs on wall time, or in lock-step with an engine.

See [FSD.md](FSD.md).

```
make -C c fsd && c/fsd -d /var/lib/fsd -s /run/fsd/fsd.sock &
export FSD_SOCKET=/run/fsd/fsd.sock
flowscript ctl deploy trk examples/gps_tracker.fs --host examples/hosts/tracker.fsh --start
flowscript ctl set '*' battery_mv = 3900
flowscript ctl post trk ignition 1
flowscript ctl status trk
flowscript ctl tail trk | flowscript view examples/gps_tracker.fs    # follow it live
```

```python
from flowscript.daemon import Client, Adapter
client = Client()                          # $FSD_SOCKET
client.deploy("m1", source, host=flowscript.HostProfile.load("shop.fsh"))
client.clock("m1", "external")             # lock-step: time moves on run()
client.start("m1")
engine = Adapter()                         # receives every runner's actions
engine.set("*", "fair", value=101.5)
engine.post("*", "tick")
for a in engine.run(now):                  # [Action(runner, name, args)]
    place(a)
```

### Profiles and decision maps

A recording holds a run's inputs, so replaying it step by step gives exact counts, with
nothing added to the device or the daemon:

```
$ flowscript run examples/gps_tracker.fs examples/gps_tracker.scenario --record run.rec
$ flowscript profile examples/gps_tracker.fs run.rec --svg heat.svg
handler                              runs instructions      avg      max faults
driving.on report                       5          125     25.0       33      0
...
largest run: 33 instructions, 0.3% of the budget (10000)
decisions:
  line 90: if speed > LIMIT  (5 times)
      yes: speed > LIMIT                          3   60.0%
      yes: speed > LIMIT / 2 xor not batte        2   40.0%
      else                                        0    0.0%
never ran: driving.on fix_timeout, theft.on no_fix, theft.on fix_timeout
```

* The report lists each handler's runs and instructions, with the headroom left in the
  per-handler budget, and each function's calls.
* It counts extern calls and shows how every `if`/`elif` chain decided.
* It lists what never ran.
* `--svg` draws the flowchart with each node's count, the yes/no counts on decisions,
  and what never ran dimmed.

From Python: `prof = flowscript.profile(source, recording)` and
`flowscript.to_svg(source, heat=prof.heat)`. A recording can come from
`Machine(record=)`, the C VM, a device's `#FS:` console lines, or
`flowscript ctl tail R record`. `fsd` also keeps the same per-handler counts live for
every runner: `flowscript ctl profile R`.

### Scripts on an ESP32

`esp/` holds an ESP-IDF component that runs one program on an ESP32-C6, -C3 or -S3
dev kit. You can deploy, configure and watch it over the USB console, with no reflash:

```
flowscript device --port /dev/cu.usbmodem101 deploy app.fs --board esp32c6-devkitc-1
flowscript device --port /dev/cu.usbmodem101 params period 250
flowscript device --port /dev/cu.usbmodem101 status
```

The board offers `led`, `gpio_write`, `gpio_read`, `gpio_watch`, `adc_mv` and
`deep_sleep` (the program sleeps and resumes with its state and timers), and the events
`button`, `gpio` and `wake` (`flowscript/boards/esp32_devkit.fsh`). Scripts can also use
Bluetooth LE: as a peripheral with the Battery Service or their own services, as a beacon,
or as a central that scans and connects (`ble_*`, examples in `examples/ble/`). The
board keeps a list of Wi-Fi networks in flash and connects to them on its own (`wifi_*`;
`examples/wifi/wifi_setup.fs` manages the list from a phone over BLE). Once it is on Wi-Fi and
has a token, `flowscript device --net NAME.local ...` and `flowscript view app.fs
tcp://NAME.local` work as they do over USB. Scripts call web servers with
`http_request(method, url, headers, body)` and get `http_done(id, status, body)`, with JSON
bodies as `json` values (https with the common root certificates; API keys stay on the board
as secrets, `${NAME}`; `examples/http/weather.fs`). `deploy` checks the
script against the board first. The device writes the new image to the slot that isn't
running and switches only if the image loads and binds. Parameters survive reboots and
deploys. `flowscript.device.Device` does the same from Python. `make -C c fsdev-sim` builds
the same runtime for the desktop (`--sim DIR` instead of `--port`). See esp/README.md.

### Flowcharts as SVG

```python
svg = flowscript.to_svg(program)                          # the flowchart
svg = flowscript.to_svg(program, view="states")           # the state diagram
svg = flowscript.to_svg(program, state=machine.state,     # highlight the live state
                        width="100%")                     # scale to the container
svg = flowscript.to_svg(program, only="state:trading")    # one piece of the flowchart
svg = flowscript.to_svg(program, only="funcs", layout="column")  # stacked, for narrow pages
```

`program.interface()` lists the program's names, for building such a page or checking a
script against a host: `params`, `externs`, `events` (declared ones), `timers`, `consts`,
`vars`, `states` (the initial one first), `funcs`, and per state `state_vars` and
`handlers` (event names, matching `only="on:STATE.EVENT"`). A program loaded from bytecode
has no constants and, without debug info, no variable names.

`only=` draws one piece of the flowchart, so a page can show it in tabs or sections:
`"decls"` (the system interface card), `"funcs"` (every function), `"func:NAME"`,
`"state:NAME"` (one state with its variables and handlers) or `"on:STATE.EVENT"` (one
handler). `layout="column"` stacks a section's functions or handlers instead of laying them
side by side.

The result is a self-contained `<svg>` string: inline it in a page (in a Django template:
`{{ svg|safe }}`) or save it as a file. It has no scripts and no external references.
Its colours are CSS variables (`--fs-bg`, `--fs-fg`, `--fs-accent`, ... see
`flowscript.svg.THEMES`) that the page may override, and `theme="auto"` (the default)
follows `prefers-color-scheme` and a `data-theme="light"`/`"dark"` attribute on an
ancestor such as `<html>`; `theme="dark"`/`"light"` fix it. Nodes carry `data-line` (the
source line) and states `data-state`, for pages that add their own interaction.

## The language in one page

```flowscript
flow tracker version 3          # name + version are stored in the bytecode

extern gps_speed() -> int       # functions the host provides (bound by name at load)
extern send_position(int reason, str note)   # no '-> type': returns nothing
event ignition(bool active)     # events the host raises (up to 8 typed args)
timer report                    # VM-managed timer; also an event called "report"
const LIMIT = 90                # compile-time constant (any type)
param int max_reports = 100 in 1..1000   # a setting the host gives (read-only, typed, checked)
require max_reports >= 10: "keep at least 10 reports"   # a rule the settings keep
int reports = 0                 # global variables: int, float, bool, str, time
time since = time(2026, 1, 1)

func notify(int reason, int count) -> int, int:   # sub-process: sees params, consts, externs, not globals
  send_position(reason, "report " + str(count))
  return count + 1, reason      # several results go back to the handler

initial state parked:           # the program starts here (required with 2+ states)
  on boot:                      # runs once at start, before parked is entered
    since = now()               # the host's clock

  on enter:
    start report every 30s      # time units: ms, s, min, h

  on ignition(active):
    if active:
      goto_state driving        # ends the handler; runs exit/enter handlers

state driving:                  # only states handle events: a state lists all it reacts to
  int slow_reports = 0          # state variable: only visible here, reset on each entry
  int last_reason = 0

  on enter:
    start report every 30s      # same period: the timer keeps running across the transition

  on report:
    float kmh = gps_speed() * 1.0   # local variable; ints promote to float
    if kmh > LIMIT and not reports > max_reports:
      warning "speeding: {kmh} km/h, limit {LIMIT}"   # a log message: the host formats it
      reports, last_reason = notify(2, reports)   # several results, assigned in order
    elif kmh == 0 and now() - since > 10min:
      raise_event ignition(false)   # queued for the script + host notified
    else:
      slow_reports = slow_reports + 1
      reports, last_reason = notify(1, reports)

  on params:                    # the host changed the settings (they are already in place)
    slow_reports = 0
```

Blocks are defined by indentation, as in Python: a header line ends with `:` and its
body is indented below it (the formatter uses 2 spaces; tabs are rejected). `pass`
marks an empty block. One statement per line, so every line is one flowchart node.

Six types — `int` (int32), `float` (double), `bool` (`true`/`false`), `str`, `time` (UTC,
ms) and `json` (below) — checked at compile time, with int → float promotion and nothing else implicit
(conditions are bools: `if count != 0:`, and `int(b)` turns a bool into 1 or 0); built-in conversions
(`int() float() str() time()`), string (`len substr find`), time (`now date year … weekday`)
and math functions (`abs min max floor ceil round sqrt exp log pow`). Statements:
Settings come in as parameters (`param`, with `require` rules; see above).
`if/elif/else`, `while`, `for`, `goto_state`, `raise_event`, `start/stop`, `return`, log messages
(`warning "x is {x}"`: the host gets a template and the values, so they work in every build), functions
(with several results: `a, b = f(x)`),
and the operators `or xor and not == != < <= > >= | ^ & << >> + - * / % ~`. That is the
whole language. See [SPEC.md](https://github.com/RubenNorgaard/flowscript/blob/main/SPEC.md) for the exact semantics and the bytecode format.

A `json` value holds structured data: null, bools, numbers, strings, arrays and objects.

```flowscript
json reading = {"device": "d1", "temp": temp, "tags": ["garden"], "meta": {}}
reading["meta"]["owner"] = name         # missing objects on the way are created
append(reading["tags"], "outside")
for tag in reading["tags"]:             # a for loop: entries of an array, keys of an object
  info "tag {tag}"
float t = float(reading["temp"])        # out of json it is explicit
json reply = json_parse(text)           # and json_text(reading) gives its text
if reply["status"]["code"] == 200:      # a missing key gives null, so this is safe
  info "accepted"
```

json values are values, not references: `b = a` copies, so changing `b` never changes
`a`. They compare deeply with `==`, and `has get keys kind len remove` work on them (SPEC
3.3). Externs and events can take and return json (`extern http_get(str url) -> json`,
`event reply(json doc, int status)`): a Python host passes and gets plain `None`, `bool`,
numbers, `str`, `list` and `dict`; a C host hands over JSON text and reads values in place
(below, SPEC 7.3).

Strings and json values made at run time share one block of memory inside the VM
(`FS_MEM_BYTES`, default 1152 bytes; 32 KB on the ESP32 boards; `FS_STR_BYTES` before 0.15):
any size and any number of them, as long as the ones in use fit. When it is full, the VM
reclaims what nothing refers to and compacts the rest. There is no heap, and running out
is a fault like any other. `examples/pct_pid.fs` is a
larger program (a PID-steered market-making controller) using floats and times.

| Statement | Flowchart symbol |
|---|---|
| `on EVENT` | event (hexagon) |
| `state S` | state container (each state holds every handler it runs) |
| `x = …`, `var x = …` | process (rectangle) |
| state `var` | "state variables" card inside the state container |
| `extern_fn(…)` | I/O (parallelogram) |
| `func_name(…)` | predefined process (double-sided rectangle) |
| `if` / `elif` / `else` | decision (diamond) fed by a logic-gate tree |
| `while`, `for` | decision with a back edge |
| `and` `or` `xor` `not` | AND / OR / XOR / NOT gates |
| `goto_state S` | state transition (red terminator) |
| `raise_event E` | signal (flag) |
| `warning "x is {x}"` (`debug` `info` `warning` `error`) | I/O, outlined by level: a log message for the host |
| `start` / `stop` | timer (hourglass) |
| `return` | terminator |
| `# comment` | annotation (attached to the node below it) |

## The debugger (3 views)

`python3 -m flowscript debug FILE.fs` opens a browser page with

1. **FlowScript source** – editable, syntax highlighted, click the gutter for breakpoints.
2. **Bytecode** – disassembly with the current instruction and the instructions of the
   current statement highlighted.
3. **Flowchart** – the executing node is highlighted; conditions are drawn as logic
   gates that turn green/red as their inputs are evaluated. A *States* tab shows the
   state machine derived from the `goto_state`s.

Hovering in any view highlights the corresponding parts of the other two.
Stepping: *Step instr* (F7), *Step node* (F11), *Step over* (F10), *Step out*
(Shift+F11), *Finish* handler, *Run* to idle/breakpoint (F5). Post events with
arguments, advance time with *Tick*, set the return values of the host functions
(“host stubs”), and edit globals live.

**Visual editing:** tick *edit* in the flowchart pane. Click any node to edit it in the
inspector, use the `+` handles on the edges to insert nodes, wrap any condition input in
`NOT` / `AND` / `OR` / `XOR`, add handlers, functions, states and declarations. Every
change regenerates the script (and recompiles), so the two views never diverge.

## Embedding the C VM

```c
#include "flowscript.h"

static fs_vm vm;                                    /* static, no heap */

static fs_value x_gps_speed(fs_vm *vm, const fs_value *a, int n, void *u) { return fs_int(gps_speed_kmh()); }
static fs_value x_send(fs_vm *vm, const fs_value *a, int n, void *u) {
    modem_send(a[0].as.i, fs_str(vm, a[1], NULL));  /* a str argument: valid during the call */
    return fs_int(0);                               /* ignored: send_position returns nothing */
}
static int64_t utc_ms(fs_vm *vm, void *u) { return rtc_unix_ms(); }   /* now() */

void logic_init(const uint8_t *image, size_t len) {
    if (fs_load(&vm, image, len) != FS_OK) { /* reject download, keep old logic */ }
    fs_bind(&vm, "gps_speed", x_gps_speed);
    fs_bind(&vm, "send_position", x_send);
    fs_set_clock(&vm, utc_ms);
    /* ... bind every extern; fs_unbound(&vm) names any you forgot ... */
    fs_start(&vm);
    fs_run(&vm, 100000);
}

void on_ignition(int on) {                         /* firmware event -> script */
    fs_value arg = fs_bool(on);                     /* fs_int(), fs_float(), fs_time(), fs_cstr("text") */
    fs_post(&vm, fs_event_id(&vm, "ignition"), &arg, 1);
    fs_run(&vm, 100000);
}

void every_10ms(void) { fs_tick(&vm, 10); fs_run(&vm, 100000); }
```

`fs_tick` is the simple option. For low-power firmware, let the hardware run the
timers instead, so the CPU sleeps until something is actually due:

```c
static void on_timer(fs_vm *vm, int timer, int start, int32_t ms, int periodic, void *u) {
    if (start) hw_timer_arm(timer, ms, periodic);   /* RTC alarm, LPTIM, RTOS timer, ... */
    else       hw_timer_cancel(timer);
}

void main_loop(void) {                              /* or an RTOS task */
    for (;;) {
        int timer;
        sleep_until_interrupt();                    /* timer ISRs only record what fired */
        while (hw_timer_pop_expired(&timer))
            fs_timer_expired(&vm, timer);           /* ignored if the script stopped it */
        fs_run(&vm, 100000);
    }
}

/* in logic_init, before fs_start(): */
fs_set_timer_handler(&vm, on_timer);
```

A recording streams the VM's inputs to the host in small pieces (no frame buffer needed),
and `fs_snapshot` / `fs_restore` save and resume the state, e.g. across deep sleep with
RAM off:

```c
static void on_record(fs_vm *vm, const uint8_t *data, int len, int end, void *u) {
    uart_write(data, len);                  /* end = 1: the frame is complete */
}

/* or on a console shared with other output, as '#FS:' lines for `flowscript view`: */
static void on_record_text(fs_vm *vm, const uint8_t *data, int len, int end, void *u) {
    static int in_frame;
    char line[FS_RECORD_TEXT_MAX];
    console_write(line, fs_record_text(data, len, end, &in_frame, line));
}

/* in logic_init, before fs_start(): */
fs_set_record_sink(&vm, on_record);     /* or fs_set_observe_sink(&vm, on_record_text):
                                           monitor mode, no image needed by the viewer */
/* in the main loop, now and then while idle: where a viewer can join */
fs_record_keyframe(&vm);

/* before deep sleep, while idle: */
static uint8_t snap[256];
int n = fs_snapshot(&vm, snap, sizeof snap);          /* n > sizeof snap: too small */
flash_write(SNAP_ADDR, snap, n);
/* after waking: fs_load(...), bind, then instead of fs_start(): */
fs_restore(&vm, flash_ptr(SNAP_ADDR), n);
```

Recording costs about 2 KB of code (`-DFS_NO_RECORD` leaves it out); snapshots about
2 KB, and only if called.

Log statements (`warning "battery at {mv} mV"`) reach the host as a template and typed
values; the VM never builds the text, so they work in the smallest build. Render them, or
ship the template's position in the image and the raw values to be formatted elsewhere:

```c
static void on_log(fs_vm *vm, int level, const char *tmpl, uint16_t len,
                   const fs_value *v, int n, void *u) {
    char line[128];
    fs_format_log(vm, tmpl, len, v, n, line, sizeof line);   /* "battery at 3412 mV" */
    uart_printf("[%d] %s\n", level, line);
}

/* in logic_init: */
fs_set_log_handler(&vm, on_log);
```

Parameters are set by number (`fs_param_id`), all at once, while no handler runs; a
rejection changes nothing and says why:

```c
int ids[2] = { fs_param_id(&vm, "stop_pct"), fs_param_id(&vm, "venue") }, why;
fs_value v[2] = { fs_float(3.0), fs_cstr("lead2") };
switch (fs_set_params(&vm, ids, v, 2, &why)) {
case FS_OK:        fs_run(&vm, 100000); break;     /* 'on params' runs (after fs_start)   */
case FS_ERR_RANGE: report("%s out of range", fs_param_name(&vm, why)); break;
case FS_ERR_RULE:  report("%s", fs_rule_message(&vm, why)); break;
default:           report("rejected (%d)", why); break;   /* wrong type, no room, ...     */
}
```

`fs_param_count`, `fs_param_name`, `fs_param_type`, `fs_param_default`, `fs_param_range`
and `fs_param_help` describe them (e.g. for a settings protocol); call `fs_set_params`
before `fs_start` to configure the program before it boots. `FS_MAX_PARAMS` (default 16;
the compiler allows 64) sizes the VM for them.

Like every VM call, `fs_timer_expired` and `fs_run` must not interrupt a running
`fs_run`, so call them from one task or the main loop, not directly from an ISR.
A timer belongs to the state whose handler started it and stops automatically when
that state is left; in this mode the VM then calls `on_timer(..., start = 0, ...)`.

**json** (SPEC 7.3). A json argument or result is handed over as JSON text, which the VM
parses into its memory (invalid text: fault 13), or as a scalar; the host reads the json
it is given in place with the `fs_json_*` accessors (or `fs_format()` for its text):

```c
static fs_value x_http_get(fs_vm *vm, const fs_value *args, int argc, void *user)
{
    return fs_jsontext(response_body);            /* extern http_get(str url) -> json */
}

static fs_value x_publish(fs_vm *vm, const fs_value *args, int argc, void *user)
{                                                 /* extern publish(json body) */
    fs_value temp = fs_json_get(vm, args[0], "temp");      /* FS_NULL if missing */
    int i, n = fs_json_len(vm, fs_json_get(vm, args[0], "tags"));
    ...
}

fs_value doc = fs_jsontext("{\"status\": 200, \"items\": [1, 2]}");
fs_post(&vm, fs_event_id(&vm, "reply"), (fs_value[]){doc, fs_int(200)}, 2);
```

A json global reads as an `FS_JSON` value (`FS_NULL` for null, or a scalar) through
`fs_global()`. Images with json in a signature are format 8; others keep their format.

See [`c/flowscript.h`](https://github.com/RubenNorgaard/flowscript/blob/main/c/flowscript.h) for the full API and `c/fsrun.c` for a complete
host. The loader validates the whole image and every run-time operand, faults abort only
the current handler, each handler has an instruction budget, and a script that keeps
itself busy forever (e.g. two states whose `enter` handlers `goto_state` each other) is stopped
after 256 handler runs in a row. A bad download can therefore never take down the
firmware.

## Repository layout

```
SPEC.md                 language + bytecode specification (normative)
FSD.md                  fsd, the runner daemon, and fsdev (devices): protocol and behaviour
pyproject.toml          the Python package (pip install flowscript-vm)
flowscript/             Python toolchain
  api.py                host API: compile(), load(), Machine, Replay
  record.py             snapshots, recordings, replay (SPEC 10)
  observe.py            monitor mode: observation streams, Monitor (SPEC 10.5)
  transport.py          recordings as '#FS:' text lines on a shared console (SPEC 10.4)
  svg.py                SVG flowcharts and state diagrams (to_svg)
  hostprofile.py        host profiles and `flowscript check` (SPEC 11)
  daemon.py             the fsd client, adapter and `flowscript ctl` (FSD.md)
  profiler.py           profiles and decision maps of a recorded run (flowscript profile)
  device.py             deploy to / configure / watch a device (flowscript device)
  boards/               host profiles of the supported boards
  lexer.py parser.py    source -> AST (= visual model, JSON)
  printer.py            AST -> canonical source
  compiler.py           AST -> bytecode + debug info
  bytecode.py           .fsb format, opcodes, disassembler
  vm.py                 reference VM
  runner.py             scenario runner (canonical trace format)
  mermaid.py            Mermaid export
  debugger/             3-view web debugger (server + static UI)
  view/                 flowscript view: follow a device live, or a saved run (server + page)
c/                      C VM (flowscript.c/.h), fsrun CLI, fsd daemon, fsdev device
                        runtime (+ fsdev-sim), Makefile
esp/                    ESP-IDF component and example firmware (esp/README.md)
examples/               example programs + scenarios; hosts/: host profiles
tests/                  unit tests, round-trip tests, C/Python conformance, fuzzing
```

## Tests

```sh
python3 -m unittest discover -s tests     # compiler, VM, round trip
cd c && make test                         # C API test + C/Python conformance (normal, ASan/UBSan,
                                          #   and the reduced FS_NO_* builds)
cd c && make fuzz                         # corrupt-image fuzzing against the ASan build, and
                                          #   json_parse in C against Python (tests/fuzz_json.py)
python3 tests/fuzz_c.py --runner fsrun-min  # ... or against a reduced build
python3 c/codesize.py                     # VM code size for every switch combination
cd c && make size                         # code size of the VM
```

C VM footprint (default sizes): **about 35 KB** of code for Cortex-M4, or 23 KB without
json (`FS_NO_JSON`) (`-Os`, Thumb-2, what a `--gc-sections` link keeps, measured with
`c/codesize.py`; v1, ints only, was 6.6 KB), plus the C library's double-precision routines
(soft-float on a Cortex-M4) and `floor ceil sqrt exp log pow fmod`; no data/bss of its own;
a `fs_vm` struct of 6,360 bytes RAM on a 32-bit target with the default `FS_*` macros in `flowscript.h`. Most of
that is headroom: see below. Build with `-ffp-contract=off` (fused multiply-add would
change float results) and link `-lm`.

Inside the VM a value is stored as a payload cell (8 bytes: a double or an int64 time
fits) plus a 1-byte type tag kept in a separate array, so each global, stack slot and
queued event argument costs 9 bytes rather than the 16 a tagged struct would take after
padding. Hosts never see this: the API passes `fs_value` structs.

### Feature switches

Define these when building the C VM to leave out what your programs never use:

| Switch | Leaves out | Still works |
|---|---|---|
| `FS_NO_FLOAT` | `float` values, the float built-ins, soft-float and libm | everything else; no `-lm` needed |
| `FS_NO_TIME` | `time` values, `now()` and the date built-ins | `start t every 30s` (timers are not times) |
| `FS_NO_STR` | strings made at run time: `+` on strings, `str()`, `substr()`, `str` results and event arguments from the host, the string memory | string literals, e.g. `log("started", 3)`, `len()` and `find()` on them |
| `FS_NO_TEXT` | text conversion of floats and times in scripts: `str(float)`, `str(time)`, `float("...")`, `time("...")` | both types and all their arithmetic; `int` to and from text |
| `FS_NO_JSON` | `json` values (image formats 7 and 8): about 13 KB of code (also left out by `FS_NO_STR` and `FS_NO_FLOAT`) | everything else |

`FS_MEM_BYTES` sets the memory for strings and json (at most 131068) and `FS_JSON_DEPTH`
(default 16) how deeply json may nest; the C VM's stack use while it copies, compares or
writes json grows with it.

The compiler records in the image which of these a program needs, and `fs_load()`
refuses an image that needs a left-out feature with `FS_ERR_FEATURE`, so a mismatch
is caught at download, not in the field. `flowscript size` lists the switches a
program allows and includes them in its suggested build flags.

`fs_format()`, `fs_parse_float()` and `fs_parse_time()` stay available to the host in
every build (the test runner prints its traces with them). A device that never calls
them should link with `-ffunction-sections -Wl,--gc-sections`, so they and, with
`FS_NO_TEXT`, all the text code are dropped; the figures below assume that.

| Switches | VM code (Cortex-M4 `-Os`) | with `FS_NO_RECORD` | RAM per stored value |
|---|---|---|---|
| none | 35.5 KB + soft-float and libm | 31.7 KB | 9 bytes |
| `FS_NO_JSON` | 22.8 KB + soft-float and libm | 19.8 KB | 9 bytes |
| `FS_NO_STR` (no json either) | 19.1 KB + soft-float and libm | 16.1 KB | 9 bytes |
| `FS_NO_TEXT FS_NO_JSON` | 19.6 KB + soft-float and libm | 16.6 KB | 9 bytes |
| `FS_NO_STR FS_NO_TEXT` (e.g. `pct_pid`) | 17.1 KB + soft-float and libm | 14.1 KB | 9 bytes |
| `FS_NO_TIME FS_NO_JSON` | 19.5 KB + soft-float and libm | 16.7 KB | 9 bytes |
| `FS_NO_FLOAT` (no json either) | 20.2 KB | 17.2 KB | 9 bytes |
| `FS_NO_FLOAT FS_NO_TIME` | 15.7 KB | 13.0 KB | 5 bytes |
| `FS_NO_FLOAT FS_NO_TIME FS_NO_STR FS_NO_TEXT` (e.g. the GPS tracker) | 13.3 KB | **10.8 KB**, needing only `memcpy memset memcmp strlen` | 5 bytes |

Monitor mode (`fs_set_observe_sink`, SPEC 10.5) adds about 2.8 KB to the recording
builds, and only when the firmware calls it; parameter changes (`fs_set_params` and the
`fs_param_*` functions) about 1.9 KB, likewise. `python3 c/codesize.py` prints all 64
combinations (`--observe`: with monitor mode, `--params`: with parameter changes). Every combination compiles
warning-free (`make switches`), and the conformance test runs each program on five
reduced builds, checking identical traces where the program is allowed and a refusal
where it is not, and on builds with 256 bytes and 16 KB of memory.

## Optimizing size

`python3 -m flowscript size FILE.fs` (or `compile --size`, or the **Size** tab in the
debugger's bytecode pane) shows the three budgets separately:

* **Image** (the `.fsb`): bytes per section, code per handler/function, and every
  string with what it is used for. The C VM reads the image in place, so it costs flash
  (or wherever the host keeps the download), not RAM.
* **RAM** (`sizeof(fs_vm)`): computed for the defaults and for the smallest `FS_*`
  settings this program runs with. Stack and call depth come from a worst-case analysis of
  the bytecode; the report prints ready-to-use `-D` build flags, including the feature
  switches. For the GPS example that is 440 bytes instead of 6,360: it uses no floats,
  times, run-time strings or json, so those switches apply, a stored value is 5 bytes and
  there is no memory for strings. These settings are also load-time limits, so size them
  for the largest program you plan to download. Recursion has no static bound and keeps
  the defaults.
* **C VM code**: independent of the program, but set by the feature switches: about
  35.5 KB with everything, 10.8 KB with the smallest set without recording (see the table above).

It also lists concrete savings: unused externs, functions, events, timers and globals,
globals that could be constants, the cost of names, and the debug section (`-g`).
The struct layout is checked against the C compiler and the minimum settings against
every test program (`tests/test_sizes.py`).

## License

MIT, see [LICENSE](https://github.com/RubenNorgaard/flowscript/blob/main/LICENSE).
