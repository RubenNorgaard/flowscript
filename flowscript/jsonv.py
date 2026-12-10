"""json values (SPEC 7.2): null, bool, number, string, array and object.

In the reference VM a json value is a plain value when it is a scalar (None for null, bool,
int, float, Str) and a JArr / JObj when it is a container.  Containers live in the VM's
memory together with the run-time strings, and their costs are defined by the spec so that
both VMs run out of memory at the same instruction:

    a container    8 bytes + capacity x entry
    an entry       12 bytes in an array (a tagged value), 16 in an object (a key and a value)

A container made whole (a literal, json_parse, a copy, keys()) has exactly the capacity it
needs; when one fills up, it moves to a block of twice the capacity (at least 4), and the old
block becomes garbage.  The order in which an operation allocates is part of the rules too
(see the functions below; c/flowscript.c follows the same order).
"""

from . import values as V
from .values import Str, ValueFault, BAD_VALUE

JSON = 6                 # the type code of json (image format 7)
HDR, AENT, OENT = 8, 12, 16
JSON_DEPTH = 16          # FS_JSON_DEPTH: containers nested deeper are fault 14
TOO_DEEP = 14


class JArr:
    __slots__ = ("items", "cap")

    def __init__(self, cap=0):
        self.items = []
        self.cap = cap

    def __repr__(self):
        return "JArr(%s)" % text(self).decode("utf-8", "replace")


class JObj:
    __slots__ = ("d", "cap")       # d: key bytes -> [key Str, value], in insertion order

    def __init__(self, cap=0):
        self.d = {}
        self.cap = cap

    def __repr__(self):
        return "JObj(%s)" % text(self).decode("utf-8", "replace")

    def __len__(self):
        return len(self.d)


class JText:
    """The initial value of a json global in a program: canonical text, parsed into the VM's
    memory whenever the globals are set to their initial values."""
    __slots__ = ("b",)

    def __init__(self, b):
        self.b = b

    def __eq__(self, other):
        return isinstance(other, JText) and other.b == self.b

    def __hash__(self):
        return hash(self.b)

    def __repr__(self):
        return "JText(%r)" % self.b


def is_container(v):
    return type(v) is JArr or type(v) is JObj


def count(c):
    return len(c.items) if type(c) is JArr else len(c.d)


def cost(c):
    return HDR + c.cap * (AENT if type(c) is JArr else OENT)


def block_cost(kind_arr, cap):
    return HDR + cap * (AENT if kind_arr else OENT)


def grown(cap):
    return 4 if cap < 2 else 2 * cap


def depth(v):
    """Containers nested in v, v included (a scalar: 0)."""
    if type(v) is JArr:
        return 1 + max((depth(x) for x in v.items), default=0)
    if type(v) is JObj:
        return 1 + max((depth(e[1]) for e in v.d.values()), default=0)
    return 0


def is_json_scalar(v):
    return v is None or type(v) in (bool, int, float, Str)


def kind(v):
    if v is None:
        return "null"
    t = type(v)
    if t is bool:
        return "bool"
    if t is int or t is float:
        return "number"
    if t is Str:
        return "string"
    if t is JArr:
        return "array"
    if t is JObj:
        return "object"
    raise ValueFault(V.TYPE_MISMATCH)


def get(c, k):
    """c[k]: the value, or None (null) when c is not a container or has no such entry."""
    if type(c) is JObj:
        if type(k) is Str:
            e = c.d.get(k.b)
            return None if e is None else e[1]
        return None
    if type(c) is JArr:
        if type(k) is int and 0 <= k < len(c.items):
            return c.items[k]
    return None


def eq(a, b):
    """Deep equality: objects in any key order, an int equal to a float of the same value."""
    ta, tb = type(a), type(b)
    if ta in (int, float) and tb in (int, float):
        return a == b
    if ta is not tb:
        return False
    if a is None or ta is bool:
        return a == b
    if ta is Str:
        return a.b == b.b
    if ta is JArr:
        return len(a.items) == len(b.items) and all(eq(x, y) for x, y in zip(a.items, b.items))
    if ta is JObj:
        if len(a.d) != len(b.d):
            return False
        for kb, (_k, v) in a.d.items():
            e = b.d.get(kb)
            if e is None or not eq(v, e[1]):
                return False
        return True
    return False


# ---- canonical text -----------------------------------------------------------------------
def quote(b):
    """A JSON string: the bytes as they are, with ", \\ and control characters escaped."""
    out = bytearray(b'"')
    for c in b:
        if c == 0x22:
            out += b'\\"'
        elif c == 0x5C:
            out += b"\\\\"
        elif c == 0x0A:
            out += b"\\n"
        elif c == 0x0D:
            out += b"\\r"
        elif c == 0x09:
            out += b"\\t"
        elif c == 0x08:
            out += b"\\b"
        elif c == 0x0C:
            out += b"\\f"
        elif c < 0x20:
            out += b"\\u%04x" % c
        else:
            out.append(c)
    out += b'"'
    return bytes(out)


