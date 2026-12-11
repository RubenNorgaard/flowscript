# FlowScript on ESP32

An ESP-IDF component that runs one FlowScript program on a dev board and lets you
deploy, configure and watch it over the USB console, without reflashing the firmware.

```
esp/components/flowscript   the component (the VM from c/, the device runtime c/fsdev.c, the ESP port)
esp/examples/blink          firmware with a built-in program (main/blink.fs)
flowscript/boards/*.fsh     what scripts may use on the boards (host profiles, SPEC 11)
```

## Boards

| board               | LED (WS2812 unless noted) | BOOT button | console          |
|---------------------|--------------|-------------|------------------|
| esp32c6-devkitc-1   | GPIO 8       | GPIO 9      | USB-Serial-JTAG  |
| esp32c3-devkitm-1   | GPIO 8       | GPIO 9      | USB-Serial-JTAG or UART0 |
| esp32s3-devkitc-1   | GPIO 48      | GPIO 0      | USB-Serial-JTAG or UART0 |
| xiao-esp32c6        | GPIO 15, plain, active low | GPIO 9 | USB-Serial-JTAG |
| xiao-esp32c3        | none         | GPIO 9      | USB-Serial-JTAG  |
| xiao-esp32s3        | GPIO 21, plain, active low | GPIO 0 | USB-Serial-JTAG |

On a board with a plain LED, `led(r, g, b)` turns it on if any colour is above 0. For the
XIAO boards, build with their defaults:
`idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.xiao" set-target esp32c6`.

Pins are Kconfig options (`idf.py menuconfig` → FlowScript). Tested on a Seeed Studio XIAO ESP32C6
(ESP-IDF 5.4: deploy, rollback, parameters, ADC/GPIO, observation, deep sleep and wake);
the C3 build compiles; the S3 port is the same code but hasn't been built or run yet.

After a reset or a wake from deep sleep the USB console comes back a moment before the
runtime listens: `flowscript device` waits for it (`Device.wait_ready()` from Python).

Every board offers the externs and events of `flowscript/boards/esp32_devkit.fsh`:

```
extern led(int r, int g, int b)            @action
extern gpio_write(int pin, int level)      @action
extern gpio_read(int pin) -> int           @read
extern gpio_watch(int pin)                 @action   (then: event gpio(pin, level) on each edge)
extern adc_mv(int channel) -> int          @read     (ADC1, calibrated where the chip allows)
extern deep_sleep(int ms)                  @action   (once idle; resumes with wake(1))
event button(bool pressed)
event gpio(int pin, int level)
event wake(int cause)
```

A script declares the ones it uses (`extern led(int r, int g, int b)` ...), as on any host.
Firmware adds its own externs with `cfg.externs` and raises its own events with
`fsdev_esp_post()` (see `include/fsdev_esp.h`).

## Build and flash

Since 0.17 the firmware has a 2.5 MB app partition (`partitions.csv`, for HTTPS). A board
flashed with an older build needs one full `idf.py flash`. The program deployed to it is
lost then (the image slots move, so the board runs its built-in program until you deploy
again). Its Wi-Fi networks, parameters and token stay (NVS is where it was).

```
cd esp/examples/blink
idf.py set-target esp32c6
idf.py build flash
```

The build compiles `main/blink.fs` with the `flowscript` package from this repository
(or an installed `flowscript-vm`) and embeds it as the program to run until another is
deployed. The partition table has two 64 KiB image slots, `fs_a` and `fs_b` (data, subtype 0x40).

## Deploy, configure, watch

```
flowscript device --port /dev/cu.usbmodem101 hello
flowscript device --port /dev/cu.usbmodem101 deploy app.fs --board esp32c6-devkitc-1
flowscript device --port /dev/cu.usbmodem101 params period 250
flowscript device --port /dev/cu.usbmodem101 status
flowscript device --port /dev/cu.usbmodem101 observe on       # then: flowscript view, or `console`
flowscript view app.fs /dev/cu.usbmodem101                     # live in the browser; click a parameter to change it
```

