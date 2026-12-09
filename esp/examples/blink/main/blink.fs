flow blink

# Blink the LED: the timer moves between two states, off and on.  The BOOT button toggles
# between red and green (on a board with an RGB LED).
# Deploy another script with
#   flowscript device --port /dev/ttyACM0 deploy app.fs --board esp32c6-devkitc-1
param int period = 500 in 50..5000

extern led(int r, int g, int b)

event button(bool pressed)

timer t

bool green = false

func show(bool green):
  if green:
    led(0, 40, 0)
  else:
    led(40, 0, 0)

# the same period in both states: the timer keeps its rhythm across the transitions
initial state led_off:
  on enter:
    led(0, 0, 0)
    start t every period

  on t:
    goto_state led_on

  on params:
    start t every period

  on button(pressed):
    if pressed:
      green = not green
      info "green {green}"

state led_on:
  on enter:
    show(green)
    start t every period

  on t:
    goto_state led_off

  on params:
    start t every period

  on button(pressed):
    if pressed:
      green = not green
      show(green)
      info "green {green}"