def number_text(v):
    if type(v) is int:
        return str(v).encode()
    if v != v or v in (float("inf"), float("-inf")):
        return b"null"
    return V.fmt_float(v).encode()


def text(v):
    """Canonical JSON text (bytes): compact, keys in insertion order."""
    out = []
    _text(v, out)
    return b"".join(out)


def _text(v, out):
    t = type(v)
    if v is None:
        out.append(b"null")
    elif t is bool:
        out.append(b"true" if v else b"false")
    elif t is int or t is float:
        out.append(number_text(v))
    elif t is Str:
        out.append(quote(v.b))
    elif t is JArr:
        out.append(b"[")
        for i, x in enumerate(v.items):
            if i:
                out.append(b",")
            _text(x, out)
        out.append(b"]")
    elif t is JObj:
        out.append(b"{")
        for i, (k, x) in enumerate(v.d.values()):
            if i:
                out.append(b",")
            out.append(quote(k.b))
            out.append(b":")
            _text(x, out)
        out.append(b"}")
    else:
        raise ValueFault(V.TYPE_MISMATCH)


def to_python(v):
    """A json value as plain Python: None, bool, int, float, str, list, dict."""
    t = type(v)
    if t is Str:
        return v.b.decode("utf-8", "surrogateescape")
    if t is JArr:
        return [to_python(x) for x in v.items]
    if t is JObj:
        return {k.b.decode("utf-8", "surrogateescape"): to_python(x) for k, x in v.d.values()}
    return v


# ---- operations that allocate ------------------------------------------------------------
# `mem` is the VM: mem.new_container(is_array, cap) and mem.alloc(bytes) raise ValueFault;
# mem.pins is a list of values the collector keeps (C locals in the C VM).

def room(mem, c):
    """Make room for one more entry: a full container moves to a block twice as large."""
    if count(c) >= c.cap:
        cap = grown(c.cap)
        mem.alloc_block(block_cost(type(c) is JArr, cap))
        c.cap = cap


def put(mem, o, k, v):
    """o[k] = v (k a Str): replaces the value in place, or adds the key at the end."""
    e = o.d.get(k.b)
    if e is not None:
        e[1] = v
        return
    room(mem, o)
    o.d[k.b] = [k, v]


def append(mem, a, v):
    room(mem, a)
    a.items.append(v)


def copy(mem, v):
    """A deep copy: new containers (exactly as large as needed), the same strings.
    Each container is made before its entries are copied (depth first, in order)."""
    t = type(v)
    if t is JArr:
        c = mem.new_container(True, len(v.items))
        mem.pins.append(c)
        try:
            for x in v.items:
                c.items.append(copy(mem, x))
        finally:
            mem.pins.pop()
        return c
    if t is JObj:
        c = mem.new_container(False, len(v.d))
        mem.pins.append(c)
        try:
            for kb, (k, x) in v.d.items():
                c.d[kb] = [k, copy(mem, x)]
        finally:
            mem.pins.pop()
        return c
    return v


def keys(mem, v):
    if type(v) is not JObj:
        return mem.new_container(True, 0)
    a = mem.new_container(True, len(v.d))
    for k, _x in v.d.values():
        a.items.append(k)
    return a


# ---- json_parse ---------------------------------------------------------------------------
WS = b" \t\n\r"


def prescan(b, i):
    """Entries of the array/object whose body starts at b[i] (after the bracket): the commas
    outside strings and nested brackets, plus one, or 0 if the body is empty.  Only a size
    hint: the text is checked by the parse itself."""
    n = len(b)
    level = 0
    commas = 0
    seen = False
    while i < n:
        c = b[i]
        if c == 0x22:
            seen = True
            i += 1
            while i < n and b[i] != 0x22:
                i += 2 if b[i] == 0x5C else 1
        elif c in (0x5B, 0x7B):
            seen = True
            level += 1
        elif c in (0x5D, 0x7D):
            if level == 0:
                break
            level -= 1
        elif c == 0x2C:
            if level == 0:
                commas += 1
        elif c not in WS:
            seen = True
        i += 1
    return commas + 1 if (seen or commas) else 0


