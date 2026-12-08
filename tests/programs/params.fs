flow params version 1

# the lowest level (int, with a range)
param int low = 10 in 0..100
param int high = 50 in 0..100   # the highest level
param float gain = 1.5 in -10.0..10.0
param str name = "unit"
param time since = time(2026, 1, 1)
param int divisor = 1

require low <= high: "need low <= high"
require len(name) > 0 and substr(name + "!", 0, 1) != "#": "name must not be empty or start with #"
require 100 / divisor >= 0: "divisor must give a positive share"

extern report(str who, int level) -> int
event level(int v)
timer every_s

int seen = 0
str last = ""

func clamp(int v) -> int:
  return min(max(v, low), high)

func label(str prefix) -> str:
  return prefix + ":" + name

initial state idle:
  on enter:
    start every_s every 1s
  on level(v):
    seen = clamp(v)
    last = label("lvl")
    report(name, seen)
    if seen >= high:
      goto_state alarm
  on params:
    info "params now {low}..{high} gain {gain} name {name} since {since}"
  on every_s:
    seen = seen + int(gain)

state alarm:
  on enter:
    warning "alarm at {seen} (high {high})"
  on level(v):
    if v < high:
      goto_state idle
  on params:
    if seen < high:
      goto_state idle
