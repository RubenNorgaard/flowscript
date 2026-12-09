flow bools

# bool values (image format 6): globals, parameters, events, externs, snapshots,
# conversions, and the faults of a host that answers with the wrong type
param bool armed = false
param int limit = 3 in 0..10
require armed or limit < 5: "a limit of 5 or more needs armed"

extern door_open() -> bool
extern alarm(bool ringing, int loudness)
extern level() -> int

event door(bool open)
event check

bool open = false
bool was = true
int count = 0
str shown = ""

func over(int n) -> bool:
  return n >= limit

func both(bool a, bool b) -> bool:
  return a and b

initial state idle:
  on boot:
    shown = str(open) + "/" + str(was) + "/" + str(armed)
    info "boot {open} {was} {shown} {int(was)}"

  on door(o):
    was = open
    open = o
    count = count + int(o)
    if open != was:
      info "door changed to {open}"
    if open xor was:
      count = count + 10
    if both(armed, open) and over(count):
      alarm(true, count)
      goto_state ringing

  on check:
    bool d = door_open()
    info "door_open {d} level {level()}"
    if d == open:
      info "agrees"
    alarm(d or not armed, level())

  on params:
    info "armed {armed} limit {limit}"

state ringing:
  on enter:
    info "ringing"
  on door(o):
    if not o:
      alarm(false, 0)
      goto_state idle
