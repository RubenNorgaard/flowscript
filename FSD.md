# fsd: the FlowScript runner daemon

`fsd` runs many FlowScript programs ("runners") in one small C process, built on
`c/flowscript.c`. Clients deploy, configure, start and watch runners. *Adapters* connect
them to the world: they push values and events in and receive the scripts' actions. The
daemon never compiles: clients compile and send images (`flowscript ctl`,
`flowscript.daemon`).

```
make -C c fsd
c/fsd -d /var/lib/fsd -s /run/fsd/fsd.sock [-t TICK_MS] [-n SNAPSHOT_SECS]

flowscript ctl deploy maker app.fs --host bitmaker.fsh --start
flowscript ctl params maker size 2.0
flowscript ctl status maker
flowscript ctl tail maker | flowscript view app.fs       # live, in the browser
```

200 runners of a trading script use about 7 MB, and a handler run costs a few
microseconds (on an M-series Mac: 200 runners × 1000 ticks in 1.3 s CPU, all actions
pushed to an adapter, against 10 s for the same work in Python `Machine`s).

## 1. Transport and syntax

* A Unix stream socket, mode 0660: whoever can open it controls the runners. For other
  machines, forward it, e.g. `ssh -L /tmp/fsd.sock:/run/fsd/fsd.sock host`.
* UTF-8 lines ending in `\n`, at most 16 MiB. Words are split on whitespace; a word starting
  with `"` runs to its closing quote. Values are written by type, as in scenarios and
  traces: `12`, `2.5`, `true`, `"a b\n"`, and times as `2026-12-09T12:00:00.000Z` or ms since
  1970. An adapter may give `1`/`0` for a bool and `true`/`false` for an int (as the C API).
* **Requests** are answered in order: zero or more data lines starting `= `, then
  `ok [WORDS]` or `err CODE MESSAGE`.
* **Pushed lines** start with `> RUNNER ` and may come before a reply. They are actions,
  stream lines, logs, emits, faults and notices. A client that falls more than 8 MiB
  behind loses pushed lines, never replies. When it catches up it gets
  `> * notice dropped N`, and its observe/record streams get a keyframe to rejoin at.
* Bytes (images, source) travel as hex in one word.

## 2. Runners

A runner has a name (`[A-Za-z0-9_.-]`, 1–64, not starting with `.`), an image, optionally
its source (so viewers can name things), the kind of each extern, parameter values, a
clock mode, and a run state: running or stopped.

| request | reply / effect |
|---|---|
| `hello` | `ok fsd PROTOCOL N_RUNNERS` (protocol 1) |
| `deploy R IMAGE_HEX [source=HEX] [NAME=KIND ...]` | `ok HASH running\|stopped`. The image must pass `fs_load` (`err image ...`). Kinds: section 3. A new runner is stopped. A running runner restarts with the new image: from its snapshot if the image is the same, from `boot` if not. Parameters keep their values where the name and type still fit. |
| `start R` | `ok restored` (from its snapshot, if it belongs to this image) or `ok boot`; `ok running` if it already runs |
| `stop R` | Runs to idle, snapshots, stops. |
| `reset R` | `fs_reset`, then `fs_start`; the parameters keep their values. |
| `remove R` | Stops R and deletes it and its files. |
| `params R NAME VALUE ...` | One atomic change (`fs_set_params`). `ok`, or `err range NAME`, `err rule "MESSAGE"`, `err busy`, `err fault`, `err arg ...`. Allowed while stopped (configure before `start`). |
| `clock R wall\|external` | `wall` (default): `now()` is UTC wall time and fsd runs the timers. `external`: lock-step, section 4. |
| `list` | `= R running\|stopped STATE HASH PROGRAM` per runner |
| `status R` | `= run`, `= clock`, `= image HASH PROGRAM`, `= state`, `= param NAME VALUE`, `= global I VALUE` (SPEC 10.5 order), `= extern NAME KIND`, `= fault CODE PC STATE MS` (the last 10), `= stat NAME N` (posts, actions, unattached, faults, unset, logs, runs, run_us, max_run_us) |
| `source R` | `= HEX` (empty: deployed without source) |
| `store R` | `= NAME(ARGS) VALUE` per entry of its store (section 3) |
| `snapshot R` | Writes the snapshot now: `ok BYTES` |
| `profile R` | Per handler since deploy: `= handler STATE EVENT RUNS INSTRUCTIONS MAX FAULTS`. Also `= extern NAME CALLS`, `= budget N` (instructions per handler run), `= run_us`, `= max_run_us`. These are the counts `flowscript profile` gets by replaying a recording. |

**Files.** `STATE_DIR/R/` holds `image.fsb`, `source.fs`, `kinds`, `params`, `clock`,
`snapshot`, `store`, `rng` and `running` (a marker).
* Snapshots are written on `stop`, `deploy` and SIGTERM/SIGINT, and every `-n` seconds
  (default 10) when they changed. Every write goes to a temporary file and is renamed.
