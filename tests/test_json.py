"""json values (SPEC 7.2): compile errors, value semantics, memory costs, the printer."""
import os, sys, unittest
sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from flowscript import compile_source, FlowError, VM
from flowscript import jsonv as J
from flowscript.parser import parse
from flowscript.printer import to_source

HERE = os.path.dirname(os.path.abspath(__file__))


def boot(body, decls=""):
    return decls + "state main:\n  on boot:\n" + "".join("    %s\n" % l for l in body.split("\n"))


def run(src, events=(), mem_bytes=None, externs=None):
    _ast, prog, _ = compile_source(src)
    trace = []
    vm = VM(prog, externs or {}, on_fault=lambda vm, c, pc: trace.append(c), mem_bytes=mem_bytes)
    vm.start()
    vm.run()
    for ev in events:
        vm.post(*ev)
        vm.run()
    return vm, trace


def text(vm, i):
    return J.text(vm.globals[i]).decode()


class Errors(unittest.TestCase):
    def bad(self, src, fragment):
        with self.assertRaises(FlowError) as cm:
            compile_source(src)
        self.assertIn(fragment, str(cm.exception))

    def test_where_json_is_not_allowed(self):
        self.bad("param json p = 1\n", "a parameter cannot be json")
        self.bad("int n = 1\njson j = [n]\n", "a json variable starts with a constant")
        self.bad('json j = {"a": 1, "a": 2}\n', 'key "a" is given twice')

    def test_paths_and_loops(self):
        self.bad(boot("int x = 1\nx[0] = 1"), "'x' is int: only a json variable has entries")
        self.bad(boot("json j = []\nj[1.5] = 1"), "a key is a str (object) or an int (array), not float")
        self.bad(boot("append(5, 1)"), "the first argument of append() is a json variable")
        self.bad(boot("json j = {}\nj" + '["a"]' * 256 + " = 1"), "a json path has at most 255 keys")
        self.bad(boot("for x in 5:\n  pass"), "for goes over a json array or object, not int")
        self.bad(boot("int x = 1\njson j = []\nfor x in j:\n  pass"), "a loop variable is a new name")
        self.bad(boot("json j = []\nfor x in j:\n  for x in j:\n    pass"), "already in use by an enclosing loop")
        self.bad(boot("json j = []\nint n = append(j, 1)"), "append(...) is a statement")

    def test_expressions(self):
        self.bad(boot("json j = {1: 2}"), "an object key is a str, not int")
        self.bad(boot("int x = 1\nint y = int(x[0])"), "only a json value has entries ([...]); this is int")
        self.bad(boot("json j = []\njson k = j + j"), "cannot use '+' on json: json_text(j) gives its text")
        self.bad(boot("json j = []\nbool b = j < j"), "cannot use '<' on json: convert it first")
        self.bad(boot("json j = json(now())"), "a time does not convert to json: write str(t)")
        self.bad(boot("json j = [1]\nint n = j[0]"), "got json, expected int: convert it, e.g. int(j)")


class Semantics(unittest.TestCase):
    def test_assignment_copies(self):
        vm, trace = run('json a = {"l": [1]}\njson b\nstate main:\n  on boot:\n'
                        '    b = a\n    b["l"][0] = 2\n    append(a["l"], 3)\n')
        self.assertEqual(trace, [])
        self.assertEqual((text(vm, 0), text(vm, 1)), ('{"l":[1,3]}', '{"l":[2]}'))

    def test_func_arguments_and_results_are_copies(self):
        vm, trace = run('json a = [1]\njson b\nfunc f(json j) -> json:\n  append(j, 9)\n  return j\n'
                        'state main:\n  on boot:\n    b = f(a)\n    append(b, 10)\n')
        self.assertEqual(trace, [])
        self.assertEqual((text(vm, 0), text(vm, 1)), ("[1]", "[1,9,10]"))

    def test_loops_go_over_a_snapshot(self):
        vm, trace = run('json a = [1, 2]\njson seen = []\nstate main:\n  on boot:\n'
                        '    for x in a:\n      append(a, x)\n      append(seen, x)\n')
        self.assertEqual(trace, [])
        self.assertEqual((text(vm, 0), text(vm, 1)), ("[1,2,1,2]", "[1,2]"))

    def test_missing_is_null_and_paths_create(self):
        vm, trace = run('json a\nbool m\nstate main:\n  on boot:\n'
                        '    m = a["x"][3]["y"] == null\n    a["p"]["q"] = 1\n    append(a["l"], true)\n')
        self.assertEqual(trace, [])
        self.assertIs(vm.globals[1], True)
        self.assertEqual(text(vm, 0), '{"p":{"q":1},"l":[true]}')

    def test_faults(self):
        src = boot("json a = [1]\na[5] = 2")
        self.assertEqual(run(src)[1], [13])                      # past the end of an array
        deep = "json d = 1\nint i = 0\nwhile i < 20:\n  d = [d]\n  i = i + 1"
        self.assertEqual(run(boot(deep))[1], [14])               # nested too deeply
        self.assertEqual(run(boot('json a = json_parse("[1,")'))[1], [13])

    def test_memory_cost_is_exact(self):
        vm, trace = run('json a = [1, 2, 3]\nevent add\nstate main:\n  on add:\n    append(a, 4)\n')
        vm.collect()
        self.assertEqual(vm.str_used, 8 + 3 * 12)               # exact capacity when made whole
        vm.post("add")
        vm.run()
        vm.collect()
        self.assertEqual(vm.str_used, 8 + 6 * 12)               # full: the capacity doubles
        obj = run('json o = {"k": 1}\nstate main:\n  on boot:\n    pass\n')[0]
        obj.collect()
        self.assertEqual(obj.str_used, 8 + 16 + J.V.str_cost(1))  # the key is a string too

    def test_out_of_memory(self):
        src = 'json a = []\nevent add(int n)\nstate main:\n  on add(n):\n    while n > 0:\n' \
              '      append(a, n)\n      n = n - 1\n'
        vm, trace = run(src, [("add", 100)], mem_bytes=512)
        self.assertEqual(trace, [11])
        # growing from 16 slots (8 + 16 * 12 = 200 bytes) to 32 (392) needs both at once: 592 > 512
        self.assertEqual(len(vm.globals[0].items), 16)


