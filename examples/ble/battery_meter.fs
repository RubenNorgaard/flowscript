flow battery_meter

# A battery meter a phone connects to.  It offers the standard Battery Service, which phones
# and apps such as nRF Connect or LightBlue show as a battery level, and updates it on every
# measurement (a phone that subscribed is told).  The battery is measured on an ADC pin
# through a voltage divider; the LED is on while a phone is connected.
#   flowscript device --port /dev/cu.usbmodem1 deploy examples/ble/battery_meter.fs --board xiao-esp32c6
#
# the ADC1 channel the divider is on (XIAO ESP32C6: A0, GPIO0, is channel 0)
param int adc_channel = 0 in 0..6
# battery millivolts = millivolts on the pin * divider (two equal resistors: 2)
param int divider = 2 in 1..10
param int empty_mv = 3300 in 1000..5000
param int full_mv = 4200 in 1000..5000
param int interval = 10s in 1s..1h

require empty_mv < full_mv: "empty_mv must be below full_mv"

extern adc_mv(int channel) -> int
extern led(int r, int g, int b)
extern ble_name(str name)
extern ble_battery(int percent)
extern ble_advertise(bool connectable, int interval_ms)

event ble_connected(int conn, str address)
event ble_disconnected(int conn, int reason)

timer measure

# phones connected now
int phones = 0

# the battery's charge, 0..100 %, from its voltage (linear between empty_mv and full_mv)
func percent(int mv) -> int:
  return max(0, min(100, (mv - empty_mv) * 100 / (full_mv - empty_mv)))

# measure, and give the Battery Service the new level
func report():
  int mv = adc_mv(adc_channel) * divider
  int level = percent(mv)
  ble_battery(level)
  debug "battery {mv} mV: {level} %"

# no phone connected: advertising, the LED off
initial state waiting:
  on boot:
    ble_name("FlowScript battery")
    report()
    ble_advertise(true, 500)

  on enter:
    led(0, 0, 0)
    start measure every interval

  on measure:
    report()

  on ble_connected(conn, address):
    phones = phones + 1
    info "{address} connected"
    goto_state connected

  on params:
    start measure every interval

# a phone is connected: the LED on
state connected:
  on enter:
    led(0, 40, 0)
    start measure every interval

  on measure:
    report()

  on ble_connected(conn, address):
    phones = phones + 1
    info "{address} connected too"

  on ble_disconnected(conn, reason):
    phones = max(0, phones - 1)
    if phones == 0:
      goto_state waiting

  on params:
    start measure every interval
