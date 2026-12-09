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

No board at hand? `make -C c fsdev-sim` builds the same runtime for the desktop:
`flowscript device --sim DIR ...` drives it the same way. The protocol is in FSD.md (fsdev).
