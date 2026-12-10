# string memory (SPEC 7.1): strings of any length and number while they fit; garbage is
# collected and the strings in use are compacted, keeping their values
flow strmem version 1

extern say(str s)
extern sayi(int n)
extern name() -> str

event grow(int n)
event churn(int n)
event double
event toolong
event slices(int n)
event queued(str a, str b)
event host

str big = ""
str k1 = ""
str k2 = ""
str k3 = ""

state main:
  on boot:
    k1 = "first-" + str(1)
    k2 = "second-" + str(2)
    k3 = "third-" + str(3)

  # one long string, built up 10 bytes at a time: the old copies are garbage
  on grow(n):
    while n > 0:
      big = big + "0123456789"
      n = n - 1
    sayi(len(big))
    say(substr(big, len(big) - 12, 12))

  # many short-lived strings: never a fault; the globals survive every compaction
  on churn(n):
    str t = ""
    while n > 0:
      t = str(n) + "-" + str(n * 7)
      n = n - 1
    say(t)
    say(k1 + k2 + k3)

  # doubling: the operands and the result are all in use, until they no longer fit (11)
  on double:
    str a = "ab"
    while true:
      a = a + a
      sayi(len(a))

  # a host text bigger than all of string memory: 12
  on toolong:
    say(name())
    say("not reached")

  # substr of a string that the collector moves meanwhile
  on slices(n):
    str s = k3 + big
    str piece = ""
    while n > 0:
      piece = substr(s, n, 8)
      n = n - 1
    say(piece)
    say(substr(s, 0, 7))

  # event arguments wait in the queue while other handlers collect
  on queued(a, b):
    say(a + "|" + b)
    say(k1)

  # a long text from the host
  on host:
    str t = name()
    sayi(len(t))
    say(substr(t, 290, 20))