* When fsd starts, every runner with the marker starts again, from its snapshot. Its
  variables, state, timers, parameters, store and random generator are as they were.

## 3. Externs

Every extern of an image is bound when it is deployed, by its kind. The kinds come from
the host profile (SPEC 11): `flowscript ctl deploy --host` and `Client.deploy(host=)`
send them as `NAME=KIND`. Without a kind, an extern that returns a value is `read` and
one that returns nothing is `action`.

* **read**: the value comes from a table that adapters fill with
  `set R|* NAME [ARG ...|*] = VALUE`.
  * Arguments are matched by their canonical text. A lookup tries this runner with these
    arguments, this runner with `*`, every runner (`*`) with these arguments, then `*`
    with `*`.
  * A value that isn't there makes the call fault, so the handler stops. fsd pushes
    `> R notice unset NAME(ARGS)` and counts it in `stat unset`. The call returns a value
    of the wrong type, so the fault is code 10.
  * A missing price never reads as 0. Give defaults explicitly, e.g. `set * mem * = 0.0`.
* **action**: the VM goes on at once. Each call is pushed to the connections attached to
  the runner, in call order: `> R action NAME ARG ...`. Calls with nobody attached are
  counted in `stat unattached`.
* **pure**: computed by fsd. The library has `clamp(float x, float lo, float hi) -> float`
  (hi wins when it is below lo) and `round_even(float) -> float` (halves to even). It
  also has `random() -> float` in [0, 1) and `random_int(int lo, int hi) -> int`: a
  xorshift generator per runner, seeded from the runner's name and kept with its
  snapshot, so a runner's sequence is repeatable. A deploy naming any other `pure`
  extern, or these with other types, is refused (`err pure`).
* **store**: a per-runner table kept with the snapshot. `NAME(keys...) -> T` reads it,
  and is the zero of T until set. `set_NAME(keys..., T value)` writes it, so a write is
  read back at once with no round trip. Adapters see it with `store R`.

There are no synchronous remote calls. A VM can't wait inside a handler, and a round
trip per call would make every handler as slow as the network.

## 4. Adapters and time

* `attach R|*`: this connection receives R's (or every runner's) actions, emits
  (`> R emit EVENT ARG ...`, from `raise_event`), faults (`> R fault CODE PC STATE`) and
  notices. `detach` undoes it. Any connection may `set` and `post`.
* `post R|* EVENT ARG ...`: queues an event for R, or for every running runner that
  declares it (`*`). The reply is `ok N`, the number that took it. A free-running runner
  then runs to idle. Built-in events (`boot`, `enter`, `exit`, `params`) can't be posted.
  A json argument is JSON text (`post R reply {"status": 200, "items": [1, 2]} 200`): a
  word starting with `{` or `[` runs to its matching bracket, spaces included.
* **Free-running** (`clock R wall`): `now()` is wall time, and fsd advances the timers
  every `-t` ms (default 10).
* **Lock-step** (`clock R external`): time moves only on `run T [R ...]`.
  * The external-clock runners (or those named) advance their timers to T, expiry by
    expiry: `now()` reads each expiry's time, and a periodic timer fires once per period.
  * Then they run to idle, which handles the queued events. The reply is
    `ok T N_RUNNERS`, and the actions taken come before it.
  * A tick of a trading engine: `set` the prices, `post * tick`, `run T`. Read the actions,
    then apply the engine's own risk checks and order manager to them.
  * Backtests stay deterministic: `now()` is the engine's time, and `random` is seeded per
    runner.
  * To run timers before the tick's event, use `run T`, then `post`, then `run T` again.

## 5. Watching

* `subscribe R observe|record|log` (and `unsubscribe`).
  * `observe` and `record` push `> R #FS:HEX` lines (SPEC 10.4) of the observation stream
    (10.5) or of the recording (10.2), starting with a keyframe.
  * `log` pushes `> R log LEVEL "MESSAGE"` for log statements, plus the runner's faults
    and notices.
* The VM's sinks are set only while someone subscribes, so unwatched runners pay nothing.
* `flowscript ctl tail R` prints the `#FS:` lines: pipe them into
  `flowscript view app.fs` or `flowscript replay`.
* `Client.monitor(R)` returns a `flowscript.Monitor` fed from the stream, with names from
  the source fsd keeps.

## 6. Clients

* `flowscript.daemon.Client(socket)` has a method for each request.
  * `deploy(name, source | Program | image, host=, kinds=)` checks the host profile
    before sending.
  * `subscribe(name, kind, fn)`, `monitor(name)` and `pump(timeout)` handle what fsd
    pushes.
