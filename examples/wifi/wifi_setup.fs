flow wifi_setup

# Wi-Fi set-up over Bluetooth LE: a phone connects to "FlowScript Wi-Fi" and manages the
# board's list of Wi-Fi networks (up to 10, kept in flash).  The board connects on its own
# to the strongest known network in range, also after a reboot; the LED is on while it is
# connected.
#   flowscript device --port /dev/cu.usbmodem1 deploy examples/wifi/wifi_setup.fs --board xiao-esp32c6
#
# The service 90930001-... has these characteristics (all text is UTF-8):
#   ...0002 ssid      write: the network to add
#   ...0003 password  write: adds the network named by ssid with this password ("" if open)
#   ...0004 remove    write: an SSID to forget
#   ...0005 index     write: a number, 0 .. count - 1: entry becomes that network's SSID
#   ...0006 entry     read:  the SSID index chose
#   ...0007 count     read, notify: how many networks are known
#   ...0008 status    read, notify: "connected SSID IP" or "not connected"
#   ...0009 result    read, notify: what the last write did ("added Home", "list full" ...)
# In nRF Connect: write "Home" (as text) to ssid, then the password to password; read result.
#
# Anyone nearby can connect and change the list while this runs, and the password crosses
# the air unencrypted.  Run it while setting the board up; then deploy the real program
# (the list stays).

const SERVICE = "90930001-0a8d-4faf-855e-3181857f5c7b"
const SSID = "90930002-0a8d-4faf-855e-3181857f5c7b"
const PASSWORD = "90930003-0a8d-4faf-855e-3181857f5c7b"
const REMOVE = "90930004-0a8d-4faf-855e-3181857f5c7b"
const INDEX = "90930005-0a8d-4faf-855e-3181857f5c7b"
const ENTRY = "90930006-0a8d-4faf-855e-3181857f5c7b"
const COUNT = "90930007-0a8d-4faf-855e-3181857f5c7b"
const STATUS = "90930008-0a8d-4faf-855e-3181857f5c7b"
const RESULT = "90930009-0a8d-4faf-855e-3181857f5c7b"

extern led(int r, int g, int b)
extern ble_name(str name)
extern ble_service(str uuid)
extern ble_characteristic(str uuid, str props, str format) -> int
extern ble_set(int ch, int value)
extern ble_set_text(int ch, str text)
extern ble_advertise(bool connectable, int interval_ms)
extern wifi_add(str ssid, str password) -> bool
extern wifi_remove(str ssid) -> bool
extern wifi_count() -> int
extern wifi_ssid(int i) -> str
extern wifi_network() -> str
extern wifi_ip() -> str

event ble_written(int ch, int value, str text)
event wifi_connected(str ssid, str ip)
event wifi_disconnected(str ssid, int reason)

# the characteristics' numbers
int c_ssid = 0
int c_password = 0
int c_remove = 0
int c_index = 0
int c_entry = 0
int c_count = 0
int c_status = 0
int c_result = 0
# the SSID written to ssid, waiting for its password
str chosen = ""

initial state serving:
  on boot:
    ble_name("FlowScript Wi-Fi")
    ble_service(SERVICE)
    c_ssid = ble_characteristic(SSID, "write", "str")
    c_password = ble_characteristic(PASSWORD, "write", "str")
    c_remove = ble_characteristic(REMOVE, "write", "str")
    c_index = ble_characteristic(INDEX, "write", "u8")
    c_entry = ble_characteristic(ENTRY, "read", "str")
    c_count = ble_characteristic(COUNT, "read notify", "u8")
    c_status = ble_characteristic(STATUS, "read notify", "str")
    c_result = ble_characteristic(RESULT, "read notify", "str")
    ble_set(c_count, wifi_count())
    ble_set_text(c_entry, wifi_ssid(0))
    if wifi_network() == "":
      led(0, 0, 0)
      ble_set_text(c_status, "not connected")
    else:
      led(0, 40, 0)
      ble_set_text(c_status, "connected " + wifi_network() + " " + wifi_ip())
    ble_advertise(true, 200)

  on ble_written(ch, value, text):
    if ch == c_ssid:
      chosen = text
      ble_set_text(c_result, "ssid " + text + ": now write its password")
    elif ch == c_password:
      if chosen == "":
        ble_set_text(c_result, "write the ssid first")
      elif wifi_add(chosen, text):
        ble_set_text(c_result, "added " + chosen)
        info "added {chosen} ({wifi_count()} networks)"
        chosen = ""
      elif wifi_count() == 10:
        ble_set_text(c_result, "list full: remove one first")
      else:
        ble_set_text(c_result, "refused: a password is 8..63 characters")
    elif ch == c_remove:
      if wifi_remove(text):
        ble_set_text(c_result, "removed " + text)
        info "removed {text}"
      else:
        ble_set_text(c_result, "no network " + text)
    elif ch == c_index:
      ble_set_text(c_entry, wifi_ssid(value))
    ble_set(c_count, wifi_count())

  on wifi_connected(ssid, ip):
    led(0, 40, 0)
    ble_set_text(c_status, "connected " + ssid + " " + ip)
    info "connected to {ssid} as {ip}"

  on wifi_disconnected(ssid, reason):
    led(0, 0, 0)
    ble_set_text(c_status, "not connected")
    info "left {ssid} (reason {reason})"
