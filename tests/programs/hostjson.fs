# json at the host boundary (image format 8): extern parameters and results, event
# parameters, raise_event copies, text from the host, faults on bad text and no room
flow hostjson version 1

extern fetch(str url) -> json
extern show(json doc, int n)
extern pick(json doc) -> json

event got(json doc, int n)
event go
event ask
event relay
event many(int n)

json last
json kept = {"seen": []}
int count = 0

state main:
  on go:
    last = fetch("http://x")
    info "fetched={last} kind={kind(last)}"
    show(last, len(last))
    show(last["items"][1], 0)
    show(null, 0)

  on got(doc, n):
    count = count + n
    append(kept["seen"], doc)
    info "got doc={doc} kind={kind(doc)} n={n} count={count} kept={kept}"

  on ask:
    json r = pick(kept)
    info "picked={r} same={r == kept}"
    r["extra"] = true
    info "kept={kept}"

  on relay:
    json d = {"a": [1, 2], "b": "x"}
    raise_event got(d, 7)
    d["a"][0] = 100
    info "after raise d={d}"

  on many(n):
    int i = 0
    while i < n:
      append(kept["seen"], fetch("again"))
      i = i + 1
    info "seen={len(kept[\"seen\"])}"
