flow blink
# Blink the RGB LED; the BOOT button toggles between red and green.  Deploy another script with
#   flowscript device --port /dev/ttyACM0 deploy app.fs --board esp32c6-devkitc-1
param int period = 500 in 50..5000
extern led(int r, int g, int b)
event button(int pressed)
timer t
int lit = 0
int green = 0

initial state blinking:
    on boot:
        start t every period
    on params:
        start t every period
    on t:
        lit = 1 - lit
        if green:
            led(0, lit * 40, 0)
        else:
            led(lit * 40, 0, 0)
    on button(pressed):
        if pressed:
            green = 1 - green
            info "colour {green}"
