flow weather

# The outside temperature from open-meteo.com (no key needed), every 15 minutes while the
# board is on Wi-Fi; the LED shows it: blue below 5 C, green up to 20 C, red above.
#   flowscript device --port /dev/cu.usbmodem1 deploy examples/http/weather.fs --board xiao-esp32c6
# The board needs a known Wi-Fi network first (examples/wifi/wifi_setup.fs).
# Try it on the desktop: flowscript run examples/http/weather.fs examples/http/weather.scenario
param float latitude = 55.68 in -90.0..90.0
param float longitude = 12.57 in -180.0..180.0

const COLD = 5.0
const WARM = 20.0
const HTTP_OK = 200

extern led(int r, int g, int b)
extern http_request(str method, str url, json headers, json body) -> int

event wifi_connected(str ssid, str ip)
event http_done(int id, int status, json body)

timer every_15_min

# the request waiting for its answer (0: none)
int asked = 0
float celsius = 0.0

func show(float c):
  if c < COLD:
    led(0, 0, 40)
  elif c < WARM:
    led(0, 40, 0)
  else:
    led(40, 0, 0)

func ask() -> int:
  str url = "https://api.open-meteo.com/v1/forecast?latitude=" + str(latitude) + "&longitude=" + str(longitude) + "&current=temperature_2m"
  return http_request("GET", url, null, null)

initial state waiting:
  on wifi_connected(ssid, ip):
    asked = ask()
    start every_15_min every 15min

  on every_15_min:
    asked = ask()

  on http_done(id, status, body):
    if id != asked:
      return
    asked = 0
    if status != HTTP_OK:
      warning "weather: status {status}"
      return
    json t = body["current"]["temperature_2m"]
    if kind(t) != "number":
      warning "weather: no temperature in {body}"
      return
    celsius = float(t)
    info "weather: {celsius} C"
    show(celsius)
