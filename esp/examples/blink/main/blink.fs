flow blink

# The LED as three states: the timer moves on from off to blue to green and back to off.
# Holding the BOOT button down blinks faster.  (A board with a plain LED shows both colours
# as on.)  Deploy another script with
#   flowscript device --port /dev/ttyACM0 deploy app.fs --board esp32c6-devkitc-1
param int period = 500 in 50..5000
# while the button is held
param int fast_period = 100 in 20..5000

extern led(int r, int g, int b)

event button(bool pressed)

timer t

bool held = false

func blink_ms(bool held) -> int:
  if held:
    return fast_period
  return period

# every state starts the timer with the same period: it keeps its rhythm across the
# transitions; a press or a release restarts it with the other period
initial state led_off:
  on enter:
    led(0, 0, 0)
    start t every blink_ms(held)

  on t:
    goto_state led_blue

  on button(pressed):
    held = pressed
    start t every blink_ms(held)

  on params:
    start t every blink_ms(held)

state led_blue:
  on enter:
    led(0, 0, 40)
    start t every blink_ms(held)

  on t:
    goto_state led_green

  on button(pressed):
    held = pressed
    start t every blink_ms(held)

  on params:
    start t every blink_ms(held)

state led_green:
  on enter:
    led(0, 40, 0)
    start t every blink_ms(held)

  on t:
    goto_state led_off

  on button(pressed):
    held = pressed
    start t every blink_ms(held)

  on params:
    start t every blink_ms(held)
