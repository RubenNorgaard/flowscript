# FlowScript — Language & Bytecode Specification (v9)

FlowScript is a small, event-driven scripting language for describing the *internal
flow* of a larger system. The host system (firmware written in C, a Python service, …)
provides a stable set of functions and events; the *logic* is written in FlowScript,
compiled to compact bytecode and downloaded to the device.

Design goals, in priority order:

1. **Fast to learn** – a small set of keywords, six value types, no memory management.
2. **Fast to execute** – stack VM, 1-byte opcodes, no `malloc`: strings and json values
   live in a fixed block of memory inside the VM.
3. **Fast to visualize** – every statement is exactly one flowchart node, every
   condition is a tree of logic gates. Script ⇄ flowchart is a lossless round trip.
4. **Easy to embed** – the C VM is a single `.c/.h` pair, no `malloc`, no libc beyond
   `<stdint.h>`/`<string.h>`/`<math.h>`, fixed-size tables configurable by macros.

Non-goals: it is *not* a general-purpose language. There are no classes or user-defined
types (a `json` value groups data), no pointers, no closures and no blocking calls.

v2 added the types `float`, `str` and `time` to v1's single int type; variables are
declared with their type (`int x = 0`) instead of `var`. v3 made it a strict state
machine: only states handle events (`any_state` is gone, `on boot` lives in the initial
state), functions can return several results (`a, b = f(x)`), and a periodic timer
restarted with the same period keeps running across transitions. v4 added log
statements (`warning "x is {x}"`, see 5.1), and snapshots, recordings and replay
(section 10). The 0.5 tools kept format 4 and added ways to follow a device: recordings
as text lines on a shared console (10.4) and observation streams, monitor mode (10.5).
v5 (this document) adds **parameters** (4.5): typed, read-only settings the host gives
a program, declared in the source with their defaults, ranges and rules, so one image
runs with many configurations. Older images are rejected (format version 5).
The 0.7 tools keep format 5 and add **host profiles** (section 11): what a host offers
scripts, written in FlowScript, so a script is checked against its host before it is
deployed. 0.8 adds `fsd`, a daemon that runs many programs and binds their externs by the
kinds a profile gives (FSD.md). 0.9 adds profiles of recorded runs (`flowscript profile`)
and the device runtime: one program on an ESP32 board, deployed and configured over its
console (FSD.md section 7, esp/). None of these change the language or the image format.
v6 (0.10) adds the type **`bool`** (3): `true` and `false`, what comparisons and `and`/`or`/
`xor`/`not` give, and the only thing a condition takes. An int is no longer a truth value
(`if count:` is now `if count != 0:`), and a bool is not a number (`int(b)` gives 0 or 1).
`flowscript migrate` rewrites older scripts. Images are format 6 (8); the VMs still load
and run format-5 images as before, where comparisons give ints.
v7 (0.14) replaces the string slots (`FS_STR_SLOTS` strings of at most `FS_STR_LEN` bytes)
with one **string memory** of `FS_STR_BYTES` (7.1): a run-time string can be any length,
and there can be any number of them, as long as the strings in use fit. A host profile
declares the memory its host has (`@limits`, section 11). The image format is unchanged.
v8 (0.15) adds the type **`json`** (3.3): null, bools, numbers, strings, arrays and objects,
with literals, reading by key and index, path assignment, `append`/`remove`, `for` loops,
deep equality, `json_text` and `json_parse`. json values are copied like other values and
share the VM's memory with strings, now named `FS_MEM_BYTES` (`FS_STR_BYTES` still works;
7.1). Images that use json are format 7 (8); the others stay format 6, so older VMs still
run them.
v9 (0.16) lets json cross to the host (7.3): extern parameters and results and event
parameters can be json. The host hands over JSON text (`fs_jsontext`) or a value, and reads
what it is given with `fs_json_*` (C) or as plain Python. Images with json in a signature
are format 8 (8); recordings carry json values in an exact binary form (10.2), and
observation streams of format-8 programs are version 4 (10.5). A json program now needs
floats (a json number may be one), so `FS_NO_FLOAT` builds have no json.

---

## 1. A first example

```flowscript
flow tracker version 1

# Functions supplied by the C firmware
extern gps_speed() -> int
extern send_position(int mode)
extern led(int color)

event ignition(bool active)
timer report

const LIMIT = 90
bool overspeed = false

initial state parked:
  on enter:
    led(0)
    start report every 10min

  on ignition(active):
    if active:
      goto_state driving

state driving:
  on enter:
    start report every 30s

  on report:
    if gps_speed() > LIMIT and not overspeed:
      overspeed = true
      send_position(2)
    else:
      send_position(1)

  on ignition(active):
    if not active:
      goto_state parked
```

## 2. Lexical structure

