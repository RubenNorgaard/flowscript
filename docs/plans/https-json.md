# HTTPS + JSON for scripts on the ESP32-C6 (done in 0.17, differently)
**Done (2026-12-11), on top of the `json` type:** see "Settled in 0.17" in `json.md`. The
path functions below were not built; the certificates, secrets and partition parts were.

Parked on 2026-12-10, to resume after strings move to one byte budget per VM (SPEC v7, 0.14.0).
The 64-byte assumptions below become "the board's string budget" (8 KB on the ESP32 boards).

- **Decisions taken:** public servers only (ESP-IDF's certificate bundle); responses up to
  ~16 KB, kept on the board and read by path. JSON text never enters the VM.
- **API:**
  - building: `http_new(method, url)`, `http_url`, `http_query`, `http_header`,
    `http_header_secret`, `http_query_secret`, `json_set_int/float/bool/str/null(path, v)`,
    `http_send(timeout_ms) -> id`;
  - the answer: `event http_done(id, status)` (negative statuses: no connection, TLS,
    timeout, too large, not JSON);
  - reading: `json_has/int/float/bool/str/count/key(path)`, `http_text()`.
- **Secrets:** `#FC secret set NAME VALUE | clear | list` in NVS, console only; they never
  enter the VM.
- **Code:**
  - `c/fsjson.c`: a path reader over the response text, and a builder from a node arena;
  - `c/fshttp.c`: the externs and the request state, with port hooks;
  - `fshttp_esp.c`: a worker task, esp_http_client with the certificate bundle and a
    16 KB body;
  - the simulator prints requests, and `sim http-reply/http-fail` play the server.
- **Memory and flash:**
  - mbedTLS with dynamic buffers;
  - the smaller (common) certificate bundle;
  - factory partition 0x180000 → 0x280000, with NVS kept (one USB flash; deployed scripts
    must be deployed again).
- **Examples:** `weather.fs` (open-meteo, no key) and `post_reading.fs` (httpbin echo, a
  bearer token as a secret).
- **Verification:**
  - simulator tests against Python's `json`;
  - on the board: compare with curl; run with BLE active and watch the heap.
