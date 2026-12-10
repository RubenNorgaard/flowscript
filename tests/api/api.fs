# Program used by c/test_api.c (not part of the trace conformance run)
flow api version 2

extern record(int a, int b) -> int
extern flood() -> int
extern echo(str s) -> str
extern wrong() -> float
extern same(str s) -> str

event noop
event rec(int a, int b)
event doflood
event text(str s, float x)
event mistype
event churn(str s, int n)

timer t

int g = 5
str last = "none"
float lastx = 0
str kept = ""

state main:
  on boot:
    start t 10

  on rec(a, b):
    record(a, b)

  on doflood:
    flood()

  on text(s, x):
    last = echo(s + "!")
    lastx = x

  on mistype:
    lastx = wrong()

  # an extern whose result points into string memory: with the right n the collector
  # first runs just when that result is copied, moving the text it points to (a little:
  # one small string before it was garbage) and sliding other strings over where it was
  on churn(s, n):
    str junk = str(n)
    junk = ""
    kept = s + "-tail"
    str after1 = "<" + kept + ">"
    str after2 = "((" + kept + "))"
    while n > 0:
      junk = str(n) + "garbage"
      n = n - 1
    last = same(kept)
