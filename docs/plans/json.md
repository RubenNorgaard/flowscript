# A `json` type for FlowScript

## Goal
Scripts work with structured data: build it, read it, send and receive it. This is mostly
for JSON over HTTPS, and also for grouping values. It replaces the path-function design in
`https-json.md`.

Decided with the user on 2026-12-10:
- **One dynamic type, named `json`.** No statically typed dicts or lists.
- **Copying:** `b = a` copies, so changing `b` never changes `a`.
- **Missing key or index:** reading one gives `null`.
- **No records.** `json` also serves for grouping values.

## The language (SPEC v8)

### Values
- A `json` is null, bool, number (int or float), string, array or object.
- Objects keep their keys in insertion order.
- Nesting is limited to `FS_JSON_DEPTH` levels (default 16); going deeper is fault 14.
- A `json` variable starts as `null`. A global may have a constant literal initializer.

### Literals and conversions
```flowscript
json r = {"device": name, "temp": t, "tags": ["garden", 3, true, null], "meta": {}}
json empty = []
```
- An int, float, str or bool converts to `json` implicitly: in a literal, when assigned
  to a `json`, as an argument, and in a comparison with a `json`.
- A `time` does not convert: write `str(t)`.
- Back out, it is always explicit: `int(j)`, `float(j)`, `str(j)`, `bool(j)`.
  - The wrong kind is fault 13, and so is `null`.
  - `float()` takes an int-kind number.
  - `int()` of a float-kind number truncates, as `int(float)` does.
  - `str()` of a string gives its text; of anything else it is fault 13 (use
    `json_text`).

### Reading
- `j["key"]` and `j[i]` give a `json`.
- A missing key, an index out of range, or indexing something that is not a container
  gives `null`.
- `null` propagates, so `w["a"]["b"]["c"]` is safe when parts are missing.

### Writing (path assignment)
```flowscript
w["a"]["b"] = 5
```
- The path changes the variable in place.
- Missing object keys along the path are created as `{}`.
- Writing through a non-container, or to an array index ≥ its length, is fault 13. Use
  `append` to grow an array.

### Built-ins
| Call | What it does |
|---|---|
| `has(j, key)` | `bool`: the object has this key |
| `len(j)` | `int`: entries of an object or array, bytes of a string, 0 otherwise |
| `kind(j)` | `str`: `"null"`, `"bool"`, `"number"`, `"string"`, `"array"` or `"object"` |
| `get(j, key_or_index, default)` | the value, or the default where reading gives `null` |
| `keys(j)` | an array of an object's keys |
| `append(arr, v)` | adds to an array variable or path (a statement) |
| `remove(j, key_or_index)` | removes from an object or array variable or path (a statement) |
| `json_text(j) -> str` | canonical compact JSON text |
| `json_parse(s) -> json` | parses text; invalid JSON is fault 13 |

### Loops (new statement)
```flowscript
for x in arr:
for k in obj:
```
- Over an array, `x` is each element, as `json`.
- Over an object, `k` is each key, as `json` strings.
- Over anything else, the loop runs zero times.
- The loop goes over the value as it was when the loop began, even if the body changes the
  variable.
- It is one flowchart loop node, like `while`, and counts against the instruction budget.

### Equality
- `==` and `!=` compare deeply.
- Objects compare equal when they have the same keys and values, in any order.
- An int and a float compare by value.
- There is no `<` for `json`.

### Where `json` is not allowed (compile errors)
- as a parameter type;
- in the condition of `if` or `while`;
- in `+` (use `json_text` and string concatenation).

## Memory
- **One memory for everything made at run time.** Strings and containers share it.
  - The setting is renamed `FS_MEM_BYTES` (`@limits mem_bytes=`).
  - `FS_STR_BYTES` and `str_bytes` stay as aliases.
- **The fault rule is unchanged** (SPEC 7.1): fault 11 iff the objects in use plus the new
  one exceed the memory; fault 12 iff one object can never fit.
- **Costs are defined in the spec**, so both VMs count the same:
  - a container has a header plus a capacity of entries;
  - capacity starts at 4 and doubles when full; the old block becomes garbage;
  - an array entry is a tagged value of 12 bytes;
  - an object entry is a key reference plus a tagged value, 16 bytes;
  - strings cost what they cost today.
