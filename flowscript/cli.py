"""Command line front end:  python3 -m flowscript <command> ...

  compile  FILE.fs [-o OUT.fsb] [-g] [--no-help] [--size]
                                        compile to bytecode (-g: include debug section;
                                        --no-help: leave the parameters' help text out)
  check    FILE.fs|FILE.fsb --host HOST.fsh
                                        does the script fit the host (its externs and
                                        events, by name and types)? exit status 1 if not
  params   FILE.fs|FILE.fsb             list the parameters (type, default, range, help)
                                        and the rules they must keep
  size     FILE.fs|FILE.fsb [-g] [--json]
                                        where the image bytes go, RAM needed by the C VM,
                                        smallest FS_* build settings, optimization hints
  disasm   FILE.fs|FILE.fsb             print a disassembly
  fmt      FILE.fs [-w]                 print (or rewrite) in canonical format
  ast      FILE.fs                      print the visual model (AST JSON)
  run      FILE.fs|FILE.fsb [SCENARIO] [--param NAME=VALUE ...] [--record OUT.rec]
           [--observe OUT.obs] [--board B | --host H.fsh | --mem-bytes N]
                                        run with stubbed externs, print trace (and record it,
                                        or write the observation stream: monitor mode);
                                        --param sets a parameter before the start;
                                        --board / --host / --mem-bytes: the device's value
                                        memory (faults 11 and 12 where it would have them)
  replay   FILE.fs|FILE.fsb REC|- [--svg OUT.svg] [--image DEVICE.fsb]
                                        replay a recording (- : stream it from stdin, e.g. a
                                        serial port; binary, or text with #FS: lines; a
                                        recording or an observation stream) and print the
                                        trace; --svg redraws the state diagram,
                                        current state highlighted, on changes; --image
                                        replays that image while FILE.fs draws the diagram
  view     FILE.fs|FILE.fsb [INPUT|-] [--image DEVICE.fsb] [--port N] [--no-browser]
                                        follow a device in the browser: state, variables,
                                        logs, events, with a timeline.  Pipe its output in
                                        (cat /dev/ttyACM0 | flowscript view app.fs > run.log
                                        keeps a timestamped copy) or give a saved file
  ctl      [-s SOCKET] COMMAND ...      control fsd, the runner daemon (flowscript ctl help)
  device   (--port P | --sim DIR) COMMAND ...
                                        deploy to / configure / watch a device running the
                                        FlowScript device runtime (flowscript device help)
  profile  FILE.fs REC|- [--svg OUT.svg] [--only PART] [--json]
                                        what a recorded run did: handlers by cost (runs,
                                        instructions, budget headroom), extern calls, how
                                        each decision went, what never ran; --svg draws
                                        the flowchart with the counts
  mermaid  FILE.fs                      print a Mermaid flowchart
  migrate  FILE.fs [-w]                 rewrite a 0.1 program (any_state) for 0.2
  debug    FILE.fs [--port N]           start the 3-view web debugger
"""

import argparse
import json
import os
import sys

from .lexer import FlowError
from .parser import parse
from .printer import to_source
from .compiler import compile_source, compile_ast
from .bytecode import Program, disassemble_text
from .values import STR_BYTES as STR_BYTES_DEFAULT


def run_mem_bytes(args):
    """The value memory for flowscript run: --mem-bytes, else the board's / host profile's."""
    if args.mem_bytes is not None:
        return args.mem_bytes
    if args.board or args.host:
        from .hostprofile import HostProfile
        from .boards import profile
        return (profile(args.board) if args.board else HostProfile.load(args.host)).limits["mem_bytes"]
    return None


def load_program(path):
    if path.endswith(".fsb"):
        with open(path, "rb") as f:
            return Program.from_bytes(f.read())
    with open(path) as f:
        _ast, prog, _dbg = compile_source(f.read())
    return prog


