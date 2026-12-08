# Program used by c/test_api.c for parameters (SPEC 4.5)
flow papi version 1

# the lowest level
param int lo = 1 in 0..10
param float gain = 0.5
param str tag = "t"
param time at = time(2026, 1, 1)
param int d = 1

require lo < 10: "lo must stay below 10"
require 100 / d > 0: "d must give a positive share"

extern poke()
event go
int changes = 0

state main:
  on go:
    poke()
  on params:
    changes = changes + 1