`deploy` checks the script against the board's profile, compiles it, and sends it in
512-byte chunks to the slot that isn't running. The device switches to it only if it loads,
the board binds every extern it needs, and its hash matches. Otherwise it keeps running the
old program and says why. Parameters are kept in NVS and survive both reboots and new
deploys (where the new program still has them). `deep_sleep` keeps the program's snapshot
(state, variables, timers) in RTC memory.

**Strings and json.** A script's strings and json values share 32 KB of memory on these
boards (`CONFIG_FLOWSCRIPT_MEM_BYTES`; 8 KB before 0.16): a URL or a long log line is one string, a parsed
reply one json value, of any size, as long as the values in use fit together.
`flowscript run app.fs scenario --board xiao-esp32c6` runs a script on the desktop with the
same memory, so it faults where the board would (11: out of memory, 12: a value bigger than
all of it). If you change the Kconfig value, change `@limits mem_bytes` in
`flowscript/boards/esp32_devkit.fsh` too. `deploy` warns if the board's firmware has
another value.

No board at hand? `make -C c fsdev-sim` builds the same runtime for the desktop:
`flowscript device --sim DIR ...` drives it the same way. The protocol is in FSD.md (fsdev).

## Bluetooth LE

Scripts can use Bluetooth LE through the `ble_*` externs and events of the board profile
(`flowscript/boards/esp32_devkit.fsh` lists them all). A script can act in three roles, and
in more than one at once:

- **peripheral**: phones connect to it and use its services;
- **beacon**: it only advertises, with a number in its manufacturer data;
- **central**: it scans for, connects to and uses other devices.

The standard Battery Service takes one call:

```
on boot:
  ble_name("My meter")
  ble_battery(87)                  # adds the service; call it again with each new level
  ble_advertise(true, 500)         # connectable, every 500 ms
```

A custom service is a UUID with characteristics. Each characteristic has properties
(`read`, `write`, `notify`) and a format (`bool`, `u8` … `i32`, `str`). A phone's writes
arrive as `ble_written(ch, value, text)`. `ble_set` and its variants change a value, and
subscribed phones are told:

```
ble_service("2e5d0001-5d9f-4eb4-9c61-ad7d50e4cf60")
light = ble_characteristic("2e5d0002-5d9f-4eb4-9c61-ad7d50e4cf60", "read write notify", "bool")
ble_set_bool(light, true)
```