- **Copying shares strings** (they are immutable): a deep copy copies only the containers.
- **When copies happen:** storing a `json` into a variable or container copies it, unless
  the value is fresh (a literal, `json_parse`, an extern or event result) and owned by
  nothing else. Reading, indexing and passing to built-ins never copy.
- **The collector** walks containers from the roots, bounded by `FS_JSON_DEPTH`. It then
  compacts as now, rewriting references inside containers too.
- **ESP32 boards:** the memory grows from 8 KB to 32 KB (Kconfig and `@limits`), within the
  41 KB freed in 0.14. A parsed document takes about 1.5–2× its text.

## Bytecode (image format 7)
- **Types:** type code 6 is `json`; it may appear in globals, locals, extern and event
  tables. `FLAG_JSON` (32) / `FS_NO_JSON`; it requires run-time strings.
- **New opcodes (as built, SPEC 8.1):**
  - `PUSHN` (null);
  - `JARR u16` / `JOBJ u16` (an empty array or object with room for n entries), filled by
    `JADD` / `JPUT`: a literal is built entry by entry, so it has exact capacity and its
    entries may be expressions (the planned `JNEW`/`JLIT` were dropped);
  - `JGET` (`c k → v`), `JCOPY`, `JEQ`;
  - `JSETG u16 u8` / `JSETL u8 u8` (path assignment into a global or local: n keys, then
    the value), `JAPPG`/`JAPPL` and `JREMG`/`JREML` in the same form;
  - `JNEXT u8 u16` for `for` (two hidden locals: the value and the next index).
- **json globals** start from their canonical text in the string table (type 6, payload
  0 = null or 1 + string index).
- **Built-ins:** `has`, `len`, `kind`, `get`, `keys`, `json_text`, `json_parse`, and the
  conversions.
- **On the stack,** a `json` is either a reference to a container or an inline scalar.
  Scalars are never boxed.
- **Compatibility:** format-5 and format-6 images run as before. VMs older than 0.15
  refuse format 7.

## Where `json` crosses a boundary: canonical JSON text
- **Snapshots:** a json global is stored as type 6, u32 length, text.
- **Recordings and observation frames:** varint length + text. Observation streams of
  json programs are version 3, so older viewers refuse them clearly.
- **The trace format:** canonical text.
- **Canonical form:**
  - compact (no spaces);
  - keys in insertion order;
  - numbers as the VMs already print them, ints as ints;
  - strings escaped as JSON requires.

  Both VMs produce exactly the same bytes, and the conformance tests check that.

## Host API (C and Python)
- **Into the VM:**
  - text arrives as `FS_JSONTEXT` (like `FS_CSTR`), and the VM parses it into its memory:
    extern results, `fs_post` arguments, snapshot restore;
  - the Python VM takes dict, list, str, int, float, bool and `None`.
- **Out of the VM:**
  - `fs_json_format(vm, value, buf, size)` writes canonical text;
  - accessors (`fs_json_kind`, `fs_json_len`, `fs_json_get`, `fs_json_index`) let a C
    host read a value without text;
  - the Python VM gives plain dicts and lists.
- **The device runtime:** `#FC post EVENT {...}` takes JSON text arguments, and `status`
  prints json values as text.

## Tools
- **The compiler:** typing for `json`, implicit wrapping, path-assignment targets,
  `for`, literals (folded to `JLIT` when constant), and errors for where it isn't
  allowed.
- **The printer and formatter:** literals across several lines keep their layout.
- **The flowchart** (svg, mermaid, the visual model): a `for` node.
- **The debugger and the viewer:** json values shown as a collapsible tree.
- **The size report:** `FS_MEM_BYTES` and `FS_JSON_DEPTH`; `json` features in the
  switch table.
- **Host profiles:** `json` in extern and event signatures.

## Tests
- **Conformance programs:**
  - building, reading, path writes, null propagation, `for` over arrays and objects,
    deep equality;
  - copying, where changing a copy leaves the original;
  - `json_text` / `json_parse` round trips, including escapes, unicode and numbers;
  - faults 11/12/13/14 at exact instructions;
  - snapshots holding json.

  Each runs under the default memory and under the 256-byte runner.
- **The C API test:** text in and out, accessors, a collection while nested values are in
  use, depth limits.
- **The fuzzer:** corrupted format-7 images, and random JSON text into `json_parse` in
  both VMs (they must agree, and must not crash).
- **The device simulator:** posting json events, `status`, the live view of json values.
- **The board:** parse a ~10 KB weather response from a scenario, read fields, observe it.