* Source is UTF-8, line oriented. A statement ends at the end of the line.
* **Blocks are defined by indentation**, as in Python. A block header (`func`, `on`,
  `state`, `if`, `elif`, `else`, `while`, `for`) ends with `:` and is followed by one or more
  lines indented deeper than the header. The block ends at the first line that is
  indented less. Any indentation width works as long as it is consistent within a
  block; the formatter writes 2 spaces per level. **Tabs in indentation are an error**
  (they would make the meaning depend on the editor's tab width).
* An empty block is written `pass` (it produces no flowchart node and no code).
* Blank lines and comment-only lines never open or close a block.
* One statement per line: `if x: goto_state a` on a single line is not allowed, so every
  line remains exactly one flowchart node.
* Comments start with `#` and run to end of line. Comment lines directly above a
  statement (no blank line between) become that statement's **note**, shown as an
  annotation in the flowchart; the indentation of such comments does not matter.
  Other comments become stand-alone `comment` nodes in the innermost block that their
  own indentation allows. Comments directly above `elif` / `else` stay at the end of
  the preceding branch.
* Identifiers: `[A-Za-z_][A-Za-z0-9_]*`.
* Integers: `123`, `0x7F`, `0b1010`, `1_000_000`. Optional **time unit** suffix:
  `ms` (×1), `s` (×1000), `min` (×60000), `h` (×3600000). `30s` is the integer `30000`.
* Floats: `1.5`, `0.25`, `2.0e-3`, `1e6` (a digit before the point; no time units).
* `true` and `false` are the two `bool` values.
* String literals `"..."` (with `\n \t \" \\` escapes) are `str` values.
* `null`, `[` `]`, `{` `}` and `:` write json literals (3.3); `[...]` after a value reads
  an entry. Between brackets a statement continues on the next line: newlines and
  comments there are ignored.
* `->` introduces a return type.

Keywords: `flow version extern event timer const int float bool str time json func on state initial
pass if elif else while for goto_state raise_event start every stop return and or xor not true false
null`.
`param` and `require` are declarations only at the start of a top-level line, and `in`
only after a parameter's default (4.5); elsewhere the three words stay usable as names
(an existing `extern param(str name) -> float` still compiles). `..` separates the bounds
of a parameter's range (`in 1..3600`) and in `for x in j:`; a number directly before `..`
ends there (`1..3600` is `1`, `..`, `3600`).
`int`, `float`, `str`, `time` and `json` also name the conversion functions (`float(n)`);
`bool()` converts only a json (compare instead: `n != 0`).

## 3. Values

Every value has one of six types, known at compile time:

| Type | Values | Literals |
|---|---|---|
| `int` | 32-bit signed integer, wrap-around arithmetic | `42`, `0x7F`, `30s` |
| `bool` | `true` or `false` | `true`, `false` |
| `float` | IEEE 754 double | `2.5`, `1e-3` |
| `str` | immutable byte string (UTF-8 by convention), up to 65535 bytes | `"text"` |
| `time` | instant in UTC: milliseconds since 1970-01-01T00:00:00Z (int64), proleptic Gregorian calendar | `time(2026, 11, 1)`, `time("2026-11-01T12:00:00Z")` |
| `json` | null, bool, number, string, array or object (3.3) | `null`, `[1, "a"]`, `{"k": 2.5}` |

* bool: comparisons and `and`/`or`/`xor`/`not` give a bool, and a condition (`if`,
  `while`, `require`, the operands of `and`/`or`/`xor`/`not`) must be one: write
  `if count != 0:`, not `if count:`. Bools compare with `==` and `!=` only. A bool is not a
  number and nothing converts implicitly: `int(b)` gives 1 or 0 (`n = n + int(a > b)`).
  `str(b)` is `"true"` or `"false"`.
* int: division and modulo truncate toward zero (C semantics); division by zero is a fault.
  Shift counts are masked with `& 31`; `>>` is arithmetic.
* float: IEEE arithmetic, no faults (`1.0 / 0` is `inf`, `0.0 / 0` is `nan`); `%` is C `fmod`.
* **Promotion**: an int is converted to float where a float is expected (mixed arithmetic
  and comparisons, assignments, arguments, return values). Nothing else is implicit:
  `int(x)` truncates a float toward zero (fault 13 if out of range or nan).
* str: `+` joins, `== != < <= > >=` compare bytewise. Strings created at run time share
  the VM's memory (`FS_MEM_BYTES`); see 7.1.
* time: `time + int`, `int + time` and `time - int` (milliseconds) give a time;
  `time - time` gives the difference in ms as an int, saturated to the int range (about
  ±24.8 days; use `float(t2) - float(t1)` seconds for longer spans). Times compare.
* Every type has a zero value — `0`, `0.0`, `false`, `""`, `time(1970, 1, 1)`, `null` — used for
  variables declared without a value, missing event arguments and stubbed externs.

### 3.1 Text

`str(x)` and the trace/debugger format are the same for both VMs:

* int: decimal (`-12`).
* bool: `true`, `false`.
* float: 15 significant digits, trailing zeros removed; positional when the decimal exponent
  is in [-4, 15) (`0.1`, `2.5`, `100.0`, `0.0001`), else scientific (`1e+20`, `1.5e-07`);
  `nan`, `inf`, `-inf`, `-0.0`. The digits are computed with exact powers of ten (10^0..10^22)
  and one rounding (`floor(x · 10^k + 0.5)`), so both VMs give the same text.
* time: ISO 8601 UTC with milliseconds: `2026-11-01T12:00:00.000Z`.
* In traces a str is quoted: `"a \"b\"\n"` (escapes `\" \\ \n \t`, other bytes outside
  0x20–0x7E as `\xNN`).

`float(s)` parses `[+-]digits[.digits][(e|E)[+-]digits]`, `nan`, `inf` (the first 18
significant digits, scaled by exact powers of ten); `int(s)` parses `[+-]digits` within the
int range; `time(s)` parses `YYYY-MM-DD[(T| )HH:MM[:SS[.f]]][Z|±HH:MM]` (1 to 3 fraction
digits). Anything else faults with 13.

### 3.2 Built-in functions

| Function | Result |
|---|---|
| `int(float)`, `int(str)` | truncated / parsed int |
| `int(bool)` | 1 for `true`, 0 for `false` |
| `float(int)`, `float(str)`, `float(time)` | float (`float(time)` = seconds since 1970) |
| `str(int)`, `str(bool)`, `str(float)`, `str(time)` | text (3.1); `str(str)` is the string itself |
| `time(str)`, `time(y, m, d)`, `time(y, m, d, h, mi, s)` | a time (years 1–9999; fault 13 if invalid) |
| `now()` | the host clock (0 = 1970-01-01 without one) |
| `date(t)` | `t` at 00:00 UTC of its day |
| `year(t)` `month(t)` `day(t)` `hour(t)` `minute(t)` `second(t)` `millisecond(t)` `weekday(t)` | ints; weekday 0 = Monday |
| `len(s)` | bytes |
| `json(x)`, `has` `get` `keys` `kind` `json_text` `json_parse`, `len(j)`, `int(j)` `float(j)` `str(j)` `bool(j)` | json (3.3) |
| `substr(s, start, count)` | bytes `start..start+count`, clamped to the string |
| `find(s, sub)` | first byte index of `sub`, or -1 |
| `abs(x)`, `min(a, b)`, `max(a, b)` | int or float (an int argument is promoted if the other is float) |
| `floor(x)` `ceil(x)` `round(x)` `sqrt(x)` `exp(x)` `log(x)` `pow(x, y)` | float; `round` is half away from zero |

A program's own `func` or `extern` with one of these names takes precedence. The
transcendental functions (`sqrt` excepted, which is exact) come from the platform's C
library, so their last bit may differ between platforms (never between the two VMs on
the same machine).

### 3.3 json

A `json` holds structured data: **null**, a **bool**, a **number** (int or float), a
**string**, an **array** of json values or an **object** (str keys to json values, in the
order the keys were added). It is the one dynamic type: what it holds is known only at
run time (`kind(j)`).

```flowscript
json r = {"device": name, "temp": t, "tags": ["garden", 3, true, null], "meta": {}}
r["meta"]["owner"] = "ann"          # missing objects on the way are created
append(r["tags"], 4)
for tag in r["tags"]:
  info "tag {tag}"
float temp = float(r["temp"])
```

**Literals.** `null`, `[a, b, ...]` and `{"key": value, ...}` (keys are strs, constant or
not; a constant key given twice is an error). Inside `[...]` and `{...}` a literal may
span several lines. A json global or state variable starts with a constant literal (or
`null`); a json declared without a value is `null`.

**Into json.** An int, float, str or bool becomes a json implicitly: in a literal, when
stored into a json variable or path, as a json argument, and when compared with a json.
`json(x)` writes it out. A `time` does not convert (`str(t)` does).

**Out of json** it is always explicit, and the wrong kind is fault 13 (`null` included):

| Call | Takes | Gives |
|---|---|---|
| `int(j)` | a number | an int (a float truncates toward zero; out of range or nan: fault 13) |
| `float(j)` | a number | a float |
| `str(j)` | a string | its text (`json_text(j)` gives any json as text) |
| `bool(j)` | a bool | the bool |

**Reading.** `j[key]` (str) on an object and `j[i]` (int) on an array give a json. A
missing key, an index out of range (negative included) and indexing anything that is not
a container give `null`, and indexing `null` gives `null`, so `w["a"]["b"]["c"]` is safe
when parts are missing.

**Writing.** A path assignment `v[k1]...[kn] = expr` changes the variable `v` (a global, a
state variable or a local) in place:

* If `v` is `null` it becomes `{}` (or `[]` for `append`).
* Along the path, a missing object key or a `null` entry becomes `{}` (`[]` for the last
  container of an `append`).
* The last key replaces an object's entry or adds it at the end; on an array it replaces
  the entry at an index below its length.
* Fault 13: an int key on an object or a str key on an array, a path through a scalar, an
  array index at or past its length, or a missing entry under an int key. Arrays grow only
  with `append`.

`append(path, v)` adds `v` at the end of the array the path names. `remove(path, key)`
removes an object's key or an array's entry (the entries after it move down); removing
what isn't there does nothing. Both are statements and take a variable or a path into one.

**Built-ins.**

| Function | Result |
|---|---|
| `len(j)` | entries of an array or object, bytes of a string, 0 otherwise |
| `kind(j)` | `"null"`, `"bool"`, `"number"`, `"string"`, `"array"` or `"object"` |
| `has(j, key)` | `true` if `j` is an object with that key |
| `get(j, key, default)` | `j[key]`, or `default` where that gives `null` |
| `keys(j)` | an array of an object's keys (`[]` for anything else) |
| `json_text(j)` | its canonical text (below) as a str |
| `json_parse(s)` | the json the text `s` holds (RFC 8259; anything else is fault 13) |

**Loops.** `for x in j:` runs its body once for each entry of an array (`x` is the entry)
or each key of an object (`x` is the key, a json string), in order; over anything else it
runs zero times. It goes over `j` as it was when the loop began, whatever the body
changes. `x` is a new name, a json, visible only in the loop; a later loop may use the name
again. Like `while`, it is one loop node and counts against the instruction budget.

**Equality.** `==` and `!=` compare deeply: the same kind and value; an int and a float by
value (`1 == 1.0`); objects with the same keys and values in any order. Comparing a json
with an int, float, str or bool compares with that value as a json. There is no `<` and no
arithmetic: convert first (`int(j) + 1`).

**Values, not references.** Storing a json (`b = a`, an argument, a return value, a path
assignment, `append`) stores a copy, so changing `b` never changes `a`. Reading and
passing to built-ins don't copy. Copies take memory (7.1); the compiler leaves out the
ones nothing could tell apart, such as storing a literal or the result of a call.

**Nesting.** A json value is at most `FS_JSON_DEPTH` (16) containers deep. Making a deeper
one (a store, `append`, a literal, `json_parse`) is fault 14.

**Canonical text** (`json_text`, traces, snapshots, recordings): compact, no spaces; keys in
their order; an int as an int and a float as in 3.1 (`2.5`, `100.0`, `1e+20`; nan and inf as
`null`); strings with `\"` `\\` `\n` `\r` `\t` `\b` `\f`, other bytes below 0x20 as `\u00XX`,
everything else as is. Traces and the debugger show it with bytes 0x80 and above as `\xNN`,
as they show strs. `json_parse` turns a number into an int if it is written without `.` or
an exponent and fits the int range, else into a float; `\uXXXX` escapes become UTF-8 (a
surrogate pair as one character, a lone surrogate is fault 13); a key given twice keeps
the last value at the first key's place.

**Where json is not allowed** (compile errors): as a parameter, as a condition (`if j:`;
compare instead), with `+` and the other operators. Externs and events can take and return
json (7.3); `raise_event` hands the event a copy.

## 4. Program structure (top level)

| Declaration | Meaning |
|---|---|
| `flow NAME [version N]` | Optional header. Name and version are stored in the bytecode so the host can check them. Must be first. |
| `extern NAME(int a, str b) [-> TYPE]` | Host function with typed parameters; `-> TYPE` if it returns a value (without it, calling it in an expression is a compile error). Bound by name when the bytecode is loaded. |
| `event NAME[(int a, float b)]` | An event the host (or the script, via `raise_event`) can raise. Up to 8 typed parameters. |
| `timer NAME` | A VM-managed timer. A timer is also an event with the same name. |
| `const NAME = expr` | Compile-time constant of any type (the expression must be constant; pure built-ins fold, e.g. `time(2026, 1, 1)`). |
| `param TYPE NAME = expr [in LO..HI]` | Parameter: a read-only setting the host gives the program, with a constant default and an optional range (see 4.5). |
| `require expr: "message"` | A rule the parameters must keep (see 4.5). |
| `TYPE NAME [= expr]` | Global variable (`int`, `float`, `str` or `time`); the initial value must be constant (default: the zero value). Only event handlers can use it, not functions. |
| `func NAME(int a, float b) [-> TYPE, ...]:` + block | User function (sub-process). It can read parameters but cannot read or write globals: data comes in as parameters and goes out with `return` (or `raise_event`), so only event handlers change program state. It may return several results (up to 8, see 4.4). Falling off the end returns the zero value of each result type. |
| `initial state NAME:` + block | The state the program starts in (required when there are 2+ states). |
| `state NAME:` + block | A state: its variables (`TYPE NAME = value`, first), then its `on` handlers (or just `pass`). |

Every event handler is inside a `state`: the program is always in exactly one state,
and only that state's handlers run. Logic several states share goes in a `func` (with
several results when it updates several variables), and each state calls it; so every
state lists exactly what it reacts to, and every `goto_state` is an edge from the state
that holds it.

