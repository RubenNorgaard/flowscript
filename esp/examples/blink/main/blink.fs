flow blink

# Blink the LED; the BOOT button toggles between red and green (on a board with an RGB LED).
# Deploy another script with
#   flowscript device --port /dev/ttyACM0 deploy app.fs --board esp32c6-devkitc-1
param int period = 500 in 50..5000

extern led(int r, int g, int b)

event button(bool pressed)

timer t

bool lit = false
bool green = false

initial state blinking:
  on boot:
    start t every period

  on params:
    start t every period

  on t:
    lit = not lit
    if not lit:
      led(0, 0, 0)
    elif green:
      led(0, 40, 0)
    else:
      led(40, 0, 0)

  on button(pressed):
    if pressed:
      green = not green
      info "green {green}"
