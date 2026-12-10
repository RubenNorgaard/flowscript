#!/usr/bin/env python3
"""Differential fuzzer for json_parse / json_text: C VM against the Python VM.

Generates json texts (random values, deeply nested ones, odd numbers and escapes) and
mutated copies of them (characters deleted, inserted, replaced, cut short), posts them to
a small program that parses, prints and re-parses each one, and runs the program on the
Python VM and on a C build (default c/fsrun-bigmem; fsrun-asan finds memory errors).  Both
must accept and reject the same texts, with the same values, texts and faults (SPEC 7.2).

    python3 tests/fuzz_json.py [-n ROUNDS] [--per N] [--seed N] [--runner fsrun-asan]
"""

import argparse
import os
import random
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
from flowscript.values import quote  # noqa: E402

CDIR = os.path.join(ROOT, "c")
MEM = {"fsrun-bigmem": 16384, "fsrun-tinystr": 256}

PROGRAM = """\
flow fuzzjson version 1

event parse(str s)

state main:
  on parse(s):
    json j = json_parse(s)
    info "{j}"
    info "{kind(j)} {len(j)} {json_text(j) == s}"
    json k = json_parse(json_text(j))
    info "{k == j}"
"""

# (no NUL: a host passes strings to the C VM NUL-terminated, so fsrun would cut the text there)
ALPHABET = '{}[]:,"\\ \t\n0123456789-+.eEtrufalsn' + "abu\x01\x1f\x7f\xc3\xa9\xed\xa0\x80"


def number(rng):
    return rng.choice([
        str(rng.randint(-10, 10)), str(rng.randint(-2 ** 31, 2 ** 31 - 1)),
        str(rng.choice([2 ** 31, -2 ** 31 - 1, 10 ** 11, 10 ** 30])),
        "-0", "0.0", "-0.0", "1e400", "-1e400", "1e-400", "1E2", "2.5e-3", "1.5E+20",
        "%d.%d" % (rng.randint(0, 999), rng.randint(0, 999)), "%de%d" % (rng.randint(1, 9), rng.randint(-20, 20)),
        "0.1", "123456789012", "1.7976931348623157e308", "5e-324", "00", "01", "1.", ".5", "+1", "-",
    ])


def string(rng):
    parts = []
    for _ in range(rng.randint(0, 6)):
        parts.append(rng.choice([
            "a", "key", " ", "é", "ø", "😀", "\\n", "\\t", "\\\"", "\\\\", "\\/", "\\b", "\\f", "\\r",
            "\\u0041", "\\u00e9", "\\u0000", "\\u001f", "\\ud83d\\ude00", "\\ud800", "\\udc00",
            "\\uD83D\\uDE00", "\\u12", "\\x41", "\x01", "\t",
        ]))
    return '"' + "".join(parts) + '"'


def value(rng, depth):
    r = rng.random()
    if depth > 0 and r < 0.25:
        n = rng.randint(0, 4)
        return "[" + rng.choice([",", ", "]).join(value(rng, depth - 1) for _ in range(n)) + "]"
    if depth > 0 and r < 0.5:
        n = rng.randint(0, 4)
        keys = [rng.choice(['"a"', '"b"', '"key"', '""', '"é"', string(rng)]) for _ in range(n)]
        return "{" + ",".join("%s:%s" % (k, value(rng, depth - 1)) for k in keys) + "}"
    if r < 0.7:
        return number(rng)
    if r < 0.9:
        return string(rng)
    return rng.choice(["true", "false", "null"])


def nested(rng):
    d = rng.randint(14, 18)
    inner = rng.choice(["1", "[]", "{}", '"x"'])
    for _ in range(d):
        inner = ("[%s]" % inner) if rng.random() < 0.5 else ('{"k":%s}' % inner)
    return inner


def mutate(rng, t):
    b = list(t)
    for _ in range(rng.randint(1, 3)):
        k = rng.randrange(4)
        i = rng.randrange(len(b) + 1)
        if k == 0 and b:
            del b[min(i, len(b) - 1)]
        elif k == 1:
            b.insert(i, rng.choice(ALPHABET))
        elif k == 2 and b:
            b[min(i, len(b) - 1)] = rng.choice(ALPHABET)
        else:
            b = b[:i]
    return "".join(b)


def text(rng):
    t = nested(rng) if rng.random() < 0.1 else value(rng, rng.randint(0, 4))
    if rng.random() < 0.1:
        t = rng.choice([" ", "\n", "\t", "\r"]) + t + rng.choice(["", " ", "\r\n"])
    if rng.random() < 0.5:
        t = mutate(rng, t)
    return t.encode("utf-8", "surrogatepass")[:600]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", "--rounds", type=int, default=20)
    ap.add_argument("--per", type=int, default=150, help="texts per run")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--runner", default="fsrun-bigmem")
    args = ap.parse_args()
    if subprocess.run(["make", "-s", "-C", CDIR, args.runner]).returncode != 0:
        sys.exit("fuzz_json: build failed")
    exe = os.path.join(CDIR, args.runner)
    mem = MEM.get(args.runner)
    rng = random.Random(args.seed)
    bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "fuzzjson.fs")
        fsb = os.path.join(tmp, "fuzzjson.fsb")
        scen = os.path.join(tmp, "fuzzjson.scenario")
        with open(src, "w") as f:
            f.write(PROGRAM)
        subprocess.run([sys.executable, "-m", "flowscript", "compile", src, "-o", fsb], cwd=ROOT,
                       check=True, stdout=subprocess.DEVNULL)
        for rnd in range(args.rounds):
            texts = [text(rng) for _ in range(args.per)]
            with open(scen, "w") as f:
                f.write("".join("post parse %s\n" % quote(t) for t in texts))
            py = subprocess.run([sys.executable, "-m", "flowscript", "run", src, scen] +
                                (["--mem-bytes", str(mem)] if mem else []),
                                cwd=ROOT, capture_output=True, text=True)
            c = subprocess.run([exe, fsb, scen], capture_output=True, text=True)
            if py.returncode != 0 or c.returncode != 0 or py.stdout != c.stdout:
                bad += 1
                a, b = py.stdout.splitlines(), c.stdout.splitlines()
                i = next((k for k in range(min(len(a), len(b))) if a[k] != b[k]), min(len(a), len(b)))
                print("MISMATCH in round %d (python rc=%d, c rc=%d) at output line %d:\n  python: %s\n  c:      %s"
                      % (rnd, py.returncode, c.returncode, i, a[i] if i < len(a) else "(end)",
                         b[i] if i < len(b) else "(end)"))
                print((py.stderr + c.stderr)[-1500:])
                keep = os.path.join(ROOT, "tests", "fuzz_json_%d.scenario" % rnd)
                with open(keep, "w") as f, open(scen) as g:
                    f.write(g.read())
                print("  scenario saved to %s" % keep)
    print("fuzz_json: %d runs of %d texts, %d mismatches" % (args.rounds, args.per, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