HOST = """extern fetch(str url) -> json
extern show(json doc)
event got(json doc, int n)
event go
json last
state main:
  on go:
    last = fetch("u")
    show(last)
  on got(doc, n):
    last = doc
"""


class HostBoundary(unittest.TestCase):
    def test_format_8_only_with_json_in_signatures(self):
        from flowscript.bytecode import Program
        _a, prog, _ = compile_source(HOST)
        img = prog.to_bytes()
        self.assertEqual(int.from_bytes(img[4:6], "little"), 8)
        back = Program.from_bytes(img)
        self.assertEqual(back.externs, prog.externs)
        self.assertEqual(back.events, prog.events)
        _a, p7, _ = compile_source(boot("json j = [1]"))
        self.assertEqual(int.from_bytes(p7.to_bytes()[4:6], "little"), 7)
        bad = bytearray(img)
        bad[4:6] = (7).to_bytes(2, "little")
        with self.assertRaises(ValueError):
            Program.from_bytes(bytes(bad))

    def test_plain_python_in_and_out(self):
        from flowscript import Machine
        shown = []
        _a, prog, _ = compile_source(HOST)
        m = Machine(prog, externs={"fetch": lambda u: {"a": [1, 2.5, None, True, "x"], "u": u},
                                   "show": shown.append})
        m.start()
        m.send("go")
        self.assertEqual(shown, [{"a": [1, 2.5, None, True, "x"], "u": "u"}])
        self.assertTrue(m.send("got", [1, {"k": "v"}], 2))
        self.assertEqual(J.to_python(m.vm.globals[0]), [1, {"k": "v"}])
        self.assertTrue(m.send("got", 2 ** 40, 0))          # outside the int range: a float
        self.assertEqual(m.vm.globals[0], float(2 ** 40))

    def test_text_and_faults(self):
        vm, trace = run(HOST, externs={"fetch": lambda vm, a: J.JText(b'{"a" 1}'), "show": lambda vm, a: 0})
        self.assertTrue(vm.post("got", J.JText(b'{"t":[true]}'), 1))
        vm.run()
        self.assertEqual(text(vm, 0), '{"t":[true]}')
        self.assertFalse(vm.post("got", J.JText(b"[1,"), 1))
        self.assertFalse(vm.post("got", J.JText(b"[" * 17 + b"]" * 17), 1))
        vm.post("go")
        vm.run()
        self.assertEqual(trace, [13, 14, 13])
        with self.assertRaises(TypeError):
            vm.post("got", object(), 1)

    def test_raise_event_copies(self):
        src = boot('json d = {"a": [1]}\nraise_event got(d, 1)\nd["a"][0] = 9',
                   "event got(json doc, int n)\njson last\n") + "  on got(doc, n):\n    last = doc\n"
        vm, trace = run(src)
        self.assertEqual(text(vm, 0), '{"a":[1]}')

    def test_binary_form_is_exact(self):
        vm, _ = run(boot("json j = []"), mem_bytes=4096)
        for v in [None, True, -2 ** 31, 2 ** 31 - 1, 0.1 + 0.2, float("nan"),
                  [1, [2, {"k": "v"}]], {"a": {"b": []}}]:
            made = J.from_python(vm, v)
            if J.is_container(made):
                J.append(vm, made, 5) if type(made) is J.JArr else None
            again = J.from_blob(vm, J.blob(made))
            self.assertEqual(J.blob(again), J.blob(made))
            if J.is_container(made):
                self.assertEqual(again.cap, made.cap)


class Tools(unittest.TestCase):
    def test_printer_round_trip(self):
        for fn in ("json.fs", "jsonmem.fs"):
            src = open(os.path.join(HERE, "programs", fn)).read()
            out = to_source(parse(src))
            self.assertEqual(to_source(parse(out)), out)
            self.assertEqual(compile_source(out)[1].to_bytes(), compile_source(src)[1].to_bytes())

    def test_size_report(self):
        from flowscript.sizes import size_report
        src = open(os.path.join(HERE, "programs", "json.fs")).read()
        rep = size_report(compile_source(src)[1])
        self.assertEqual(rep["ram"]["unbounded"], [])
        self.assertNotIn("FS_NO_JSON", rep["ram"]["cflags"])
        rep = size_report(compile_source(boot("int x = 1"))[1])
        self.assertIn("-DFS_NO_JSON", rep["ram"]["cflags"])


if __name__ == "__main__":
    unittest.main()