### 4.1 States and dispatch

* The **initial state** is the one marked `initial state NAME:`. With two or more
  states exactly one must be marked, so reordering states never changes where the
  program starts; a lone state needs no marker. The compiler gives the initial state
  index 0 in the state table (the VM always starts in state 0); the other states keep
  source order. A program with handlers has at least one state (a single
  `state main:` is a plain event-handler program).
* When an event arrives, the handler for it in the **current state** runs; if the
  state has none, the event is dropped. The debugger's States view shows a state ×
  event table of which state handles which event.
* Built-in events:
  * `boot` – only in the initial state; runs once when the VM is started, before the
    initial state is entered. It may `goto_state` elsewhere, in which case the initial
    state is never entered. It cannot use the initial state's variables (entering the
    state resets them right after); timers it starts belong to the initial state.
  * `enter` / `exit` – run when the state is entered / left.
  * `params` – the host changed parameters (4.5); queued like any event, so only
    states that handle it react.
* Handlers **run to completion**. There is no blocking `wait`; use timers.

### 4.2 State variables

```flowscript
state driving:
  int overspeed_count = 0     # state variable: before the handlers

  on report:
    overspeed_count = overspeed_count + 1
```

* A variable declared at the top of a state block belongs to that state. Only that state's
  handlers can read or write it; functions cannot (pass it as
  an argument if a function needs it). Prefer state variables over globals for data
  that only matters while the program is in one state.
* It is **reset to its initial value every time the state is entered** (including
  self-transitions and the initial entry after boot), before the state's own
  `on enter` body runs. Leaving a state therefore discards its variables, just as it
  stops its timers.
* The name must not clash with any top-level declaration, and locals and handler
  parameters may not hide it. Two different states may use the same name.
* Data shared by every state is an ordinary global.
* Implementation: each state variable is a global slot (debug name `STATE.NAME`), so
  the VM and bytecode are unchanged. The compiler emits the reset (`PUSH value;
  STOREG slot` per variable) at the start of the state's `on enter` handler, and
  generates an `on enter` handler containing only the reset if the state has none.

### 4.3 Handler parameters

`on motion(level)` names the event's parameters (their types come from the `event`
declaration). If the parameter list is omitted the names from the `event` declaration
are used. A handler may not declare more parameters than the event has.

### 4.4 Functions with several results

```flowscript
func pid_step(float error, float hours, float integral) -> float, float:
  float next = integral + error * hours
  return clamp(next, 0, 1), next

state trading:
  on control:
    aggression, integral = pid_step(error, hours, integral)
```

* `-> T1, T2, ...` declares up to 8 results; `return a, b, ...` returns exactly that
  many, each checked against its type (an int converts to a float). Falling off the
  end returns the zero value of each result.
* The results are assigned with `a, b, ... = f(...)`: a whole statement, the number of
  names must match, each name once, each assignment type-checked like `=` (int to
  float allowed). A function with several results cannot be used inside an expression,
  and called as a plain statement its results are discarded. There are no tuples.
* This is how shared logic updates several variables while functions still cannot
  touch variables: the function returns the new values, the handler stores them.
* Externs return at most one value.
* Bytecode: `RETN n` returns the n results in order; the caller stores them from the
  top of the stack (the last result first).

### 4.5 Parameters

A program's settings are **parameters**: typed values the host gives the program, which
it reads like constants. They are declared in the source, with their defaults, ranges,
help and the rules they must keep, so the program says what it can be configured with and
one image runs with any configuration (the image, and its hash, do not change with the
values).

```flowscript
# narrowest half spread (bps)
param float floor_bps = 2.0
param float ceiling_bps = 20.0       # widest half spread (bps)
param float calm_vol_bps = 4.0
param float storm_vol_bps = 8.0
param int calm_for = 60s in 1s..1h   # calm this long before quoting
param str venue = "lead"

require floor_bps > 0 and floor_bps <= ceiling_bps: "need 0 < floor_bps <= ceiling_bps"
require storm_vol_bps >= calm_vol_bps: "storm_vol_bps must be at least calm_vol_bps"

event tick
float learnt = 0.0

func half(float bps) -> float:
  return min(max(bps, floor_bps), ceiling_bps)

initial state waiting:
  time calm_since
  on enter:
    calm_since = now()
  on tick:
    if now() - calm_since >= calm_for:
      info "calm for {calm_for} ms on {venue}: quoting at {half(learnt)} bps"
      goto_state quoting
  on params:
    learnt = 0.0

state quoting:
  pass
```

**Declaration.** `param TYPE NAME = expr [in LO..HI]` at the top level.

* The default must be constant (as for `const`) and of the declared type (an int converts
  to a float).
* The range is optional, inclusive, and only for `int`, `float` and `time`; `LO` and `HI`
  are constants of the parameter's type (an int converts to a float) with `LO <= HI`.
* The parameter's note (comment lines directly above it, or a comment at the end of its
  line, see 2) is its **help**, stored in the image for the host (a settings form, a
  command line `--help`).
* At most 64 parameters per program.

**Use.** A parameter is read by name, anywhere an expression is allowed at run time: in
handlers, **in functions** (a parameter is an input, like an extern's result, so
functions stay free of program state), in log templates (`{calm_secs}`). It cannot be
assigned (a compile error), and no local, handler parameter or state variable may have
its name. It is not constant: it cannot be used in a `const`, in a global's or state
variable's initial value, in another parameter's default or range, and the compiler does
not fold it.

**Rules.** `require expr: "message"` at the top level states a rule over the parameters.

* `expr` is an int condition that may use parameters, constants, literals, operators and
  the built-in functions except `now()`; not globals, externs or functions. So a rule
  depends only on the parameters' values and every VM gives it the same result.
* The message is a plain string literal (no `{...}`), for the person who chose the
  values; it should name the parameters involved.
* The compiler evaluates every rule and range on the defaults: defaults that break one
  are a compile error. The defaults are therefore always a valid configuration.
* At most 32 rules per program.

**Changing parameters.** The host sets parameters in a **change**: any number of
parameters, applied at once or not at all (`fs_set_params`, `Machine.set_params`, see 7).

1. The VM must have no handler running (`FS_ERR_BUSY`); queued events may wait. A
   handler therefore never sees a parameter change under it, and never sees half of a
   change.
2. Each value must have its parameter's type (an int is accepted for a float) and lie in
   its range. A parameter named twice takes the last value.