def params_text(prog):
    """`flowscript params`: the parameters and rules, one per line."""
    from . import values as V
    if not prog.param_info:
        return "no parameters\n"
    lines = []
    for i, (name, help_, lo, hi) in enumerate(prog.param_info):
        v = prog.globals[i]
        line = "param %s %s = %s" % (V.TYPE_NAMES[V.type_of(v)], name, V.show(v))
        if lo is not None:
            line += " in %s..%s" % (V.show(lo), V.show(hi))
        lines.append(line + ("   # " + help_.replace("\n", " ") if help_ else ""))
    for m in prog.rules:
        lines.append("require: %s" % m)
    return "\n".join(lines) + "\n"


def preset_lines(prog, settings):
    """--param NAME=VALUE ... as scenario 'preset' lines (a str value is quoted as given)."""
    from . import values as V
    out = []
    for s in settings:
        name, sep, text = s.partition("=")
        i = prog.param_index(name.strip())
        if not sep or i < 0:
            known = ", ".join(p[0] for p in prog.param_info) or "none"
            raise FlowError("--param %s: expected NAME=VALUE with a parameter of the program (%s)" % (s, known))
        if V.type_of(prog.globals[i]) == V.STR and not text.startswith('"'):
            text = V.quote(text.encode("utf-8"))
        out.append("preset %s %s\n" % (name.strip(), text))
    return "".join(out)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv and argv[0] == "ctl":               # its own argument parsing (flowscript ctl help)
        from .daemon import ctl_main
        return ctl_main(argv[1:])
    if argv and argv[0] == "device":            # (flowscript device help)
        from .device import device_main
        return device_main(argv[1:])
    ap = argparse.ArgumentParser(prog="flowscript", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd")
    p = sub.add_parser("compile")
    p.add_argument("file")
    p.add_argument("-o", "--output")
    p.add_argument("-g", "--debug", action="store_true")
    p.add_argument("--no-help", action="store_true", help="leave the parameters' help text out of the image")
    p.add_argument("--size", action="store_true", help="print the size report")
    p = sub.add_parser("check")
    p.add_argument("file")
    p.add_argument("--host", required=True, help="the host profile (.fsh)")
    p = sub.add_parser("params")
    p.add_argument("file")
    p = sub.add_parser("size")
    p.add_argument("file")
    p.add_argument("-g", "--debug", action="store_true", help="include the debug section")
    p.add_argument("--json", action="store_true")
    p = sub.add_parser("disasm")
    p.add_argument("file")
    p = sub.add_parser("fmt")
    p.add_argument("file")
    p.add_argument("-w", "--write", action="store_true")
    p = sub.add_parser("ast")
    p.add_argument("file")
    p = sub.add_parser("run")
    p.add_argument("file")
    p.add_argument("scenario", nargs="?")
    p.add_argument("--param", action="append", default=[], metavar="NAME=VALUE",
                   help="set a parameter before the start (repeatable)")
    p.add_argument("--record", help="write the recording (inputs) to this file")
    p.add_argument("--observe", help="write the observation stream (monitor mode, SPEC 10.5) to this file")
    p.add_argument("--mem-bytes", "--str-bytes", type=int, metavar="N", dest="mem_bytes",
                   help="memory of the VM for strings and json, as the device's FS_MEM_BYTES (default %d)"
                   % STR_BYTES_DEFAULT)
    p.add_argument("--board", help="run with this board's limits (flowscript device boards)")
    p.add_argument("--host", help="run with the limits of this host profile (.fsh)")
    p = sub.add_parser("replay")
    p.add_argument("file")
    p.add_argument("recording")
    p.add_argument("--svg", help="keep this SVG file showing the current state")
    p.add_argument("--image", help="the .fsb the device runs (e.g. a -g build): replay that image, "
                                   "and use FILE.fs only to draw --svg")
    p = sub.add_parser("view")
    p.add_argument("file")
    p.add_argument("input", nargs="?", default="-",
                   help="a saved device log / recording, a serial device, tcp://NAME.local (a device on Wi-Fi), or - (stdin, the default)")
    p.add_argument("--image", help="the .fsb the device runs, if it was not compiled from FILE.fs")
    p.add_argument("--port", type=int, default=8643)
    p.add_argument("--no-browser", action="store_true")
    p.add_argument("--no-echo", action="store_true",
                   help="don't copy the input to stdout (default: copy it when stdout is redirected)")
    p = sub.add_parser("migrate", help="rewrite an older script for this version (0.1 any_state; "
                       "0.10 bool: truth ints become bools, int conditions are compared)")
    p.add_argument("file")
    p.add_argument("-w", "--write", action="store_true", help="rewrite FILE in place (default: print it)")
    p = sub.add_parser("profile")
    p.add_argument("file")
    p.add_argument("recording")
    p.add_argument("--svg")
    p.add_argument("--only", help="draw only this part (decls, funcs, func:NAME, state:NAME, on:STATE.EVENT)")
    p.add_argument("--json", action="store_true")
    p = sub.add_parser("mermaid")
    p.add_argument("file")
    p = sub.add_parser("debug")
    p.add_argument("file", nargs="?")
    p.add_argument("--port", type=int, default=8642)
    p.add_argument("--no-browser", action="store_true")
    args = ap.parse_args(argv)

    try:
        if args.cmd == "compile":
            with open(args.file) as f:
                _ast, prog, dbg = compile_source(f.read())
            for w in dbg.warnings:
                print("%s: line %d: warning: %s" % (args.file, w["line"], w["msg"]), file=sys.stderr)
            out = args.output or os.path.splitext(args.file)[0] + ".fsb"
            data = prog.to_bytes(debug=args.debug, help=not args.no_help)
            with open(out, "wb") as f:
                f.write(data)
            print("%s: %d bytes (%d bytes code)" % (out, len(data), len(prog.code)))
            if args.size:
                from .sizes import size_report, format_report
                print()
                sys.stdout.write(format_report(size_report(prog, args.debug), os.path.basename(args.file)))
        elif args.cmd == "size":
            from .sizes import size_report, format_report
            prog = load_program(args.file)
            image = open(args.file, "rb").read() if args.file.endswith(".fsb") else None
            rep = size_report(prog, args.debug, image)
            if args.json:
                print(json.dumps(rep, indent=1))
            else:
                sys.stdout.write(format_report(rep, os.path.basename(args.file)))
        elif args.cmd == "check":
            from .hostprofile import HostProfile
            host = HostProfile.load(args.host)
            if args.file.endswith(".fsb"):
                prog = load_program(args.file)
            else:
                from .api import compile as compile_program
                with open(args.file) as f:
                    prog = compile_program(f.read())      # keeps the source: problems name their lines
            problems = host.check(prog)
            for pr in problems:
                print("%s: %s" % (args.file, pr), file=sys.stderr)
            if problems:
                return 1
            print("%s fits %s" % (args.file, host.name or args.host))
        elif args.cmd == "params":
            sys.stdout.write(params_text(load_program(args.file)))
        elif args.cmd == "disasm":
            sys.stdout.write(disassemble_text(load_program(args.file)))
        elif args.cmd == "fmt":
            with open(args.file) as f:
                src = to_source(parse(f.read()))
            if args.write:
                with open(args.file, "w") as f:
                    f.write(src)
            else:
                sys.stdout.write(src)
        elif args.cmd == "ast":
            with open(args.file) as f:
                print(json.dumps(parse(f.read()), indent=1))
        elif args.cmd == "run":
            from .runner import run_scenario
            prog = load_program(args.file)
            text = ""
            if args.scenario:
                with open(args.scenario) as f:
                    text = f.read()
            text = preset_lines(prog, args.param) + text
            sink = osink = None
            if args.record:
                rec = open(args.record, "wb")
                sink = rec.write
            if args.observe:
                obs = open(args.observe, "wb")
                osink = obs.write
            run_scenario(prog, text, print, record=sink, observe=osink, str_bytes=run_mem_bytes(args))
            if args.record:
                rec.close()
            if args.observe:
                obs.close()
        elif args.cmd == "replay":
            from .runner import replay_recording
            from .svg import to_svg
            prog = load_program(args.file)
            source = None
            if not args.file.endswith(".fsb"):
                with open(args.file) as f:
                    source = f.read()
            if args.svg and source is None:
                raise FlowError("--svg needs the source (FILE.fs): bytecode has no flowchart")
            if args.image:
                # Replay the image the device runs (e.g. a -g build: keyframes are checked
                # against its CRC-32); the source only draws the state diagram.
                if source is None:
                    raise FlowError("--image goes with the source (FILE.fs): FILE is already bytecode")
                with open(args.image, "rb") as f:
                    raw = f.read()
                try:
                    image_prog = Program.from_bytes(raw)
                except ValueError as e:
                    raise FlowError("%s: %s" % (args.image, e))
                if raw not in (prog.to_bytes(debug=False), prog.to_bytes(debug=True)):
                    print("%s: warning: %s was not compiled from this source; replaying the image, "
                          "the state diagram may not match it" % (args.file, args.image), file=sys.stderr)
                prog = image_prog

            def redraw(state):
                tmp = args.svg + ".tmp"
                with open(tmp, "w") as f:
                    f.write(to_svg(source, "states", state=state))
                os.replace(tmp, args.svg)            # a viewer never reads a half-written file

            def chunks(fd):
                while True:
                    b = os.read(fd, 4096)
                    if not b:
                        return
                    yield b

            import itertools
            from .transport import recording_bytes
            from .observe import is_observation
            from .runner import monitor_trace
            out = lambda line: print(line, flush=True)
            on_state = redraw if args.svg else None
            if args.recording == "-":           # binary or text (#FS: lines, SPEC 10.4)
                frames = recording_bytes(chunks(sys.stdin.fileno()))
            else:
                with open(args.recording, "rb") as f:
                    frames = recording_bytes([f.read()])
            first = next(frames, None)
            frames = itertools.chain([first] if first else [], frames)
            if first and is_observation(first):  # monitor mode (SPEC 10.5): shown, not re-run
                monitor_trace(prog, frames, out, on_state)
            else:
                replay_recording(prog, frames, out, on_state)
        elif args.cmd == "view":
            from .view import serve
            serve(args.file, args.input, image=args.image, port=args.port,
                  open_browser=not args.no_browser, echo=False if args.no_echo else None)
        elif args.cmd == "migrate":
            from .migrate import migrate
            with open(args.file) as f:
                out, notes = migrate(f.read())
            for n in notes:
                print("%s: %s" % (args.file, n), file=sys.stderr)
            if args.write:
                with open(args.file, "w") as f:
                    f.write(out)
            else:
                sys.stdout.write(out)
        elif args.cmd == "profile":
            from .profiler import profile
            from .api import compile as compile_program
            with open(args.file) as f:
                src = f.read()
            prog = compile_program(src)
            if args.recording == "-":
                data = sys.stdin.buffer.read()
            else:
                with open(args.recording, "rb") as f:
                    data = f.read()
            prof = profile(prog, data)
            sys.stdout.write(prof.to_json() + "\n" if args.json else prof.report())
            if args.svg:
                from .svg import to_svg
                with open(args.svg, "w") as f:
                    f.write(to_svg(prog, heat=prof.heat, only=args.only))
        elif args.cmd == "mermaid":
            from .mermaid import to_mermaid
            with open(args.file) as f:
                sys.stdout.write(to_mermaid(parse(f.read())))
        elif args.cmd == "debug":
            from .debugger.server import serve
            serve(args.file, args.port, open_browser=not args.no_browser)
        else:
            ap.print_help()
            return 1
    except FlowError as e:
        print("%s: %s" % (getattr(args, "file", ""), e), file=sys.stderr)
        return 1
    return 0