## Releases
1. **0.15 (SPEC v8, format 7):** the type inside scripts. The language, both VMs, the
   collector, snapshots, recordings and the live view, the debugger and viewer, the
   flowchart, `FS_NO_JSON`.
2. **0.16:** the host API (externs and events with `json`, the C accessors), the device
   runtime, ESP memory at 32 KB.
3. **0.17:** HTTPS on the ESP32-C6, rewritten on top of `json`:
   - `http_request(method, url, json headers, json body) -> int id`;
   - event `http_done(int id, int status, json body)`;
   - secrets kept by the board and referred to by name in headers;
   - the certificate bundle and the larger app partition, as planned in `https-json.md`.

## Settled in 0.15
- Costs: a container is 8 + 12 bytes per slot (array) or 8 + 16 (object); made whole with
  exact capacity; when full it grows to 4 slots if it had fewer than 2, else twice as
  many. Nesting deeper than `FS_JSON_DEPTH` is fault 14.
- json was not yet allowed in extern and event signatures (done in 0.16).
- `FS_NO_JSON` leaves out about 11 KB of code on a Cortex-M4 (13 KB in 0.16).

## Settled in 0.16
- Image format 8, written only when an extern or event signature has json: an extern's
  return type 6; a json parameter is marked in the bool mask with type bits 01. A 0.15 VM
  refuses it (`FS_ERR_VERSION`), and a format-7 image with that encoding is refused.
- Into the VM: `fs_jsontext(text)`, `fs_null()`, scalars, `fs_cstr` for a string, or a json
  value the VM gave the host (copied). Python: `JText`, plain Python values, JBlob.
  `raise_event` hands the queued event a copy.
- Out: `fs_json_kind/len/index/get/key` read in place (no `fs_json_format`: `fs_format`
  already writes canonical text). Python's `Machine` converts to plain lists and dicts.
- Recordings carry json in a binary form (the value as it is in memory: float bits and
  capacities), so a replay makes exactly the same blocks; snapshots keep canonical text.
  XFAULT and the observation CALL keep refused json text.
- Observation stream version 4 for format-8 images: the refused marker moved from 6
  (now json) to 255.
- json needs floats: the compiler sets the float flag for json programs, and
  `FS_NO_FLOAT` builds have no json (a C build without floats faulted on `2.5` where Python
  did not).
- Scenario and console words starting with `{` or `[` run to the matching bracket.
  Scenarios must write json in canonical form, since the replay shows the values the VM
  made.
- ESP32 boards: 32 KB of memory for strings and json (`CONFIG_FLOWSCRIPT_MEM_BYTES`,
  `@limits mem_bytes=32768`). The observation frame buffer (2 × memory + 4 KB) is taken
  from the heap only while observing.

## Settled in 0.17 (HTTPS)
- `http_request(str method, str url, json headers, json body) -> int` and
  `event http_done(int id, int status, json body)`. The id is 0 only when 4 requests are
  already waiting (then no event); every other failure comes as `http_done` with a negative
  status, so a script handles every outcome in one place.
- The response body is parsed when Content-Type says JSON, else it is the text as a json
  string. A body that doesn't fit the VM (or isn't valid JSON) gives -7: the post is retried
  without the body, and the fault (11/13/14) is reported.
- Secrets: `${NAME}` in the URL and header values, filled in by `c/fshttp.c` on the device,
  https only; `#FC secret set|clear` on the console (8 of them, in one key-value entry). The
  VM, recordings and observation only ever see `${NAME}`.
- Portable core `c/fshttp.c` (queue, request building, delivery between handlers via
  `fshttp_poll`); `fshttp_esp.c` runs one request at a time on a worker task with
  esp_http_client (redirects, certificate bundle "common", dynamic TLS buffers, 16 KB body,
  15 s timeout); the simulator prints requests and `sim http-reply/http-fail` answer them.
- Factory partition 1.5 → 2.5 MB: the C6 image is 1.56 MB with HTTPS.

## Open points for later
- Snapshots store json as canonical text, so a float that doesn't round-trip in 15 digits
  and the containers' spare capacity are not restored exactly (the binary form of
  recordings could serve here too, with a snapshot version 2).
- Whether `for` also gets an index form (`for i, x in arr:`).
- Int literals beyond the int range wrap silently today (`3000000000` becomes
  `-1294967296`, also inside a json literal); a compile error would be kinder.
