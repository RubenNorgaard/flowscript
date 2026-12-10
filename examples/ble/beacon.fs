flow beacon

# A beacon: nothing connects, it only advertises.  Every few seconds it puts the millivolts on
# an ADC pin in its advertisement, as manufacturer data (company 0xFFFF, for tests: use your
# company's id from the Bluetooth SIG for a product).  A scanner (nRF Connect, or a central
# like battery_monitor.fs) sees "FlowScript beacon" and the value, two bytes little endian.
#   flowscript device --port /dev/cu.usbmodem1 deploy examples/ble/beacon.fs --board xiao-esp32c6

const TEST_COMPANY = 0xFFFF

param int adc_channel = 0 in 0..6
param int interval = 5s in 1s..1h

extern adc_mv(int channel) -> int
extern ble_name(str name)
extern ble_adv_data(int company, int value, int bytes)
extern ble_advertise(bool connectable, int interval_ms)

timer sample

initial state beaconing:
  on boot:
    ble_name("FlowScript beacon")
    ble_adv_data(TEST_COMPANY, adc_mv(adc_channel), 2)
    ble_advertise(false, 1000)

  on enter:
    start sample every interval

  on sample:
    ble_adv_data(TEST_COMPANY, adc_mv(adc_channel), 2)

  on params:
    start sample every interval
