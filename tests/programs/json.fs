# json values (SPEC 7.2): literals, reading with null for what is missing, path
# assignment, append/remove, copies, for loops, deep equality, text and parsing
flow jsontest version 1

extern say(str s)

event build
event paths
event copies
event loops
event equality
event texts
event parse(str s)
event convert
event faults(int which)

json doc = {"name": "garden", "zones": [{"id": 1, "on": true}, {"id": 2, "on": false}], "meta": {}}
json last
int counter = 0

func total(json list) -> int:
  int sum = 0
  for x in list:
    sum = sum + int(x)
  return sum

func make(int n) -> json:
  json out = []
  int i = 0
  while i < n:
    append(out, {"i": i, "sq": i * i})
    i = i + 1
  return out

func edit(json j) -> json:
  j["edited"] = true
  return j

state main:
  on build:
    json r = {"device": "d1", "temp": 21.5, "tags": ["a", 3, null, false], "empty": {}, "none": []}
    info "r={r}"
    say(json_text(r))
    last = make(4)
    info "made={last}"
    info "total={total([1, 2, 3, 4])}"

  on paths:
    doc["zones"][0]["on"] = false
    doc["meta"]["owner"]["name"] = "ann"
    doc["meta"]["count"] = 1
    doc["meta"]["count"] = 2
    append(doc["zones"], {"id": 3})
    append(doc["log"], "first")
    append(doc["log"], "second")
    remove(doc["log"], 0)
    remove(doc["meta"], "nothing")
    remove(doc, "nope")
    remove(doc["zones"], 7)
    info "doc={doc}"
    json z = doc["zones"][1]["id"]
    json miss = doc["zones"][9]["id"]["x"]
    json num = doc["name"][0]
    info "z={z} miss={miss} num={num} len={len(doc)} {len(doc[\"zones\"])} {len(doc[\"name\"])} {len(z)}"

  on copies:
    json a = {"list": [1, 2], "inner": {"k": "v"}}
    json b = a
    b["list"][0] = 100
    b["inner"]["k"] = "w"
    json c = a["inner"]
    c["new"] = 1
    json e = edit(a)
    info "a={a} b={b} c={c} e={e}"
    json s = "plain"
    json n = 5
    json f = 2.5
    json t = true
    info "s={s} n={n} f={f} t={t} null={last == null}"

  on loops:
    for z in doc["zones"]:
      info "zone {z}"
    for k in doc:
      info "key {k}"
    for x in json(5):
      info "never {x}"
    json list = [1, 2, 3]
    for x in list:
      append(list, 9)
      counter = counter + 1
    info "list={list} counter={counter}"
    for k in keys({"b": 1, "a": 2}):
      info "k={k}"

  on equality:
    json a = {"x": 1, "y": [1, 2.0, "s", null, true]}
    json b = {"y": [1.0, 2, "s", null, true], "x": 1.0}
    bool same = a == b
    bool diff = a != b
    json c = [1, 2]
    bool d1 = c == [1, 2, 3]
    bool d2 = c == {"0": 1}
    bool n1 = 1 == json(1.0)
    bool n2 = "s" == json("s")
    bool n3 = true == json(1)
    info "{same} {diff} {d1} {d2} {n1} {n2} {n3}"

  on texts:
    json w = {"q": "say \"hi\"\n\ttab \\ back", "u": "é ø", "big": 1.5e20, "neg": -0.0, "i": -2147483648}
    str t = json_text(w)
    say(t)
    json back = json_parse(t)
    info "round={back == w}"
    str k = kind(w["q"])
    say(k + " " + kind(w["big"]) + " " + kind(null) + " " + kind([]) + " " + kind({}) + " " + kind(true))
    say(json_text(1.5) + json_text("x") + json_text(null))

  on parse(s):
    json v = json_parse(s)
    info "parsed {v}"

  on convert:
    json v = json_parse("{\"i\": 7, \"f\": 2.75, \"s\": \"txt\", \"b\": true, \"big\": 3000000000}")
    int i = int(v["i"]) + int(v["f"])
    float f = float(v["f"]) + float(v["i"])
    str s = str(v["s"])
    bool b = bool(v["b"])
    info "{i} {f} {s} {b} {v[\"big\"]}"
    info "{get(v, \"zz\", \"dflt\")} {get(v, \"s\", 0)} {has(v, \"b\")} {has(v, \"q\")}"

  on faults(which):
    json v = {"s": "x", "list": [1]}
    if which == 1:
      int i1 = int(v["s"])
    elif which == 2:
      int i2 = int(v["missing"])
    elif which == 3:
      str s = str(v["list"])
    elif which == 4:
      v["list"][5] = 1
    elif which == 5:
      v["s"]["deeper"] = 1
    elif which == 6:
      json p1 = json_parse("[1, 2")
    elif which == 7:
      json p2 = json_parse("[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]")
    elif which == 8:
      json p = json_parse("[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]")
      info "16 deep ok"
      p[0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0] = [1]
    elif which == 9:
      append(v["s"], 1)
    elif which == 10:
      v[0] = 1
    info "no fault {which}"
