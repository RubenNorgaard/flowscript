# json and memory (SPEC 7.1, 7.2): containers grow by doubling, garbage is collected and
# compacted while nested values and strings stay in use, faults 11/12/14 come exactly
flow jsonmem version 1

extern say(str s)

event grow(int n)
event churn(int n)
event nest(int n)
event text
event drop
event huge

json list = []
json tree
str note = "kept"

state main:
  on grow(n):
    int i = 0
    while i < n:
      append(list, {"n": i, "name": "item " + str(i)})
      i = i + 1
    info "len={len(list)}"

  on churn(n):
    int i = 0
    while i < n:
      json g = json_parse("{\"a\": [1, 2, 3], \"b\": \"garbage " + str(i) + "\"}")
      g["a"][0] = i
      tree = g
      i = i + 1
    info "tree={tree} len={len(list)}"

  on nest(n):
    json t = {}
    json at = t
    int i = 0
    tree = {}
    while i < n:
      tree["k"] = tree
      i = i + 1
    say(json_text(tree))

  on text:
    say(json_text(list))
    json back = json_parse(json_text(list))
    info "same={back == list} keys={keys(list[0])}"

  on drop:
    list = []
    tree = null
    info "dropped {note}"

  on huge:
    json a = json_parse("[" + "1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1" + "]")
    info "parsed {len(a)}"
