# test_api (c/test_api.c): json at the host boundary (image format 8): an extern that
# returns json (text, scalars, a copy of a value the VM gave), one that reads json with
# the fs_json_* accessors, and an event with a json parameter
flow apihostjson version 1

extern fetch(int which) -> json
extern look(json doc) -> int

event got(json doc)
event go(int which)

json doc
int seen = 0

state main:
  on got(d):
    doc = d
    seen = look(doc)

  on go(which):
    doc = fetch(which)
    seen = look(doc)