3. The rules are checked on the new values (all parameters: the changed ones and the
   others' current values), in source order; the first broken rule rejects the change
   with its message. The check runs to completion inside the call, with the instruction
   budget of a handler; a fault in it (`int(nan)` …, budget) rejects the change with
   that fault code (it is not reported to `on_fault`). It calls no host function and
   touches no global; its instructions are not steps (10.2).
4. Accepted: the values are stored and, if the VM has been started, the built-in event
   `params` is queued (fault 7 if the queue is full: the values are kept, the event is
   lost). Rejected: nothing changes.

A change that sets every parameter to the value it already holds is accepted and still
queues `params`. Setting parameters before `start()` is how a host configures a program:
nothing is queued then, and `boot` and the first `enter` see the values.

**Lifetime.** `fs_load` gives every parameter its default. `reset()` and `start()` keep
the current values (the configuration is the host's, not part of the run; a parameter's
run-time string stays in string memory across `reset()`, every other one is freed);
restoring a snapshot sets the snapshot's values (10.1), since a snapshot is the whole
picture of a run.

**Implementation.** A parameter is a global slot (read with `LOADG`), numbered before the
other globals; the image's params section (8) names it and gives its range and help.
The compiler emits the rules as one **check routine** in the code section: it runs like
a handler without arguments and returns 0 if every rule holds, or `k` (1-based) for the
first broken rule. Its offset is in the header; a program without rules has none. A
change stores the new values in the parameters' slots, runs the routine, and puts the old
values back if it is rejected. While a change is checked, both the old and the new values
are roots for the string collector (7.1).

The check routine only computes. Only a corrupt image could give it an instruction that
changes the program or reaches the host, so `STOREG`, `XCALL`, `GOTO`, `EMIT`, `TSTART`,
`TEVERY`, `TSTOP`, the log instructions and `BUILTIN 11` (`now()`) fault with 5 there
(after the step's budget check, as any instruction). A result that is not an int faults
with 10, a number that is not a rule (below 0 or above `n_rules`) with 5; `RETN` at its
base frame returns 0.

## 5. Statements (= flowchart nodes)

| Statement | Flowchart symbol |
|---|---|
| `x = expr` | **Process** rectangle |
| `a, b = f(args)` | **Predefined process** (the call, its results assigned) |
| `TYPE x [= expr]` | **Process** rectangle (declares a local) |
| `name(args)` (extern) | **I/O** parallelogram |
| `name(args)` (func) | **Predefined process** (double-sided rectangle) |
| `if c:` … `elif c:` … `else:` … | **Decision** diamond (condition drawn as logic gates) |
| `while c:` … | **Loop** diamond with back edge |
| `for x in j:` … | **Loop** diamond with back edge (3.3) |
| `j[k]… = expr` | **Process** rectangle (path assignment, 3.3) |
| `goto_state STATE` | **Transition** connector (circle) – ends the handler |
| `raise_event EVENT[(args)]` | **Signal** (flag / pentagon) |
| `debug`/`info`/`warning`/`error` `"text {expr}"` | **I/O** parallelogram (outlined by level) |
| `start TIMER ms` / `start TIMER every ms` | **Timer** (hourglass) – one-shot / periodic |
| `stop TIMER` | **Timer** (hourglass, crossed) |
| `return [expr]` | **Terminator** |
| `# comment` (stand-alone) | **Annotation** |
| `on EVENT` (handler head) | **Event** (rounded start terminal) |
| `state NAME` | **State** container / swim-lane |

Notes:

* `goto_state` ends the current handler immediately (also from inside a function). The VM
  then runs the old state's `exit` handler, switches state, and runs the new state's
  `enter` handler. A `goto_state` inside an `exit` handler is ignored. Transitions are
  processed before any queued event.
* `raise_event` queues the event for the script **and** notifies the host through the
  `on_emit` callback (so the script can signal the system, e.g. `raise_event alarm(3)`).
* `start T ms` (one-shot) restarts a timer that is already running: the deadline moves
  out again (the watchdog/debounce pattern). `start T every ms` on a timer that is
  already running periodically with the same `ms` does nothing (it keeps its phase);
  with another period, or on a one-shot, it restarts. A timer belongs to the state
  whose handler started it (also when started from a function that handler calls) and
  stops when that state is left, unless the new state's `enter` handler starts it
  again (see 8.3). So a periodic timer that every state starts in `on enter` with the
  same period keeps one rhythm across all transitions.
* A log statement hands the host a message (5.1); like `raise_event` it changes no
  variable, so functions may log too.
* Locals (`float x = …`) are function-scoped; a name can only be declared once
  per function/handler, and is visible from its declaration on. Every local starts at
  its type's zero value, so one declared in a branch that did not run still holds a
  value of its type.
* `start T ms`: `ms` is an int.
* `while` and `for` loops are allowed; every handler run has an **instruction budget**
  (default 10 000) that faults runaway loops.
* `append(path, v)` and `remove(path, key)` (3.3) change a variable, so they are drawn as
  a **Process** rectangle.

### 5.1 Log statements

```flowscript
warning "aggression {aggression} exceeds the maximum of {MAX_AGGRESSION}"
info "entered braking at a loss of {loss_pct}%"
```

* Four levels: `debug`, `info`, `warning`, `error`. The word is a log statement only at
  the start of a statement and followed directly by a string literal, so the four words
  stay usable as names (`error = target - daily` is an assignment).
* `{expr}` shows the value of any expression of any type (up to 8 per message), checked
  like any other expression; `{{` and `}}` are literal braces. A string inside `{...}` is
  written with `\"` quotes (the message is itself a string literal).
* The compiler turns the text into a **template** stored once in the image: the literal
  pieces, braces doubled, and `{}` for each value (`"aggression {} exceeds the maximum of
  {}"`). At run time the VM evaluates the values and calls the host with the level, the
  template and the values; it never builds the message. A log statement therefore
  costs no string memory and no float or time formatting in the VM, and works in every C
  build (`FS_NO_STR`, `FS_NO_TEXT` ...). Formatting is the host's choice: render it
  (`fs_format_log`, Python's `format_log`: a str as itself, other values as in the traces),
  print the template and the values, or send the template's index and the raw values
  somewhere to be rendered later. Without a handler a log statement does nothing.
* Traces show `log LEVEL "rendered message"`.

## 6. Expressions (= logic gates)

Precedence, lowest first:

| Level | Operators | Visual |
|---|---|---|
| 1 | `or` | OR gate |
| 2 | `xor` | XOR gate |
| 3 | `and` | AND gate |
| 4 | `not` (prefix) | NOT gate |
| 5 | `== != < <= > >=` (non-associative; json: `==` `!=` only) | compare leaf |
| 6 | `\|` | |
| 7 | `^` | |
| 8 | `&` | |
| 9 | `<< >>` | |
| 10 | `+ -` (`+` also joins strings) | |
| 11 | `* / %` | |
| 12 | unary `-` `~` | |
| 13 | literals (`null`, `[…]`, `{…}` too), names, calls, `( … )`, `x[key]` | |

`and` / `or` short-circuit. `not`, `and`, `or`, `xor` take and give bools; the comparisons
give bools. Arithmetic and bitwise operators do not take bools.

In the flowchart, the condition of a decision/loop is split at `and/or/xor/not` into a
gate tree; everything below that level (e.g. `gps_speed() > LIMIT`) is a leaf box.

**Magic numbers.** The compiler warns when a number literal other than `-1`, `0` or `1`
is compared directly (`level > 3`), suggesting a named constant
(`const MOTION_ALWAYS = 8` … `level >= MOTION_ALWAYS`). Constants cost nothing at run
time: they are folded into the bytecode. Literals in arithmetic (`LIMIT / 2`), in
declarations, in timer durations and as call arguments are not flagged.

## 7. Execution model

```
host                       VM
----                       --
fs_load(bytecode)  ───────▶ verify header, tables
fs_bind("led", fn) ───────▶ resolve externs by name (all must be bound)
fs_set_params(...) ───────▶ check ranges and rules, store (see 7.2)
fs_start()         ───────▶ queue: boot, enter(initial state)
fs_post(ev, args)  ───────▶ event queue (fixed size, typed arguments)
fs_tick(ms)        ───────▶ timers → event queue
fs_run()           ───────▶ dispatch & execute until idle
fs_step()          ───────▶ one dispatch or one instruction (debugger)
     ◀── extern calls, emit notifications, fault reports
```

**Step semantics** (identical in every VM, used by the debugger and the conformance
tests): if no handler is active, one `step` performs one *dispatch*. Otherwise it
executes exactly one instruction.

**Chain limit.** The VM counts dispatches since it was last idle (the counter is reset
whenever a dispatch finds nothing to do). If a dispatch is due while the counter is
already `MAX_CHAIN` (256, `FS_MAX_CHAIN` in C), the VM instead reports fault 9 with
pc -1, clears `boot_pending`, `pending`, `transition` and the event queue, resets the
counter and is idle. This stops scripts that never go idle, such as two `enter`
handlers that `goto_state` each other or a handler that raises its own event, which the
per-handler budget cannot catch. The current state is kept; timers keep running.
Every run to idle is therefore bounded: at most `MAX_CHAIN` handler runs of at most
`BUDGET` instructions each.

`start()` sets `boot_pending` and, if the program has states, `pending = 0` (the
initial state). A *dispatch* does the first applicable of:

0. Stop every active timer whose owner is LEAVING (see 8.3), then go on.
1. `boot_pending`: clear it; if the initial state has a `boot` handler, start it and stop here.
2. `pending` set: `transition = pending`, clear `pending`. If there is a current
   state with an `exit` handler, start it (`goto_state` inside it is ignored) and stop here.
3. `transition` set: mark the active timers owned by the old state LEAVING (before the
   first entry the old state is the initial state, the owner of `boot`'s timers;
   nothing is marked when the first entry is into the initial state itself), then
   `state = transition`, clear `transition`, start the state's `enter` handler if it
   has one. Stop here (counts as a dispatch even without handler).
4. Pop queued events until the current state has a handler for one; start it.
5. Otherwise the VM is idle.

Because `boot` runs before the initial transition, a `goto_state` in `boot` chooses the
initial state. Starting a handler means: stack = event args (missing args are 0) +
zeros up to `nlocals`, one frame `{return_pc: none, base: 0}`, pc = handler offset,
budget counter = 0. The budget is checked before each instruction (fault 4 when the
counter would exceed the budget). A fault aborts the handler; the VM then continues
with the next dispatch (so a faulting `boot` still enters the initial state).

Clarifications:

* A `raise_event` into a full queue reports fault 7 but does **not** abort the handler (the
  event is dropped).
* Calling an unbound extern faults with code 8 at the call. Hosts should check
  `fs_unbound()` after binding and refuse to start a program that needs functions the
  firmware does not provide.
* `FS_MAX_FRAMES` (16) includes the handler's own frame, so functions can nest 15 deep.
* Compile-time limits: 16 parameters per function/extern, 8 per event, 32 parameters +
  locals per handler/function (the VM stack is 64 slots), 64 KiB code.

**Faults** (stack overflow, division by zero, budget exceeded, …) abort the current
handler, are reported to the host, and the VM continues with the next event. A faulty
script can therefore never take down the host.

The reported fault *pc* is the address of the faulting instruction, or -1 for a
queue-full fault raised outside a handler (host `post`/`tick`) and for fault 9.

| Fault | Code |
|---|---|
| stack overflow | 1 |
| stack underflow | 2 |
| division by zero | 3 |
| instruction budget exceeded | 4 |
| bad opcode / operand | 5 |
| call depth exceeded | 6 |
| event queue full | 7 |
| unbound extern | 8 |
| dispatch chain limit (script never idle) | 9 |
| type mismatch (bad bytecode, or an extern returned / host posted the wrong type) | 10 |
| out of memory: the strings and json values in use leave no room for a new one | 11 |
| a value that can never fit: a string longer than 65535 bytes, or one value bigger than all of memory | 12 |
| invalid value (`int("x")`, `int(nan)`, `time(2026, 2, 30)`, a bad json path or text, …) | 13 |
| json nested deeper than `FS_JSON_DEPTH` | 14 |

### 7.1 Values in the VM, strings and json

Every stack slot, global and event argument holds a typed value (a type tag plus 8
bytes). The VM checks the tags it depends on: conditions must be bools (in a format-5
image: ints), timer durations ints, an extern's arguments must have its declared types,
an extern's result must have its return type, arithmetic operands must match. A mismatch
is fault 10. Where a value comes from the host (an extern's result, a posted event's
argument, a parameter) the VM converts what is unambiguous: an int for a float; an int for
a bool (non-zero is true) and a bool for an int (1/0), so hosts whose language has no bool
keep working; for a str the host may return a C string, which is copied.
Compiled code never mismatches; the checks keep a corrupt image or a wrong host function
from being misread.

Strings created at run time (`+`, `str()`, `substr()`, extern results, host event
arguments, parameter values) and json arrays and objects share the VM's **memory** of
`FS_MEM_BYTES` bytes, a build option of the host (default 1152, what 16 strings of 64 bytes
took before v7; at most 131068; a host profile declares its own, section 11; v7 called it
`FS_STR_BYTES`, which still sets it). Constants live in the image and take none; a json
constant is made in memory when it is used. Each **block** costs:

* a string of n bytes: `4 + 4·⌈(n+1)/4⌉` (a 4-byte header, the bytes and a NUL, rounded up
  to 4); the empty string costs nothing;
* an array with room for c entries: `8 + 12·c`; an object: `8 + 16·c`. Its keys are strings
  and cost as such; null, bools and numbers inside cost nothing more.

A container made whole (a literal, `json_parse`, a copy, `keys`) has room for exactly its
entries. When a container is full and gets one more (a new key, `append`), a new block
replaces it with room for 4 entries if it had room for fewer than 2, else for twice as
many; the entries move there, and the old block is garbage.

A block **in use** is one a global, the value stack, the event queue or a parameter
change being checked refers to, or one a block in use refers to. Making a block

* faults with **12** if it can never fit: a string over 65535 bytes, or a cost alone
  above `FS_MEM_BYTES`;
* faults with **11** if the costs of the blocks in use, plus its own, are above
  `FS_MEM_BYTES`;
* succeeds otherwise.

This rule is the whole contract: when the VM reclaims memory does not change the outcome,
so both VMs fault at the same instruction. While an instruction or extern runs, its
operands stay on the stack, so they are in use, and so are the blocks an instruction has
made and not yet stored (a copy being made, the keys and values of a json being parsed).
An operation that faults part way keeps what it had done (an `append` loop that runs out
of memory keeps the entries added before). (The C VM allocates from the bottom of memory;
when the next block doesn't fit it **collects**: it marks the blocks in use, slides them
down in order and rewrites every reference, also inside containers, so afterwards exactly
their costs are taken. A pointer from `fs_str()` is therefore valid only until the VM next
makes a block. The Python VM keeps a running total and, when it would pass the limit,
recounts the blocks in use.)

**Copies.** A json is stored as a copy of its containers (strings are shared, being
immutable), so no two variables or entries ever share a container. The compiler copies
(`JCOPY`) where sharing could be told apart; it does not copy a value nothing else refers
to: a literal, `null`, a scalar, the result of a call (`json_parse`, `keys`, a func), a
func's local or parameter being returned. A func's json arguments are copied for it.
`for` copies the value it goes over only if the body may change it, and gives the loop
variable its own copy only if the body changes it. Which copies are made is part of the
compiled code, so both VMs count the same.

`fs_post` copies the host's string arguments into string memory (the queue entry is reserved
first, so the strings already copied are roots); if there is no room the event is not
queued and fault 11 or 12 is reported like a queue-full fault 7. A posted argument of the
wrong type is refused (`FS_ERR_ARG`) without a fault.

`now()` reads the host clock (`fs_set_clock`, `VM(clock=...)`); without one it is 0.

### 7.2 Parameters in the host

**C.** Parameters are numbered `0 .. fs_param_count() - 1` in source order (the same
numbers as their global slots).

```c
int  fs_param_count(const fs_vm *vm);
int  fs_param_id(const fs_vm *vm, const char *name);     /* -1 if unknown           */
const char *fs_param_name(const fs_vm *vm, int p);       /* NULL if unknown         */
const char *fs_param_help(const fs_vm *vm, int p);       /* NULL: none or stripped  */
int  fs_param_type(const fs_vm *vm, int p);              /* FS_INT.., -1            */
fs_value fs_param(const fs_vm *vm, int p);               /* current value           */
fs_value fs_param_default(const fs_vm *vm, int p);
int  fs_param_range(const fs_vm *vm, int p, fs_value *lo, fs_value *hi); /* 1: has one */
int  fs_rule_count(const fs_vm *vm);
const char *fs_rule_message(const fs_vm *vm, int r);     /* NULL if unknown         */

/* One change (4.5): n parameters by number, with their values.  On a rejection
 * *why (if not NULL) says why: see the return values. */
int  fs_set_params(fs_vm *vm, const int *params, const fs_value *values, int n, int *why);
```

| Result | Meaning | `*why` |
|---|---|---|
| `FS_OK` | accepted; `params` queued if started | – |
| `FS_ERR_BUSY` | a handler is running | – |
| `FS_ERR_ARG` | unknown parameter, or a value of the wrong type | position in the arrays |
| `FS_ERR_RANGE` (-15) | a value outside its parameter's range | the parameter |
| `FS_ERR_RULE` (-16) | a rule is broken | the rule (0-based): `fs_rule_message` |
| `FS_ERR_FAULT` (-17) | the check routine faulted | the fault code |
| `FS_ERR_MEM` | no room in string memory for a `str` value (11), or it can never fit (12) | the fault code |

A rejected change reports no fault to `on_fault` (the host gets the reason from the
result). `str` values are copied into string memory, like `fs_post`'s arguments. The checks
are made in this order: busy; each value in turn (`FS_ERR_ARG`, `FS_ERR_MEM`); each value's
range in turn; the rules. `fs_load` refuses an image with more than `FS_MAX_PARAMS`
parameters (`FS_ERR_LIMIT`; default 16, the compiler allows 64; `flowscript size` gives a
program's minimum).

**Python.** `program.params` lists `Param(name, type, default, lo, hi, help)` (`lo` and
`hi` are `None` without a range), `program.rules` the rules' messages.
`Machine(program, params={...})` sets parameters before `start()`; `machine.params` is a
dict of the current values; `machine.set_params(name=value, ...)` makes one change and
raises `flowscript.ParamError` on a rejection (`.reason`: `"busy"`, `"arg"`, `"range"`,
`"rule"`, `"fault"` or `"mem"`; `.why` as `*why` in C; `.message`; `.param` or `.rule`, the
one at fault; `.fault` for a fault code). `machine["name"] = value` and the debugger's
`set_global` refuse parameters: a change goes through the rules.

**Command line.** `flowscript run FILE [SCENARIO] --param NAME=VALUE` (repeatable) sets
parameters before the start; `flowscript params FILE` lists them (type, default, range,
help) and the rules. `flowscript compile --no-help` leaves the help text out of the image.

### 7.3 json and the host

Extern parameters and results and event parameters can be json (image format 8):

```flowscript
extern http_get(str url) -> json
extern publish(str topic, json body)
event reply(json doc, int status)
```

**Into the VM** (an extern's result, an event argument): the VM makes the value in its own
memory, as `json_parse` would: containers exactly as large as needed, made before their
entries, in order. Making it can fault like `json_parse`: 13 for invalid text, 14 for
deeper than `FS_JSON_DEPTH`, 11/12 for no room. A refused extern result faults the
handler at the call; a refused event argument is not queued (`fs_post` returns
`FS_ERR_MEM`, the fault is reported, as for a str that doesn't fit). A wrong type is 10
(an extern) or `FS_ERR_ARG` (`fs_post`).

| C (`fs_value`) | Python | becomes |
|---|---|---|
| `fs_jsontext(text)` | `JText(bytes)` | the parsed text (RFC 8259, as `json_parse`) |
| `fs_null()` | `None` | null |
| `fs_bool`, `fs_int`, `fs_float` | `bool`, `int`, `float` | that scalar (a Python int outside the int range: a float) |
| `fs_cstr(s)` | `str`, `bytes` | a string |
| a json value the VM gave the host | `list`, `tuple`, `dict` (str keys) | a copy |

**Out of the VM** (an extern's arguments, an emitted event's arguments, `fs_global`): the
host reads the VM's value in place; it is valid until the VM runs again (as `fs_str`). C:

```c
int  fs_json_kind(const fs_vm *vm, fs_value v);   /* FS_JSON_NULL, _BOOL, _NUMBER, _STRING,
                                                     _ARRAY, _OBJECT; -1 not a json value */
int  fs_json_len(const fs_vm *vm, fs_value v);    /* entries of an array or object, else 0 */
fs_value fs_json_index(const fs_vm *vm, fs_value v, int i);       /* entry i, else null    */
fs_value fs_json_get(const fs_vm *vm, fs_value v, const char *key); /* an object's key    */
const char *fs_json_key(const fs_vm *vm, fs_value v, int i, uint16_t *len); /* key i / NULL */
```

Scalars are plain values (`FS_INT`, `FS_FLOAT`, `FS_BOOL`, `FS_STR`: read with `fs_str`,
`FS_NULL`); `fs_json_index` walks an object's values in key order too, and `fs_format`
gives the canonical text. Python externs and `on_event` get `None`, `bool`, `int`,
`float`, `str`, `list` and `dict` (copies).

**Text interfaces.** In scenarios (`post`, `extern`), `#FC post` (FSD.md) and `fsd`, a json
argument is JSON text; a word starting with `{` or `[` runs to its matching bracket, so it
may contain spaces. A scenario writes it in canonical form (3.3): a replay shows the
values the VM made, so only then do the traces match.

## 8. Bytecode file format (`.fsb`)

All integers little-endian. Strings are stored as `u16 len, bytes, 0x00` so a C host
can point straight into the buffer.

```
Header (40 bytes)
  0  u8[4]  magic "FSB1"
  4  u16    format version (8 with json in an extern or event signature, 7 with other json,
                              else 6; formats 5 to 7 are still loaded, see below)
  6  u16    flags            bit0: debug section present
                              bit1: needs float values     (refused by FS_NO_FLOAT builds)
                              bit2: needs time values      (refused by FS_NO_TIME builds)
                              bit3: makes strings at run time: CONCAT, a built-in returning
                                    str, an extern returning str or an event with a str
                                    parameter (refused by FS_NO_STR builds)
                              bit4: converts floats or times to or from text: str(float),
                                    str(time), float(str), time(str)
                                    (refused by FS_NO_TEXT builds)
                              bit5: uses json (format 7; refused by FS_NO_JSON,
                                    FS_NO_STR and FS_NO_FLOAT builds); bits 1 and 3 are
                                    set with it
  8  u16    program name     (string index, 0xFFFF = none)
 10  u16    program version
 12  u16    n_strings
 14  u16    n_globals
 16  u16    n_externs
 18  u16    n_events
 20  u16    n_states
 22  u16    n_timers
 24  u16    n_funcs
 26  u16    n_handlers
 28  u32    code_size
 32  u16    n_params
 34  u16    n_rules
 36  u16    check routine    (code offset, 0xFFFF = none: no rules)
 38  u16    reserved (0)

Sections, in this order, immediately after the header:
  strings   n_strings × { u16 len; u8 bytes[len]; u8 0 }
  globals   n_globals × { u8 type; 8 bytes }   initial value (see below), numbered as in 10.5
  params    n_params  × { u16 name; u16 help (0xFFFF = none); u8 flags (bit0: has a range);
                          u8[3] reserved; 8 bytes lo; 8 bytes hi }
  rules     n_rules   × { u16 message }
  externs   n_externs × { u16 name; u8 argc; u8 return type; u32 parameter types;
                          u32 bool mask }
  events    n_events  × { u16 name; u8 argc; u8 bool mask; u16 parameter types }
  states    n_states  × { u16 name }
  timers    n_timers  × { u16 event }
  funcs     n_funcs   × { u16 name; u8 argc; u8 nlocals; u16 code_offset }
  handlers  n_handlers× { u16 state (0xFFFF = global); u16 event; u8 argc; u8 nlocals; u16 code_offset }
  code      code_size bytes
  debug     (if flags bit0)
            u16 n_line_entries × { u16 pc; u16 line; u16 node }
            n_globals × u16 name (string index)
```

Events 0, 1, 2, 3 are always the built-ins `boot`, `enter`, `exit`, `params` (argc 0).
Parameter `p` is global `p` (`n_params <= n_globals`): its type and default are the
global's type and initial value; `lo` and `hi` are encoded like a global's value. A
parameter's name is in the string table also without the debug section (the host sets
parameters by name). The check routine runs like a handler with `argc` 0 and `nlocals` 0
(its locals are pushed by its own code) and ends with `RET` of a bool (4.5; format 5: an int). Each timer
owns one event (named like the timer). The code size is limited to 64 KiB (jump targets
are absolute `u16`).

Type codes: 0 int, 1 float, 2 str, 3 time, 5 bool, 6 json; an extern's return type 4 =
returns nothing. Parameter types are packed 2 bits each, the first parameter in the lowest bits
(externs up to 16 parameters, events up to 8); a bool parameter is the bit of its
position in the bool mask (its 2 bits are 0); in format 8 a parameter whose mask bit is set
and whose 2 bits are 1 is json (other values are refused). A global's 8 bytes are an i64 for int (the
low 32 bits are used) and time, an IEEE double for float, 0 or 1 for bool, and the
string-table index for str; for json 0 (null) or 1 + the string-table index of its
canonical text (3.3), which the VM parses when it resets (a value that doesn't fit in
memory starts as null). Strings may hold any bytes (constant folding can produce
non-UTF-8). A bool parameter has no range. Parameters cannot be json.

**Format 7** is format 6 plus json: type 6, the instructions 70–7E and built-ins 39–49. The
compiler writes it only for programs that use json (bit 5), so a program without json is
format 6 and runs on older VMs. A format-6 image with any of these is refused or faults
with 5 as a bad opcode.

**Format 8** is format 7 plus json in signatures: an extern's return type 6 and json
parameters (above). The compiler writes it only when a signature has json, so other json
programs stay format 7. A format-7 image with either is refused (`FS_ERR_LIMIT`), and
0.15 VMs refuse format 8 (`FS_ERR_VERSION`).

**Format 5** images (0.6 to 0.9) have no bool: no bool masks (an extern entry is 8
bytes, an event's mask byte is reserved), no type 5, no `PUSHB` and no built-ins 37 and
38. The VMs load them and run them as those versions did: comparisons, `NOT` and `BOOL`
give int 0/1 and conditions take ints. A VM knows which it runs by the version field.

### 8.1 Instruction set

Every instruction is a 1-byte opcode followed by its operands.

| Op | Hex | Operand | Stack effect | Notes |
|---|---|---|---|---|
| NOP | 00 | – | – | |
| PUSH | 01 | i32 | → v | |
| PUSH8 | 02 | i8 | → v | small constant |
| PUSHS | 03 | u16 | → s | str constant (string table index) |
| POP | 04 | – | v → | |
| DUP | 05 | – | v → v v | |
| PUSHF | 06 | f64 | → f | float constant |
| PUSHT | 07 | i64 | → t | time constant (ms) |
| PUSHB | 08 | u8 | → b | bool constant (0: false, else true) |
| LOADG | 10 | u16 | → v | global |
| STOREG | 11 | u16 | v → | |
| LOADL | 12 | u8 | → v | local (frame relative) |
| STOREL | 13 | u8 | v → | |
| ADD SUB MUL DIV MOD | 20–24 | – | a b → r | int/int, float/float; ADD/SUB also time±int (ADD int+time), SUB time−time → int ms |
| NEG | 25 | – | a → r | int or float |
| BAND BOR BXOR | 26–28 | – | a b → r | ints |
| BNOT | 29 | – | a → r | int |
| SHL SHR | 2A 2B | – | a b → r | ints |
| CONCAT | 2C | – | a b → s | two strs → a new string (in string memory) |
| EQ NE LT LE GT GE | 30–35 | – | a b → b | two values of one type (str: bytewise; bool: EQ NE only) |
| NOT | 36 | – | a → b | bool or int, `not a` |
| BOOL | 37 | – | a → b | bool or int, `a != 0` |
| JMP | 40 | u16 | – | absolute |
| JZ | 41 | u16 | v → | jump if v is false (bool, or int 0) |
| JNZ | 42 | u16 | v → | jump if v is true (bool, or int non-zero) |
| CALL | 50 | u16 | args → result | user function |
| RET | 51 | – | v → | return v (ends handler at base frame) |
| RET0 | 52 | – | – | return 0 |
| RETN | 55 | u8 n | v1 … vn → | return n results, in order (n > 16: fault 5); the caller gets v1 … vn |
| XCALL | 53 | u16 | args → result | extern (int 0 if it returns nothing) |
| BUILTIN | 54 | u8 | args → result | built-in function by id (`values.BUILTINS`; overloads have their own id) |
| GOTO | 60 | u16 | – | request transition, end handler |
| EMIT | 61 | u16 | args → | queue event + notify host |
| TSTART | 62 | u16 | ms → | one-shot timer (int ms) |
| TEVERY | 63 | u16 | ms → | periodic timer (int ms) |

A result shown as `b` is a bool in a format-6 image and int 0/1 in a format-5 one.
Operand types other than those listed fault with 10. An int is promoted to float by
`BUILTIN 0` (`float(int)`); the compiler emits a small integral float constant as
`PUSH8`/`PUSH` + `BUILTIN 0` (4–7 bytes instead of 9).
| TSTOP | 64 | u16 | – | |
| LOGD LOGI LOGW LOGE | 65–68 | u16 | v1 … vn → | log at level debug/info/warning/error: the u16 is the template string; its `{}` slots give n (n > 16: fault 5); the host's log handler gets the template and v1 … vn |
| PUSHN | 70 | – | → null | |
| JARR JOBJ | 71 72 | u16 c | → j | a new empty array / object with room for c entries |
| JADD | 73 | – | a v → a | append v to the array a (as a literal's entry: no copy) |
| JPUT | 74 | – | o k v → o | set key k (a str) of the object o to v |
| JGET | 75 | – | j k → v | `j[k]` (3.3): the entry, or null |
| JCOPY | 76 | – | j → j' | a copy of a container (anything else is left as it is) |
| JEQ | 77 | – | a b → b | deep equality (3.3) of two json values or scalars |
| JSETG JSETL | 78 79 | u16 g / u8 l, u8 n | k1 … kn v → | path assignment into a global / local (n ≥ 1) |
| JAPPG JAPPL | 7A 7B | u16 g / u8 l, u8 n | k1 … kn v → | `append(v[k1]…[kn], v)`; n may be 0 |
| JREMG JREML | 7C 7D | u16 g / u8 l, u8 n | k1 … kn → | `remove(v[k1]…[kn-1], kn)` (n ≥ 1) |
| JNEXT | 7E | u8 l, u16 end | → x, or jump | the local l holds what a `for` goes over and l+1 the next index (int): if there is an entry at that index, it is pushed (an array's entry or an object's key) and the index counted up; otherwise jump to end |

The path instructions check, in order: the stack and their operands (fault 2, 5, 10); the
depth of the result (fault 14: n + the depth of v above `FS_JSON_DEPTH` for JSET, n + 1 +
that for JAPP); then they walk the path, creating what 3.3 says, and fault 13 where it says.
A new key gets room in its object before the container it leads to is made. JARR and JOBJ
fault 1 on a full stack before they take memory. Built-ins 39–49 are `has`, `len(json)`,
`kind`, `get`, `keys`, `json_text`, `json_parse`, `int(json)`, `float(json)`, `str(json)`,
`bool(json)`; their json arguments may be scalars (int, float, str, bool), taken as json.

### 8.2 Frames

A frame is `{return_pc, base}`. On `CALL f` the caller has pushed `argc` arguments;
the VM pushes `nlocals - argc` int zeros (the compiler initialises locals of other types), and locals are `stack[base + i]`. `RET` pops the
result, truncates the stack to `base`, pops the frame and pushes the result. A handler
is started like a call with the event arguments as its first locals.

### 8.3 Timers

Each timer has `active`, `periodic`, `period`, `remaining` and `owner`. `start`/`start
every` set them and `owner` = the state of the running handler (`boot`: the initial
state). `start every ms` on an active periodic timer with `period == ms` changes only
`owner` (no host call). When a dispatch leaves a state (step 3 of the dispatch rules,
after its `exit` handler, also for a transition back to the same state), the active
timers it owns get the owner LEAVING. The new state's `enter` handler runs; a `start`
there gives a timer the new owner. The next dispatch (step 0) stops every timer still
LEAVING. In C, LEAVING is owner -2.

There are two ways to run the timers; the host picks one before `start()`:

* **Built-in** (default): `tick(ms)` visits timers in index order. For each running
  timer: `remaining -= ms`; if `remaining <= 0` the timer event is queued once, then a
  periodic timer does `remaining += period` (if still `<= 0`, `remaining = period`), a
  one-shot timer stops. The host must call `tick` regularly.
* **Host-managed** (`fs_set_timer_handler` / `on_timer`): the VM never counts time and
  `tick` does nothing. It calls the host's handler with *start* (timer, ms, periodic)
  for every `start`, and with *stop* whenever an active timer stops (`stop`, leaving
  the owning state, `reset`). The host runs the timer however it likes (RTC alarm,
  low-power timer, RTOS timer) so the CPU only wakes up when something is due, and
  calls `timer_expired(timer)` when it fires: if the timer is no longer active the
  call is ignored (a late expiry after a stop); otherwise a one-shot timer becomes
  inactive and the timer event is queued (fault 7 if the queue is full). Periodic
  timers are re-armed by the host. What happens for `ms <= 0` is up to the host
  (firing as soon as possible is recommended).

## 9. Visual model

The visual model is the **AST serialised as JSON** (see `flowscript/ast.py`). Every
node has a stable `id`, a `type` and type-specific fields; statements carry an optional
`note`. The flowchart is a pure function of this JSON (auto-layout), and the formatter
turns the JSON back into canonical source. Editing the chart edits the JSON; editing
the source re-parses into JSON. The compiler emits a *pc → node id* table, which is how
the debugger knows which flowchart node and which logic gate is executing.

## 10. Snapshots, recordings and replay

Both VMs produce and accept the same bytes (checked by the conformance test). All
integers are little-endian.

**Image hash.** The CRC-32 (IEEE 802.3, as zlib's `crc32`) of the exact image bytes
the VM loaded. A `-g` image is a different image (it carries names), with another hash.

### 10.1 Snapshot

The state of an **idle** VM: no handler running, nothing pending (boot, transition,
queued events, timers being stopped). Taking one while busy is an error (`FS_ERR_BUSY`).

```
u8[4] "FSNP"   u16 version (1)   u32 image hash   i16 state (-1: none)   u16 n_globals
n_globals × { u8 type, value }   int: i32   float: f64   time: i64 ms   bool: u8 0/1
                                 str: u8 kind: 0 empty | 1 image string, u16 index |
                                               2 run-time string, u16 len, bytes
                                 json (type 6 for a json global, also when null):
                                      u32 len, its canonical text
u16 n_timers
n_timers × { u8 flags (bit0 active, bit1 periodic), i32 period, i64 remaining, i16 owner }
                                 a stopped timer is all zeros with owner -1
```

Parameters are globals, so a snapshot carries their values.

Restoring replaces the run-time state (as `reset`, then the snapshot's state, globals —
the parameters included — and timers; no `boot`, no `enter`). It checks the hash, the counts and every global's type.
json globals are null until their turn; then the strings and json values are made in
global order. If they don't fit in memory, restoring fails (`FS_ERR_MEM`; Python:
`ValueError`) and the variables are not all restored: start the VM again or restore
another snapshot.
In host-timer mode the host is asked to start every active timer again with its
remaining time (built-in timers keep counting from where they were).

### 10.2 Recording

The VM is deterministic, so a run is reproduced by its inputs. A recording is a sequence
of frames, each `varint length` followed by that many bytes: `u8 tag`, then the payload.
`varint` is LEB128 (7 bits a byte, low first, bit 7 = more); `zigzag` maps signed to
unsigned (0, -1, 1, -2 … → 0, 1, 2, 3 …). Inside frames a value is encoded by the type
the image declares for it, without a tag: int zigzag varint, float f64, time zigzag
varint (ms), str varint length + bytes, bool one byte (0 or 1), json in its **binary
form**:

```
0 null | 1 false | 2 true | 3 int: zigzag varint | 4 float: f64 | 5 string: varint n, bytes
6 array: varint capacity, varint n, n × value
7 object: varint capacity, varint n, n × { varint key length, key bytes, value }
```

It is the value as it is in memory (float bits, the containers' capacities), so the replay
makes it with exactly the same memory as the run. Format-7 recordings of 0.15 wrote a
json SETG as a varint length and its canonical text.

| tag | frame | payload | when |
|---|---|---|---|
| 1 | START | u32 hash, u8 flags (bit0 host timers), bitmap of bound externs (⌈n/8⌉ bytes), the parameters' values by their types (n_params from the image) | `start()` |
| 2 | KEYFRAME | as START, then a snapshot (10.1) | `record_keyframe()`, `restore()` |
| 3 | POST | varint event, its arguments by their declared types | the host posts an event |
| 4 | POSTFAIL | varint fault | the host's post failed (fault 7, 11, 12) |
| 5 | TICK | zigzag ms | `tick(ms)` |
| 6 | EXPIRED | varint timer | `timer_expired(timer)` on an active timer |
| 7 | STEPS | varint n | the steps since the previous input (see below) |
| 8 | RESULT | varint extern, the value by the extern's return type | an extern returned (not for externs without a result) |
| 9 | XFAULT | varint extern, u8 fault[, a refused str (fault 11/12), or json text (any fault): varint len, bytes] | the VM refused an extern's result |
| 10 | CLOCK | zigzag ms | `now()` read the clock |
| 11 | RESET | – | `reset()` |
| 12 | SETG | varint global, the value by its type | the debugger set a global (Python) |
| 13 | PARAMS | varint n, n × { varint parameter, the value by its type } | the host's parameter change was accepted (rejected changes change nothing and are not recorded) |

* Every call of `step` counts (also an idle one). The check routine of a parameter change
  (4.5) runs inside the change, not in steps. The count is handed over as a STEPS
  frame before the next host input (START, KEYFRAME, POST, POSTFAIL, TICK, EXPIRED,
  RESET, SETG, PARAMS) and on `record_flush()`. RESULT, XFAULT and CLOCK happen inside steps and
  are emitted as they happen, so they come before the STEPS frame of those steps.
* Events the VM queues itself (`raise_event`, timers) are not recorded: the replay
  queues them again.
* A recording starts with START; KEYFRAME frames let a viewer join later.

### 10.3 Replay

A replay VM runs the same image. START/KEYFRAME set which externs are bound and whether
timers are host-managed, then `start()` (START) or restore the snapshot (KEYFRAME);
RESULT, XFAULT and CLOCK frames are queued; STEPS n runs n steps, during which every
extern call takes the next queued result (XFAULT: the call faults with that code) and
every `now()` the next clock value; POST, POSTFAIL, TICK, EXPIRED, RESET, SETG and PARAMS
repeat the input (START also sets the recorded parameters before `start()`). A PARAMS
frame the replay VM rejects is an error. The replay therefore goes through exactly the recorded run: the same states,
variables, log statements, raised events and faults. Frames before the first START or
KEYFRAME are skipped. A frame of another image, or a missing result, is an error.

A host input made from inside a callback (e.g. `fs_post` in an extern) is replayed just
before the step it happened in; the outcome is the same.

### 10.4 Text transport

A device often has a single console, shared by boot messages, its own logs and the
recording, and a serial terminal may alter raw bytes. The text transport carries a
recording on such a console as lines (`\n`-terminated; a `\r` before the `\n` is ignored):

| line | meaning |
|---|---|
| `#FS:` hex | one frame (10.2): its bytes in hex (either case), the varint length prefix included |
| `#T:` decimal | the time the lines after it arrived, in ms since 1970-01-01T00:00:00Z (written by a viewer that saves the stream) |
| anything else | console text, not part of the recording |

* The `#FS:` marker may follow other text on the same line (output written into a
  console line already begun); that text is console text.
* A frame line whose hex is invalid, or whose length prefix does not match the bytes on
  the line (a line cut short, or two run together), is damaged: a reader drops it and
  goes on, and the replay rejoins at the next START or KEYFRAME.
* A reader may accept binary recordings (10.2) on the same input: a stream is binary when
  its first two frames (or all of it, when shorter) parse as frames with known tags.
* `fs_record_text()` (C) and `flowscript.transport` (Python) write and read this format;
  `flowscript replay` and `flowscript view` read either format.

### 10.5 Observations (monitor mode)

A recording carries a run's inputs, so a viewer must re-run them on the exact image. An
**observation stream** carries what the program does, so a viewer only shows it: it needs
no copy of the image, and the source names what it sees whichever compiler built the
device's image. The VM writes it to an observe sink (`fs_set_observe_sink`,
`Machine(observe=...)`), with or without a recording, in the frames of 10.2 (and the text
transport of 10.4). Tags start at 16, so a reader tells the two streams apart by their
first frame.

**Numbering.** Globals are numbered in source order: first the parameters, then the
top-level variables, then the variables of each state, states in source order (not the state table's order, where
the initial state comes first). Every compiler numbers them so; a viewer gets the names by
compiling the source and checks the stream's count and types against it.

A *text* is a varint length and that many bytes. A *tagged value* is a `u8` type code and
the value as in 10.2. Values of globals carry no tag: the header declares their types.

| tag | frame | payload |
|---|---|---|
| 16 | START | header: `u8` version (2), text program name, varint program version, `u32` image hash (informational), varint n_globals, n_globals × `u8` type, text current state (empty: none), the globals' values |
| 17 | KEYFRAME | as START: a full picture where a viewer can join |
| 18 | STATE | text: the state just entered |
| 19 | GLOBALS | varint n, n × { varint index, value } in increasing index order |
| 20 | HANDLER | text state, text event (the handler's), varint n, n × tagged argument |
| 21 | LOG | `u8` level, text template, varint n, n × tagged value |
| 22 | EMIT | text event, varint n, n × tagged argument (`raise_event`) |
| 23 | CALL | text extern, varint n, n × tagged argument, then the result: a tagged value; `4` (the extern returns nothing); or the refused marker (`6`; `255` in version 4), varint fault, and the refused text for fault 11/12 of a str extern and for json text of a json extern |
| 24 | FAULT | varint code, text state, text event (of the handler it aborted; empty outside one), zigzag pc |

Version 2 (0.10) added bool values (type 5) and moved CALL's refused marker from `5` to
`6`; a reader accepts version 1 streams, where the marker is `5` and there are no bools.
Version 3 (0.15) adds json values (type 6, a tagged one also for null); it is written
only for programs that use json (format-7 images), so other streams stay version 2.
Version 4 (0.16) is written for format-8 images: an extern's result can be json (type 6),
so the refused marker is `255`.

When they are written:

* START at `start()`; KEYFRAME on `record_keyframe()` (idle only, as for a recording) and
  `restore()`. Both clear the pending changes.
* A global is *changed* when a store gives it a value that differs from the one it holds
  (other type, or int/time value, float bits, str bytes); storing the same value is no
  change. A json global that holds a container counts as changed by every store and by
  every path assignment, `append` and `remove` on it that completes (one that faults part
  way also counts if it had already made the global a container). An accepted parameter change sends its changed parameters in a GLOBALS frame at
  once. Changed globals are sent in one GLOBALS frame when a handler ends (normally, by
  `goto_state` or by a fault), before a STATE or HANDLER frame, and when a step finds
  nothing to do; nothing is sent if nothing changed. A global the host sets
  (`set_global`) is compared the same way. `reset()` drops pending changes.
* STATE when a dispatch enters a state, also the one it is in (`goto_state` to itself:
  its `exit` and `enter` ran). HANDLER when a handler starts, with its arguments.
* LOG, EMIT and FAULT where the VM calls the host's `on_log`, `on_emit` and `on_fault`
  (just before). CALL when an extern returned and its result was accepted, or refused
  (the FAULT follows).

Timers, the event queue, locals and stepping are not observed: use a recording for those.

## 11. Host profiles

A host offers scripts a set of externs and events. A **host profile** writes that set
down, in FlowScript, so a script can be checked against the host before it is deployed
(`flowscript check app.fs --host host.fsh`, `flowscript.HostProfile`). By convention a
profile's file name ends in `.fsh`.

```flowscript
flow bitmaker                     # optional: the host's name

# The fair price of the instrument; 0 until known.  @read
extern fair() -> float
# Place or replace a quote (side 1 = buy, -1 = sell).  @action
extern quote(int side, float price, float size_lots)
# @pure
extern clamp(float x, float lo, float hi) -> float

# Every engine tick: quote here.
event tick
event fill(int side, float price, float size_lots)
```

* A profile holds only `extern` and `event` declarations and notes. Anything else
  (states, functions, variables, constants, timers, parameters) is an error.
* The note above a declaration is its documentation.
* A tag in an extern's note says how a host that runs scripts out of process (a runner
  daemon, a device) provides it. A tag is `@` and a word that doesn't follow a letter,
  digit, `_` or `@`, so an address such as `ops@example.com` is not one.
  * `@read`: returns a value the host knows, which a runner can answer from values the
    host has pushed to it.
  * `@action`: returns nothing; the call is handed to the host.
  * `@pure`: computed by the runner itself, without the host (fsd: from its library).
  * `@store`: a table the runner keeps with the script's snapshot. It comes as a pair:
    the getter `NAME(keys...) -> T` and the setter `set_NAME(keys..., T value)`, both
    tagged, e.g. `mem(int i) -> float` and `set_mem(int i, float v)`.

  Without a tag an extern that returns a value is `@read`, and one that returns nothing
  is `@action`. The following are errors:
  * an `@action` that returns a value;
  * a `@read` or `@pure` that returns nothing;
  * a `@store` getter without its setter, or with types that don't match;
  * an unknown tag, two tags, or a tag on an event.

  `fsd`, the runner daemon, binds externs by these kinds (FSD.md).
* The tags change nothing in a script. Scripts declare their externs and events as
  before, and the compiler doesn't read profiles.
* **Limits.** `@limits NAME=N ...` in the profile's own note (above `flow`) states the
  host VM's limits. The only one so far is `mem_bytes`, its memory for strings and json
  (`FS_MEM_BYTES`, 7.1; 1152 if not stated; `str_bytes`, its name before 0.15, still
  works). `flowscript run --board B` / `--host H.fsh` runs scripts with them, so a desktop
  run faults where the host would. The ESP32 boards' profile says
  `# @limits mem_bytes=8192`.

**Checking a script.** A script fits a host when:

1. every extern it declares is in the profile, with the same parameter types and the same
   return type (or none); and
2. every event it declares is in the profile, with the same parameter types, unless the
   script raises it itself (`raise_event`) and the profile doesn't declare it: such
   an event is the script's own.

Parameter names don't matter, only their types. Timers and the built-in events (`boot`,
`enter`, `exit`, `params`) are the script's. A script may use fewer externs and events
than the host offers. The check works on source (problems carry its line numbers) and
on bytecode (from the image's tables).
