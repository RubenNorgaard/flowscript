# Short-circuit and/or, xor/not with stubbed externs
flow logic

extern a() -> int
extern b() -> int
extern c() -> int
extern mark(int x) -> int

event test

int hits = 0

state main:
  on test:
    if a() != 0 and b() != 0:
      mark(1)
    if a() != 0 or b() != 0:
      mark(2)
    if a() == 0 and b() == 0 or c() != 0:
      mark(3)
    if a() != 0 xor b() != 0:
      mark(4)
    if not (a() != 0 xor c() != 0):
      mark(5)
    int v = int(a() != 0 and b() != 0 or c() != 0)
    mark(v)
    v = int((a() != 0 or b() != 0) and c() != 0)
    mark(v)
    v = int(a() != 0 xor b() != 0 xor c() != 0)
    mark(v)
    v = int(a() == 0)
    mark(v)
    while a() != 0 and hits < 3:
      hits = hits + 1
    mark(hits)
    if a() > 1 and b() <= 5 or c() == -1:
      mark(6)