As a central, a script calls `ble_scan` (which raises `ble_found` and then `ble_scan_done`)
and `ble_connect` (which raises `ble_connected` once the peer's characteristics are known).
It then uses `ble_read`, `ble_write` and `ble_subscribe` by UUID; answers and notifications
arrive as `ble_value`.

What a program sets up ends when it boots again: after a reset, a new deploy or
`deep_sleep`. Set it up in `on boot` (and `on wake`). A new GATT table drops the phones that
are connected. NimBLE starts the first time a script uses Bluetooth, so a script that
doesn't use it costs nothing. The example firmware enables NimBLE in `sdkconfig.defaults`;
firmware built without it has no `ble_*` externs, and a deploy that needs them is refused.

Examples, in `examples/ble/`:

- `battery_meter.fs`: the Battery Service, from an ADC pin.
- `light_switch.fs`: the LED as a custom characteristic a phone switches.
- `beacon.fs`: advertising only.
- `battery_monitor.fs`: a central that watches a battery meter.

Try a peripheral with nRF Connect or LightBlue on a phone. On the desktop simulator,
`sim ble-...` lines play the phone (see `c/fsdev_sim.c`).

## Wi-Fi

The board keeps a list of up to 10 Wi-Fi networks (SSID and password) in NVS. The list
survives reboots, new deploys and deep sleep. While Wi-Fi is enabled (the default, which
is also kept) and the list isn't empty, the board connects on its own: at power-up, before
any program runs, and again whenever the connection drops. It scans, picks the strongest
known network in range and connects. When no known network is in range it scans again,
waiting from 2 s up to a minute between tries.

```
wifi_add("Home", "secret123")      # false if the list is full or the SSID/password won't do
wifi_remove("Home")                # leaves it, if connected to it
wifi_count()  wifi_ssid(i)         # the list (SSIDs only: passwords can't be read back)
wifi_enable(false)                 # the radio off, also after reboots
wifi_network()  wifi_ip()  wifi_rssi()
on wifi_connected(ssid, ip):  ...
on wifi_disconnected(ssid, reason):  ...
```

A failed attempt (a wrong password, for example) shows on the console as
`#FN wifi-failed SSID REASON`, using the ESP-IDF reason codes (15 is a wrong password).
`examples/wifi/wifi_setup.fs` manages the list from a phone over Bluetooth LE: add a network,
list them, and remove one.

Passwords are stored in NVS as plain text. Enable NVS encryption (flash encryption) on a
product. They also pass through the script, so a viewer following the program sees them.

## Deploy over Wi-Fi

Once the board is on Wi-Fi, it takes the same requests as on USB on TCP port 4747. Give it
a name and a token once, over USB:

```
flowscript device --port /dev/cu.usbmodem101 name kitchen      # default: flowscript-XXXXXX (from its MAC)
flowscript device --port /dev/cu.usbmodem101 token set         # a random token, kept in ~/.flowscript/tokens.json
```

From then on, the board answers as `kitchen.local` (mDNS):

```
flowscript device --net kitchen.local deploy app.fs --board xiao-esp32c6
flowscript device --net kitchen.local params period 250
flowscript view app.fs tcp://kitchen.local                     # live, and reconnects when the board resets
```

The token is checked before anything else, and a board with no token takes no network
clients at all. The token and the name can only be changed over USB (`token clear` turns
the network off again). Another computer needs `--token T` or `$FLOWSCRIPT_TOKEN`. The
connection itself is not encrypted, so use it on a network you trust.

## HTTP

Once the board is on Wi-Fi, a script can call web servers: https (checked against the
common root certificates of ESP-IDF's bundle) or plain http.

```
extern http_request(str method, str url, json headers, json body) -> int
event http_done(int id, int status, json body)

id = http_request("GET", "https://api.open-meteo.com/v1/forecast?latitude=55.7&longitude=12.6&current=temperature_2m", null, null)
on http_done(id, status, body):
  if status == 200:
    info "it is {float(body[\"current\"][\"temperature_2m\"])} C"
```

- **The request.** Methods `GET`, `POST`, `PUT`, `PATCH`, `DELETE`, `HEAD`. Headers are an
  object of strings (or `null`). The body is `null` (none), a string (sent as text) or any
  other json value (sent as JSON, `Content-Type: application/json` unless a header says
  otherwise).
- **The answer.** `http_request` returns an id, and `http_done` comes once for it. Requests
  run one at a time, in order; at most 4 wait (then `http_request` returns 0 and nothing
  comes). The body is parsed if the server says it is JSON (`application/json`,
  `application/...+json`), otherwise it is the text as a json string, or `null` if empty.
  Redirects are followed.
- **Negative statuses** mean no answer (the body is `null`): -1 a bad request (method, URL,
  headers, an unknown secret), -2 no Wi-Fi, -3 the server could not be reached, -4 TLS
  failed (its certificate), -5 timeout (15 s), -6 the body is larger than 16 KB, -7 the body
  did not fit the program's memory (fault 11) or is not valid JSON (fault 13), -8 the board
  ran out of memory.
- **A new run gets no old answers.** After a deploy, a reset or a wake from deep sleep, the
  requests of the run before are forgotten.

The body limit and the timeout are Kconfig options (`FLOWSCRIPT_HTTP_BODY_MAX`,
`FLOWSCRIPT_HTTP_TIMEOUT_MS`). A 16 KB JSON body takes roughly that much of the program's
32 KB memory, more if it holds many small arrays and objects. `examples/http/weather.fs` shows
the temperature on the LED; on the desktop simulator, `sim http-reply` plays the server.

**Secrets.** Keep API keys on the board, not in the script:

```
flowscript device --port /dev/cu.usbmodem101 secret set WEATHER_KEY     # asks for the value
flowscript device --port /dev/cu.usbmodem101 secret                     # the names only
```

`${WEATHER_KEY}` in the URL or a header value then becomes the key on the board, only for
https URLs. The script, its recordings and the live view see `${WEATHER_KEY}`, never the
key. Secrets are set and cleared over USB only, up to 8 of them, and are stored in NVS
as plain text, like the Wi-Fi passwords. A script can still send a secret to any https
server it names, so deploy only scripts you trust on a board that holds secrets.
