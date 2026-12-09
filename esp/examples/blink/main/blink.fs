flow blink

# The LED as three states: the timer moves on from off to blue to green and back to off,
# and the BOOT button moves on at once.  (A board with a plain LED shows both colours as on.)
# Deploy another script with
#   flowscript device --port /dev/ttyACM0 deploy app.fs --board esp32c6-devkitc-1
param int period = 500 in 50..5000

extern led(int r, int g, int b)

event button(bool pressed)

timer t

# the same period in every state: the timer keeps its rhythm across the transitions
initial state led_off:
  on enter:
    led(0, 0, 0)
    start t every period

  on t:
    goto_state led_blue

  on button(pressed):
    if pressed:
      goto_state led_blue

  on params:
    start t every period

state led_blue:
  on enter:
    led(0, 0, 40)
    start t every period

  on t:
    goto_state led_green

  on button(pressed):
    if pressed:
      goto_state led_green

  on params:
    start t every period

state led_green:
  on enter:
    led(0, 40, 0)
    start t every period

  on t:
    goto_state led_off

  on button(pressed):
    if pressed:
      goto_state led_off

  on params:
    start t every period
