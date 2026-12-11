# What the FlowScript device runtime offers scripts on Espressif dev kits (esp/ in the
# repository): ESP32-C6-DevKitC-1, ESP32-C3-DevKitM-1, ESP32-S3-DevKitC-1, the Seeed Studio
# XIAO ESP32C6 / C3 / S3, and the desktop simulator (c/fsdev-sim).  Check a script before flashing it:
#   flowscript check app.fs --host esp32_devkit.fsh     (or: flowscript device deploy --board ...)
# Run it on the desktop with the board's limits: flowscript run app.fs scenario --board xiao-esp32c6
# Strings and json values made at run time share 32 KB (FS_MEM_BYTES, CONFIG_FLOWSCRIPT_MEM_BYTES).
# @limits mem_bytes=32768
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

# ---- Wi-Fi ----------------------------------------------------------------------------------
# The board keeps a list of up to 10 networks (SSID and password) in flash: it survives
# reboots, new deploys and deep sleep.  While Wi-Fi is enabled (the default, also kept) and
# the list isn't empty, the board connects on its own to the strongest known network in
# range, and again whenever the connection drops, whatever program runs.  Passwords can be
# added but not read back.  Example: examples/wifi/ in the repository.

# Add a network, or give a known one a new password: an SSID of 1..32 bytes, and a password
# of 8..63 characters ("" for an open network).  false if the list is full (10) or the
# SSID or password won't do.
extern wifi_add(str ssid, str password) -> bool
# Forget a network; false if it isn't known.  If the board is connected to it, it leaves.
extern wifi_remove(str ssid) -> bool
# Forget all networks.  @action
extern wifi_clear()
# How many networks are known.  @read
extern wifi_count() -> int
# The SSID of known network i (0 .. wifi_count() - 1); "" beyond.  @read
extern wifi_ssid(int i) -> str
# Connect on its own (true), or leave Wi-Fi off (false).  Kept across reboots.  @action
extern wifi_enable(bool enabled)
# @read
extern wifi_enabled() -> bool
# The network the board is connected to ("" if none), its IP address, and its signal (dBm).  @read
extern wifi_network() -> str
# @read
extern wifi_ip() -> str
# @read
extern wifi_rssi() -> int

# Connected to a known network, with this IP address.
event wifi_connected(str ssid, str ip)
# The connection ended (reason: the Wi-Fi reason code).  The board looks for a known network again.
event wifi_disconnected(str ssid, int reason)

# ---- HTTP -----------------------------------------------------------------------------------
# Requests to web servers over Wi-Fi: https (checked against the common root certificates)
# or plain http.  Example: examples/http/ in the repository.
#
# Secrets: "${NAME}" in the URL or a header value is replaced on the board by its secret NAME,
# so API keys never appear in the script, its recordings or the live view.  Set them on the
# console: flowscript device --port P secret set NAME.  Only for https URLs.

# Send a request: method "GET", "POST", "PUT", "PATCH", "DELETE" or "HEAD"; headers an object of
# strings, or null; body null (none), a string (sent as text) or any other json value (sent
# as JSON).  Returns its id (1, 2 ...): http_done comes once for it.  0 if 4 requests are
# already waiting (no http_done then).  Requests run one at a time, in order.
extern http_request(str method, str url, json headers, json body) -> int
# The answer to request id: the HTTP status (200 ...) and the body, parsed if the server says
# it is JSON, else its text as a string (null if empty; at most 16 KB).  A negative status
# means no answer, with body null: -1 a bad request (method, URL, headers, an unknown
# secret), -2 no Wi-Fi, -3 the server could not be reached, -4 TLS failed (its certificate),
# -5 timeout, -6 the response is too large, -7 the body did not fit the program's memory or
# is not valid JSON, -8 the board is out of memory.
event http_done(int id, int status, json body)
