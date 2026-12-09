# The host profile of the GPS tracker firmware (examples/gps_tracker.fs): what it offers
# scripts.  `flowscript check gps_tracker.fs --host hosts/tracker.fsh` checks a script
# against it before it is sent to a device.
flow tracker_firmware

# 1 while the GPS has a position fix, else 0.  @read
extern gps_has_fix() -> bool
# Speed over ground in km/h (0 without a fix).  @read
extern gps_speed() -> int
# Battery voltage in millivolts.  @read
extern battery_mv() -> int
# Send the current position to the server, with a reason code.  @action
extern send_position(int reason)
# Set the LED blink pattern (0 = off).  @action
extern set_led(int pattern)

# The ignition line changed (active: 1 on, 0 off).
event ignition(bool active)
# The accelerometer saw movement (level: strength).
event motion(int level)
# The user button was pressed.
event button
