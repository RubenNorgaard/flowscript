flow battery_monitor

# The other side of battery_meter.fs: a central that looks for a "FlowScript battery",
# connects to it, reads its battery level and subscribes to it.  The LED is red while the
# level is below low; when the meter goes away, it looks again.
#   flowscript device --port /dev/cu.usbmodem2 deploy examples/ble/battery_monitor.fs --board xiao-esp32c6

# the standard Battery Level characteristic
const BATTERY_LEVEL = "2a19"
const SCAN_TIME = 5s

param str meter = "FlowScript battery"
param int low = 20 in 0..100

extern led(int r, int g, int b)
extern ble_scan(int ms, str prefix)
extern ble_connect(str address)
extern ble_read(int conn, str uuid)
extern ble_subscribe(int conn, str uuid, bool notify)

event ble_found(str address, str name, int rssi)
event ble_scan_done(int found)
event ble_connected(int conn, str address)
event ble_disconnected(int conn, int reason)
event ble_value(int conn, str uuid, int value, str text)

# the meter's address, "" until a scan finds it
str target = ""

initial state scanning:
  on enter:
    target = ""
    ble_scan(SCAN_TIME, meter)

  on ble_found(address, name, rssi):
    if target == "":
      target = address
      info "found {name} at {address} ({rssi} dBm)"

  on ble_scan_done(found):
    if target == "":
      ble_scan(SCAN_TIME, meter)
    else:
      goto_state connecting

state connecting:
  on enter:
    ble_connect(target)

  on ble_connected(conn, address):
    ble_read(conn, BATTERY_LEVEL)
    ble_subscribe(conn, BATTERY_LEVEL, true)
    goto_state watching

  on ble_disconnected(conn, reason):
    warning "could not connect to {target} (reason {reason})"
    goto_state scanning

state watching:
  on ble_value(conn, uuid, value, text):
    info "battery {value} %"
    if value < low:
      led(40, 0, 0)
    else:
      led(0, 0, 0)

  on ble_disconnected(conn, reason):
    led(0, 0, 0)
    goto_state scanning
