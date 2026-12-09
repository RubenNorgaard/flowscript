# What the FlowScript device runtime offers scripts on Espressif dev kits (esp/ in the
# repository): ESP32-C6-DevKitC-1, ESP32-C3-DevKitM-1, ESP32-S3-DevKitC-1, and the desktop
# simulator (c/fsdev-sim).  Check a script before flashing it:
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
