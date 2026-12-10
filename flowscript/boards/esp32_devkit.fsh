# What the FlowScript device runtime offers scripts on Espressif dev kits (esp/ in the
# repository): ESP32-C6-DevKitC-1, ESP32-C3-DevKitM-1, ESP32-S3-DevKitC-1, the Seeed Studio
# XIAO ESP32C6 / C3 / S3, and the desktop simulator (c/fsdev-sim).  Check a script before flashing it:
#   flowscript check app.fs --host esp32_devkit.fsh     (or: flowscript device deploy --board ...)
flow esp32_devkit

# Set the board's RGB LED; each colour 0..255 (0, 0, 0 is off).  @action
extern led(int r, int g, int b)
# Drive a GPIO pin as an output, level 0 or 1.  @action
extern gpio_write(int pin, int level)
# Read a GPIO pin as an input with its pull-up: 0 or 1.  @read
extern gpio_read(int pin) -> int
# Raise the event gpio(pin, level) on every edge of this pin (an input with pull-up).  @action
extern gpio_watch(int pin)
# Millivolts on an ADC1 channel (0 if the board has no such channel).  @read
extern adc_mv(int channel) -> int
# Sleep deeply for ms once the script is idle: the program resumes from a snapshot in RTC
# memory, with its state, variables and timers, and gets wake(1).  @action
extern deep_sleep(int ms)

# The BOOT button was pressed (1) or released (0).
event button(bool pressed)
# An edge on a pin armed with gpio_watch.
event gpio(int pin, int level)
# The program resumed after deep_sleep (cause 1: its timer).
event wake(int cause)

# ---- Bluetooth LE ---------------------------------------------------------------------------
# A script can be a peripheral (phones connect and use its services), a beacon (advertising
# only) and a central (it scans for and uses other devices), also at once.  What a program
# sets up goes when it boots again (a reset, a new deploy) and after deep_sleep: set it up
# in 'on boot' (and 'on wake').  Example: examples/ble/ in the repository.

# The name phones show (up to 29 bytes; default "FlowScript").  @action
extern ble_name(str name)
# Advertise every interval_ms (20..10240): connectable, so phones can connect and use the
# services, or a beacon only.  While a peer is connected advertising pauses; it resumes when
# the peer goes.  @action
extern ble_advertise(bool connectable, int interval_ms)
# @action
extern ble_stop_advertising()
# Put a number in the advertisement as manufacturer data: a company id (0xFFFF for tests) and
# the value as 1..4 little-endian bytes (bytes 0: no data).  @action
extern ble_adv_data(int company, int value, int bytes)

# The standard Battery Service: phones show this level, 0..100 %, and are told when it
# changes.  The first call adds the service.  @action
extern ble_battery(int percent)
# Add a service: a 16-bit UUID ("180f") or a 128-bit one ("6e400001-b5a3-f393-e0a9-e50e24dcca9e").
# The characteristics declared after it belong to it.  @action
extern ble_service(str uuid)
# Add a characteristic to the last service; returns its number (1, 2 ...; -1 if refused, a
# '#FN ble-error' line says why).  props: "read", "write", "notify" in any combination
# ("read write notify"); format: "bool", "u8", "u16", "u32", "i8", "i16", "i32" (little
# endian, as GATT has numbers) or "str" (text, up to 64 bytes).
extern ble_characteristic(str uuid, str props, str format) -> int
# Set a characteristic's value; subscribed peers are told.  A number beyond its format's
# range is clamped.  @action
extern ble_set(int ch, int value)
# @action
extern ble_set_bool(int ch, bool value)
# @action
extern ble_set_text(int ch, str text)
# The value a characteristic holds now (a bool as 1/0, text as its length).  @read
extern ble_get(int ch) -> int
# @read
extern ble_get_text(int ch) -> str

# Scan for ms milliseconds for devices whose name starts with prefix ("": all): each one is
# reported once with ble_found, then ble_scan_done.  @action
extern ble_scan(int ms, str prefix)
# Connect to a device (an address from ble_found): ble_connected once its services are
# known, or ble_disconnected if it fails.  @action
extern ble_connect(str address)
# @action
extern ble_disconnect(int conn)
# Read a characteristic of a connected device (by UUID): the answer comes as ble_value.  @action
extern ble_read(int conn, str uuid)
# Write a number (1..4 little-endian bytes) or text to a connected device's characteristic.  @action
extern ble_write(int conn, str uuid, int value, int bytes)
# @action
extern ble_write_text(int conn, str uuid, str text)
# Ask a connected device to notify (or stop) changes of a characteristic: each comes as ble_value.  @action
extern ble_subscribe(int conn, str uuid, bool notify)

# A peer connected: a phone (to this peripheral) or a device ble_connect reached.
event ble_connected(int conn, str address)
# A connection ended (reason: the Bluetooth HCI code; a failed ble_connect too).
event ble_disconnected(int conn, int reason)
# A peer wrote characteristic ch: value is the number (a bool 1/0; text: its length), text
# the text of a "str" characteristic.
event ble_written(int ch, int value, str text)
# ble_scan found a device.
event ble_found(str address, str name, int rssi)
# ble_scan finished (found: how many devices).
event ble_scan_done(int found)
# A connected device's characteristic: the answer to ble_read, or a notification.  value:
# its first 4 bytes as a little-endian number, text: its bytes as text.
event ble_value(int conn, str uuid, int value, str text)
# ble_read, ble_write or ble_subscribe failed (code: the ATT or host error).
event ble_failed(int conn, str uuid, int code)