* `flowscript.daemon.Adapter(socket)` attaches to every runner. Its `set` and `post` are
  the client's, and `run(t)` returns the actions the scripts took (`Action(runner,
  name, args)`).
* `flowscript ctl` is the same as a command line (`flowscript ctl help`).
* Several servers means several daemons; a client connects to each and decides where
  runners go.

## 7. fsdev: one program on a device

The device runtime (`c/fsdev.c`; the ESP-IDF port in `esp/`, the desktop simulator
`c/fsdev-sim`) speaks a small version of this protocol over the device's console. The console
is shared with boot messages and the firmware's own logs, so every line carries a marker,
and anything without one is left alone:

| line | from | meaning |
|---|---|---|
| `#FC WORDS...` | host | a request |
| `#FR = ...` | device | a data line of the answer |
| `#FR ok [WORDS]` / `#FR err CODE MESSAGE` | device | the end of the answer |
| `#FN KIND WORDS...` | device | a notice: `log LEVEL "TEXT"`, `fault CODE PC STATE`, `start HOW`, `sleep MS`, `frame-dropped BYTES` (an observation frame too big for the device's buffer), `observe-off nomem BYTES` (after a reboot, no heap for the frame buffer) |
| `#FS:...` | device | an observation frame (SPEC 10.4/10.5), while observed |

Requests: `hello` (`ok fsdev 1 BOARD loaded|empty NAME`), `status` (`run`, `board`,
`limit mem_bytes N` (the VM's memory for strings and json; older firmware: `str_bytes`), `image HASH NAME SLOT`, `state`,
`param NAME VALUE`, `global I VALUE` (a value ends in `...` if the device had no heap to show it whole), `fault ...`, `stat ...`),
`params NAME VALUE ...` (atomic, as on fsd; kept in the device's store), `start`, `stop`,
`reset`, `post EVENT ARGS` (json arguments as JSON text, as on fsd; `err full` if the VM
refused one, the fault follows), `observe on|off` (kept across reboots; a keyframe first; the
frame buffer is taken from the heap while observing, `err mem` if there is no room), and deploy:

```
#FC deploy-begin SIZE            -> #FR ok SLOT CHUNK       (A or B: the slot that isn't running)
#FC deploy-data OFFSET HEX       -> #FR ok DONE             (in order, at most CHUNK bytes)
#FC deploy-end CRC32             -> #FR ok HASH | #FR err image|unbound|hash ...
```

The new image replaces the running one only if it loads, the board binds every extern
it calls, and its hash (the CRC-32 the loader checks) is the one sent. Otherwise the old
program carries on. Parameters the new program still has keep their values. There is
one program per device, so there are no runner names, no lock-step `run`, and none of
the `read`/`store` kinds: the board's externs are C functions.

**Over the network.** A device on Wi-Fi also takes requests on TCP port 4747, with the
same lines, and goes by `NAME.local` on mDNS (service `_flowscript._tcp`, TXT `board=`).
The rules:

- **A token first.** A network client must send `#FC auth TOKEN` before anything else. A
  wrong token gets `#FR err auth ...`, and the device closes the connection.
- **No token, no network.** A device with no token set refuses every network client.
- **One client at a time.** A second one gets `#FR err busy`.
- **Answers go to the requester.** The answer to a request goes only to whoever sent it, the
  console or the client. The device's own output (notices, frames) goes to both.
- **Console only for some requests.** These requests change the name, the token and the
  secrets, and they are refused from the network (`#FR err denied`):

```
#FC name [NEW]                   -> #FR ok NAME             (NEW: 1..32 of a-z, 0-9, '-')
#FC token                        -> #FR ok set|none
#FC token set TOKEN | clear      -> #FR ok                  (16..64 of A-Z, a-z, 0-9, '-', '_')
#FC auth TOKEN                   -> #FR ok                  (on the console: always)
#FC secret                       -> #FR = secret NAME ...   #FR ok N     (the names only; also over the network)
#FC secret set NAME VALUE        -> #FR ok                  (NAME: 1..15 of A-Z, a-z, 0-9, '_';
                                                             VALUE: 1..512 printable, no spaces)
#FC secret clear NAME            -> #FR ok
```

**Secrets.** A device keeps up to 8 secrets in its key-value store. `${NAME}` in the URL or
a header of an `http_request` (https only) becomes the secret's value on the device, so an
API key never appears in the script, its recordings or the live view. No request reads a
value back (`flowscript device secret set NAME` asks for it without echo).

## Decisions (from the review of the draft)

1. **`mem`/`set_mem`** became the `@store` kind. With `set_mem` as an asynchronous
   action, `mem` would read the old value until the adapter's next update.
2. **`@pure`** is a fixed library in fsd: bitmaker's `clamp`, `round_even` and a seeded
   `random`/`random_int`. An unknown pure extern is refused at deploy, never guessed.
3. **A missing `@read` value faults** instead of reading as zero: a price of 0 is a
   dangerous default.
4. **fsd went straight to C**, tested from Python (`tests/test_daemon.py` runs it under
   ASan). There is no Python twin: its runtime behaviour is the C VM's, which the
   conformance test already ties to the Python VM.
5. **One build-time `FS_MAX_*` for all runners**, with parameters raised to the
   compiler's 64. Images that need more are refused at deploy (`err image`).
