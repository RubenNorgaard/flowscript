# test_api (c/test_api.c): json values seen from the host: fs_global / fs_format, a json
# text handed to an extern, faults that leave the VM running, snapshots
flow apijson version 1

extern say(str s)

event set(str text)
event grow(int n)
event bump

json doc = {"n": 1, "tags": ["a"]}

state main:
  on set(text):
    doc = json_parse(text)

  on grow(n):
    int i = 0
    while i < n:
      append(doc["tags"], "tag " + str(i))
      i = i + 1

  on bump:
    doc["n"] = int(doc["n"]) + 1
    say(json_text(doc))
