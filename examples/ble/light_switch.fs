flow light_switch

# A light switch for phones: a custom service with one characteristic, "on" (a bool), that
# a phone reads, writes (true turns the LED on, false off) and subscribes to.  The BOOT button
# switches the light too, and a subscribed phone sees it change.
#   flowscript device --port /dev/cu.usbmodem1 deploy examples/ble/light_switch.fs --board xiao-esp32c6
# In nRF Connect: connect to "FlowScript light", open the service 2e5d0001-..., and write
# 01 (on) or 00 (off) to the characteristic 2e5d0002-...

const LIGHT_SERVICE = "2e5d0001-5d9f-4eb4-9c61-ad7d50e4cf60"
const LIGHT_ON = "2e5d0002-5d9f-4eb4-9c61-ad7d50e4cf60"

extern led(int r, int g, int b)
extern ble_name(str name)
extern ble_service(str uuid)
extern ble_characteristic(str uuid, str props, str format) -> int
extern ble_set_bool(int ch, bool value)
extern ble_advertise(bool connectable, int interval_ms)

event ble_written(int ch, int value, str text)
event button(bool pressed)

# the number of the "on" characteristic
int light = 0

initial state off:
  on boot:
    ble_name("FlowScript light")
    ble_service(LIGHT_SERVICE)
    light = ble_characteristic(LIGHT_ON, "read write notify", "bool")
    ble_advertise(true, 200)

  on enter:
    led(0, 0, 0)
    ble_set_bool(light, false)

  on ble_written(ch, value, text):
    if ch == light and value != 0:
      goto_state lit

  on button(pressed):
    if pressed:
      goto_state lit

state lit:
  on enter:
    led(0, 0, 40)
    ble_set_bool(light, true)

  on ble_written(ch, value, text):
    if ch == light and value == 0:
      goto_state off

  on button(pressed):
    if pressed:
      goto_state off