class Parser:
    """json_parse: strict JSON (RFC 8259) into VM memory; any error is fault 13, nesting
    deeper than JSON_DEPTH is fault 14.  Integers that fit in 32 bits are ints, other
    numbers floats."""

    def __init__(self, mem, b, max_depth=JSON_DEPTH):
        self.mem = mem
        self.b = b
        self.i = 0
        self.max_depth = max_depth

    def ws(self):
        b, i, n = self.b, self.i, len(self.b)
        while i < n and b[i] in WS:
            i += 1
        self.i = i

    def fail(self):
        raise ValueFault(BAD_VALUE)

    def parse(self):
        self.ws()
        v = self.value(0)
        self.ws()
        if self.i != len(self.b):
            self.fail()
        return v

    def value(self, level):
        b = self.b
        if self.i >= len(b):
            self.fail()
        c = b[self.i]
        if c == 0x7B:
            return self.obj(level + 1)
        if c == 0x5B:
            return self.arr(level + 1)
        if c == 0x22:
            return self.mem.alloc(self.string())
        for word, v in ((b"true", True), (b"false", False), (b"null", None)):
            if b.startswith(word, self.i):
                self.i += len(word)
                return v
        if c == 0x2D or 0x30 <= c <= 0x39:
            return self.number()
        self.fail()

    def obj(self, level):
        if level > self.max_depth:
            raise ValueFault(TOO_DEEP)
        mem = self.mem
        self.i += 1
        o = mem.new_container(False, prescan(self.b, self.i))
        mem.pins.append(o)
        try:
            self.ws()
            if self.i < len(self.b) and self.b[self.i] == 0x7D:
                self.i += 1
                return o
            while True:
                self.ws()
                if self.i >= len(self.b) or self.b[self.i] != 0x22:
                    self.fail()
                k = mem.alloc(self.string())
                mem.pins.append(k)
                try:
                    self.ws()
                    if self.i >= len(self.b) or self.b[self.i] != 0x3A:
                        self.fail()
                    self.i += 1
                    self.ws()
                    v = self.value(level)
                    mem.pins.append(v)
                    try:
                        put(mem, o, k, v)
                    finally:
                        mem.pins.pop()
                finally:
                    mem.pins.pop()
                self.ws()
                if self.i < len(self.b) and self.b[self.i] == 0x2C:
                    self.i += 1
                    continue
                if self.i < len(self.b) and self.b[self.i] == 0x7D:
                    self.i += 1
                    return o
                self.fail()
        finally:
            mem.pins.pop()

    def arr(self, level):
        if level > self.max_depth:
            raise ValueFault(TOO_DEEP)
        mem = self.mem
        self.i += 1
        a = mem.new_container(True, prescan(self.b, self.i))
        mem.pins.append(a)
        try:
            self.ws()
            if self.i < len(self.b) and self.b[self.i] == 0x5D:
                self.i += 1
                return a
            while True:
                self.ws()
                v = self.value(level)
                mem.pins.append(v)
                try:
                    append(mem, a, v)
                finally:
                    mem.pins.pop()
                self.ws()
                if self.i < len(self.b) and self.b[self.i] == 0x2C:
                    self.i += 1
                    continue
                if self.i < len(self.b) and self.b[self.i] == 0x5D:
                    self.i += 1
                    return a
                self.fail()
        finally:
            mem.pins.pop()

    def hex4(self):
        h = self.b[self.i:self.i + 4]
        if len(h) != 4 or any(c not in b"0123456789abcdefABCDEF" for c in h):
            self.fail()
        self.i += 4
        return int(h, 16)

    def string(self):
        """The bytes of the string at b[i] (its opening quote)."""
        b, n = self.b, len(self.b)
        self.i += 1
        out = bytearray()
        while True:
            if self.i >= n:
                self.fail()
            c = b[self.i]
            if c == 0x22:
                self.i += 1
                return bytes(out)
            if c < 0x20:
                self.fail()
            if c != 0x5C:
                out.append(c)
                self.i += 1
                continue
            self.i += 1
            if self.i >= n:
                self.fail()
            e = b[self.i]
            self.i += 1
            simple = {0x22: 0x22, 0x5C: 0x5C, 0x2F: 0x2F, 0x62: 8, 0x66: 12, 0x6E: 10, 0x72: 13, 0x74: 9}
            if e in simple:
                out.append(simple[e])
                continue
            if e != 0x75:
                self.fail()
            u = self.hex4()
            if 0xD800 <= u < 0xDC00:
                if b[self.i:self.i + 2] != b"\\u":
                    self.fail()
                self.i += 2
                lo = self.hex4()
                if not 0xDC00 <= lo < 0xE000:
                    self.fail()
                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00)
            elif 0xDC00 <= u < 0xE000:
                self.fail()
            out += chr(u).encode("utf-8")

    def number(self):
        b, n = self.b, len(self.b)
        start = self.i
        i = start
        if b[i] == 0x2D:
            i += 1
        if i >= n or not 0x30 <= b[i] <= 0x39:
            self.fail()
        if b[i] == 0x30:
            i += 1
        else:
            while i < n and 0x30 <= b[i] <= 0x39:
                i += 1
        integral = True
        if i < n and b[i] == 0x2E:
            integral = False
            i += 1
            if i >= n or not 0x30 <= b[i] <= 0x39:
                self.fail()
            while i < n and 0x30 <= b[i] <= 0x39:
                i += 1
        if i < n and b[i] in b"eE":
            integral = False
            i += 1
            if i < n and b[i] in b"+-":
                i += 1
            if i >= n or not 0x30 <= b[i] <= 0x39:
                self.fail()
            while i < n and 0x30 <= b[i] <= 0x39:
                i += 1
        self.i = i
        t = b[start:i]
        if integral and len(t) <= 11:
            v = int(t)
            if -2 ** 31 <= v < 2 ** 31:
                return v
        return V.parse_float(t)
