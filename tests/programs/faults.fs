# Faults: abort the handler, report pc, continue with the next event
flow faults

extern ping(int x) -> int
extern wide(int p0, int p1, int p2, int p3, int p4, int p5, int p6, int p7, int p8, int p9, int p10, int p11, int p12, int p13, int p14, int p15) -> int

event recurse(int n)
event depth(int n)
event spin
event almost
event deep
event many
event after
event widecall

int counter = 0
int v = 1

func rec(int n) -> int:
  return rec(n + 1)

func down(int n) -> int:
  if n > 0:
    return down(n - 1) + 1
  return 0

func lots() -> int:
  bool l00 = false
  bool l01 = false
  bool l02 = false
  bool l03 = false
  bool l04 = false
  bool l05 = false
  bool l06 = false
  bool l07 = false
  bool l08 = false
  bool l09 = false
  bool l10 = false
  bool l11 = false
  bool l12 = false
  bool l13 = false
  bool l14 = false
  bool l15 = false
  bool l16 = false
  bool l17 = false
  bool l18 = false
  bool l19 = false
  bool m00 = false
  bool m01 = false
  bool m02 = false
  bool m03 = false
  bool m04 = false
  bool m05 = false
  bool m06 = false
  bool m07 = false
  bool m08 = false
  bool m09 = false
  return 7

func lots_rec(int n) -> int:
  int a = n
  int b = n
  int c = n
  if n > 0:
    return lots_rec(n - 1)
  return lots()

state main:
  on recurse(n):
    counter = 100
    ping(rec(n))
    counter = 101

  on depth(n):
    ping(down(n))

  on spin:
    counter = 0
    while 1 != 0:
      counter = counter + 1

  # a loop that just fits into the budget of 10000 instructions
  on almost:
    int i = 0
    while i < 1110:
      i = i + 1
    ping(i)

  on deep:
    counter = v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + (v + 1)))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))))

  on many:
    ping(lots())
    ping(lots_rec(2))
    ping(lots_rec(3))
    ping(lots_rec(4))
    ping(lots_rec(5))
    ping(lots_rec(6))
    ping(lots_rec(1))

  on widecall:
    counter = 5
    # 15 args pending per level -> > 64 stack slots
    wide(v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, wide(v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, wide(v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, wide(v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, wide(v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, v)))))

  on after:
    ping(counter)
