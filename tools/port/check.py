"""Compares the functions of the port with the original (check.c), and counts them.

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import dataclasses
import hashlib
import json
import os
import re
import subprocess
from pathlib import Path

from . import build, glue
from .program import GTE_CTRL, GTE_DATA, MASK

ARGUMENT, RESULT = 0x1000000, 0x2000000
KINDS = {1: "a native function", 2: "the BIOS", 3: "a system call", 4: "the end"}


def folder_of(game, edition) -> Path:
    """where this checkout's objects are: several may work with the same calls"""
    root = str(Path(game.root).resolve())
    return game.work / edition.name / "built" / f"{Path(root).name}-{hashlib.sha256(root.encode()).hexdigest()[:8]}"


@dataclasses.dataclass
class Outcome:
    calls: int = 0                                  # captured ones
    same_calls: int = 0                             # of them, those the original goes through again
    compared: int = 0
    differences: int = 0
    covered: tuple[int, ...] = ()
    leftovers: tuple[int, ...] = ()                 # words the original makes of what lay on the stack before
    joined: int = 0                                 # differences only where two addresses had been made to lead to the same thing,
    by_chance: int = 0                              # and only where the original itself goes another way with other leftovers
    captured: bool = False                          # does a captured call differ, as it was, and not only one that is made up?
    text: list[str] = dataclasses.field(default_factory=list)

    def add(self, other: "Outcome", state: tuple[str, ...]) -> None:
        """what came of the same function in another state"""
        self.compared += other.compared
        self.differences += other.differences
        self.covered += other.covered
        self.leftovers = tuple({*self.leftovers, *other.leftovers})
        self.joined += other.joined
        self.by_chance += other.by_chance
        if other.compared:                          # so it does not matter if there was nothing to compare without it
            self.text = [line for line in self.text if "no call that was made up" not in line]
        if other.text:
            self.text += [f"    with {', '.join(state)}:", *("  " + line for line in other.text)]


class Report:
    """What check.c says, for a person to read."""

    def __init__(self, watch, symbols, reader):
        self.watch, self.symbols, self.reader, self.program = watch, symbols, reader, watch.program

    def bound(self, value: int) -> str:
        kind, which = value >> 24, value & 0xFFFFFF
        if kind == 1:
            return self.reader.called(self.watch.natives[which])
        if kind == 2:
            return f"BIOS function {which >> 8:X}:{which & 0xFF:02X}"
        return KINDS.get(kind, "nothing more")

    def place(self, address: int, arguments: list[int], module: int) -> str:
        """an address by a name of the port's, or by what an argument points to"""
        named = self.reader.data_at(address, module)
        if named:
            return f"{named[0]} ({address:08x})"
        for i, a in enumerate(arguments):
            if a >> 21 == 0x400 and 0 <= address - a < 0x400:
                return f"a{i}[{address - a:X}] ({address:08x})"
        near = [d for d in self.symbols.data.values() if 0 <= address - (d.key & MASK) < 0x1000]
        if near:
            d = max(near, key=lambda d: d.key & MASK)
            offset = address - (d.key & MASK)
            return f"{d.name}{f' + {offset:X}h' if offset else ''} ({address:08x})"
        return f"{address:08x}"

    def explain(self, lines: list[list[str]], module: int, verbose: bool) -> list[str]:
        """the lines D, X, I, M, P of a function's failures"""
        out, failure, shown = [], [], 0
        for line in lines:
            if line[0] in "DX":
                failure.append(line)
                continue
            if line[0] == "I":
                shown += 1
                arguments = [int(x, 16) for x in line[3:7]]
                if shown > 3 and not verbose:
                    failure = []
                    continue
                out.append(f"    call {int(line[1]) + 1}, frame {line[2]}, with {' '.join(line[3:7])}:")
                for d in failure:
                    out.append(f"      {self.difference(d, arguments, module)}")
                failure = []
            elif line[0] == "M" and (shown <= 3 or verbose):
                at, value = int(line[2], 16), int(line[5], 16)
                what = f"a{at - ARGUMENT - 4}" if ARGUMENT <= at < RESULT else f"the result of native call {at - RESULT + 1}" \
                    if at >= RESULT and at < 0x4000000 else self.place(at + int(line[4]), arguments, module)
                when = f", from native call {line[1]} on" if line[1] != "0" and at >= 0x4000000 else ""
                size = {"1": "byte ", "2": "halfword "}.get(line[3], "")
                out.append(f"      changed for this trial: {size}{what} is {value:x}{when}")
            elif line[0] == "P" and (shown <= 3 or verbose):
                steps = line[1:]
                out.append("      the original went " + " ".join(s[-5:] for s in steps[:40]) + (" ..." if len(steps) > 40 else ""))
        for d in failure:
            out.append(f"      {self.difference(d, [], module)}")
        return out

    def difference(self, line: list[str], arguments: list[int], module: int) -> str:
        bound = int(line[3])
        when = f"by native call {bound + 1}: "
        if line[0] == "X":
            return f"{when}ours: {' '.join(line[4:])}"
        what, place, theirs, mine = line[4], int(line[5], 16), int(line[6], 16), int(line[7], 16)
        values = f"{theirs:x} in the original, {mine:x} in ours"
        if what == "memory":
            return f"{when}{self.place(place, arguments, module)}: {values}"
        if what == "untouched":
            return f"{when}{self.place(place, arguments, module)}: the original leaves {theirs:x} there, ours writes {mine:x}"
        if what == "call":
            return f"call {bound + 1}: {self.bound(theirs)} in the original, {self.bound(mine)} in ours"
        if what == "argument":
            return f"call {bound + 1}, argument {place}: {values}"
        if what == "argument-to":
            return f"call {bound + 1}, what argument {place >> 16} points to, at {place & 0xFFFF:X}h: {values}"
        if what == "result":
            return f"result: {values}"
        return f"{when}GTE {'control' if what == 'control' else 'data'} {(GTE_CTRL if what == 'control' else GTE_DATA)[place]}: {values}"

    def outcomes(self, text: str, verbose: bool) -> dict[int, Outcome]:
        found: dict[int, Outcome] = {}
        sense = ""
        pending: list[list[str]] = []
        for line in (line.split() for line in text.splitlines()):
            if not line:
                continue
            if line[0] == "N":
                found[self.watch.functions[int(line[1])]] = Outcome(text=["    it is not in C"])
            elif line[0] == "F":
                key = self.watch.functions[int(line[1])]
                o = Outcome(int(line[2]), int(line[3]), int(line[4]), int(line[7]))
                o.captured = any(d[0] in "DX" and d[2] == "0" and int(d[1]) < o.calls for d in pending)
                o.text = self.explain(pending, key >> 32, verbose)
                if sense:
                    o.text.append(f"    no call that was made up made sense to the original; the last one ended with {sense}")
                    sense = ""
                found[key], pending = o, []
                last = o
            elif line[0] == "L":
                last.leftovers = tuple(int(x, 16) for x in line[2:])
            elif line[0] == "C":
                last.covered = tuple(int(x, 16) for x in line[2:])
            elif line[0] == "J":
                last.joined, last.by_chance = int(line[2]), int(line[3])
            elif line[0] == "W":
                sense = " ".join(line[2:])
            elif line[0] in "DXIMP":
                pending.append(line)
        return found


class Wishes:
    """What --with says, in names of the headers, as addresses for check.c"""

    def __init__(self, symbols: glue.Symbols, keys: list[int]):
        self.symbols, self.arguments = symbols, {f"a{i}": (i, "") for i in range(4)}
        for key in keys:
            for i, p in enumerate(symbols.functions[key].parameters[:4]) if key in symbols.functions else ():
                kind = p.pointee.removeprefix("const ") if p.pointer else p.type
                if self.arguments.setdefault(p.name, (i, kind))[0] != i:
                    self.arguments[p.name] = (-1, "")
                elif not self.arguments[f"a{i}"][1]:
                    self.arguments[f"a{i}"] = i, kind

    def fail(self, text: str, why: str):
        raise SystemExit(f"--with {text}: {why}")

    def place(self, text: str, whole: str) -> tuple[str, str]:
        """(where something is, its type) of `g_player->target`, `a0->tracks[1].speed` or `character->mind`"""
        m = re.match(r"(\w+)", text) or self.fail(whole, f"cannot read `{text}`")
        name, rest = m[1], text[m.end():]
        if name in self.symbols.data_by_name:
            d = self.symbols.data_by_name[name]
            at, kind, counts = f"{d.key & MASK:x}", d.type, re.findall(r"\[(\w+)\]", d.dimensions)
        elif name in self.arguments and rest.startswith("->") and self.arguments[name][0] >= 0:
            number, kind = self.arguments[name]
            at, counts, rest = f"a{number}", [], "." + rest[2:]
        elif re.fullmatch(r"0x[0-9a-fA-F]+", name):
            at, kind, counts = name[2:], "uint32_t", []
        else:
            self.fail(whole, f"no data and no argument is called {name}")
        while rest:
            step = re.match(r"->(\w+)|\.(\w+)|\[(\w+)\]", rest) or self.fail(whole, f"cannot read `{rest}`")
            rest = rest[step.end():]
            if step[3]:
                size = self.symbols.bytes_of(kind)
                for c in counts[1:]:
                    size *= int(c, 0)
                at, counts = f"{at}+{int(step[3], 0) * size:x}", counts[1:]
                continue
            if step[1]:
                lent = re.fullmatch(r"REF\((.*)\)", kind) or self.fail(whole, f"`{kind}` leads nowhere that is known")
                at, kind = f"[{at}]", lent[1].removeprefix("const ")
            fields = self.symbols.structs.get(kind.removeprefix("struct "), {})
            offset, field = next(((o, f) for o, f in sorted(fields.items()) if f[1] == (step[1] or step[2])), (0, None))
            if not field:
                self.fail(whole, f"`{kind}` has no {step[1] or step[2]}")
            at, kind, counts = f"{at}+{offset:x}", field[0], re.findall(r"\[(\w+)\]", field[2])
        return at, kind

    def value(self, text: str, whole: str) -> str:
        text = text.strip()
        if re.fullmatch(r"-?(0x[0-9a-fA-F]+|\d+)", text):
            return f"{int(text, 0) & MASK:x}"
        if text in self.symbols.by_name:
            return f"{self.symbols.by_name[text] & MASK:x}"
        if text.startswith("&"):
            return self.place(text[1:], whole)[0]
        return self.arguments[text][0] >= 0 and f"a{self.arguments[text][0]}" if text in self.arguments else \
            f"[{self.place(text, whole)[0]}]"

    def read(self, text: str) -> str:
        m = re.fullmatch(r"\s*(\S+?)\s*(\|=|&=|=)\s*(.+)", text) or self.fail(text, "say PLACE=VALUE, PLACE|=VALUE or PLACE&=VALUE")
        if m[1] in self.arguments and self.arguments[m[1]][0] >= 0:
            return f"@a{self.arguments[m[1]][0]}={self.value(m[3], text)}"
        at, kind = self.place(m[1], text)
        size = self.symbols.bytes_of(kind)
        return f"{at}{f':{size}' if size in (1, 2) else ''}{m[2]}{self.value(m[3], text)}"


def run(checker: Path, calls: Path, numbers: list[int], trials: int, seed: int, wishes: list[str] = (), usual: list[str] = (),
        only_captured: bool = False) -> str:
    result = subprocess.run([str(checker), "-n", str(trials), "-s", str(seed), *(x for w in wishes for x in ("-w", w)),
                             *(x for w in usual for x in ("-u", w)), "-o", str(int(only_captured)), str(calls), *map(str, numbers)],
                            capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f"the checker ended with {result.returncode}: {result.stderr[-1000:]}\n{result.stdout[-1000:]}")
    return result.stdout


def calls_of(watch, name: str, frames: str, out: Path) -> Path:
    """every call in these frames of a recorded run that is played as `runs` does"""
    arguments = next((a for n, a in watch.program.edition.runs() if n == name), None)
    if arguments is None or not re.fullmatch(r"\d+-\d+", frames):
        raise SystemExit(f"no recorded run is called {name}" if arguments is None else f"{frames}: expected FIRST-LAST")
    done = subprocess.run([str(watch.capturer(free=True)), *arguments, "--report", f"{out}.report"], capture_output=True, text=True,
                          env={**os.environ, "PORT_CAPTURE": str(out), "PORT_CAPTURE_FRAMES": frames})
    if done.returncode not in range(8):
        raise SystemExit(f"{name}: the run ended with {done.returncode}\n{done.stderr[-2000:]}")
    return out


def check(game, edition, argv) -> int:
    parser = argparse.ArgumentParser(prog=f"{game.script} check")
    parser.add_argument("--edition")
    parser.add_argument("-n", "--trials", type=int, default=600, help="trials for each function (default 600)")
    parser.add_argument("-s", "--seed", type=int, default=1)
    parser.add_argument("-w", "--with", dest="wishes", action="append", default=[], metavar="PLACE=VALUE",
                        help="set this before each call, for a state that no recorded run was in: g_player->in_kombo=1, a0->health=0, "
                             "character->target=g_player->object. PLACE|=VALUE and PLACE&=VALUE too; may be given several times")
    parser.add_argument("--run", help="compare every call in some --frames of this recorded run as `runs` plays it, and nothing else: "
                                      "to find the function that makes a whole run differ")
    parser.add_argument("--frames", metavar="FIRST-LAST")
    parser.add_argument("-v", "--verbose", action="store_true", help="every failure, not only the first three of a function")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    parser.add_argument("what", nargs="*", help="functions, or files of the port; all that is in C if there are none")
    args = parser.parse_args(argv)
    from . import read
    watch = build.watch(game, edition)
    program = watch.program
    reader = read.Reader(program, watch.flow)
    symbols, folder = reader.symbols, folder_of(game, edition)
    glue.write(program, symbols, folder)
    checker = watch.checker(folder, game.root / game.port)
    if args.run:
        calls, args.trials = calls_of(watch, args.run, args.frames or parser.error("--run needs --frames"), folder / "calls-of-run"), 0
    else:
        calls = game.work / edition.name / "calls-kept"
    if not calls.with_name(f"{calls.name}.calls").is_file():
        raise SystemExit(f"no captured calls of {edition.name} yet: run `{game.script} capture` first")
    keys = []
    for text in args.what:
        if text.endswith(".c"):
            name = Path(text).name
            keys += [k for k, f in symbols.functions.items() if f.name in symbols.defined and symbols.defined[f.name][0].name == name]
        else:
            keys += read.select(program, symbols, text)
    keys = [k for k in dict.fromkeys(keys or sorted(symbols.ported)) if k in watch.number]
    if not keys:
        print("nothing to compare: no such function of the game's own is in C")
        return 1
    report, outcomes = Report(watch, symbols, reader), {k: Outcome() for k in keys}
    wishes = [Wishes(symbols, keys).read(text) for text in args.wishes]
    usual = [Wishes(symbols, []).read(text) for text in edition.usual]
    plain = [k for k in keys if wishes or symbols.functions[k].name not in symbols.only_in_states]
    own = [k for k in plain if symbols.functions[k].name in symbols.only_captured]
    plain = [k for k in plain if k not in own]
    parts = [(own, True), *((plain[i::args.jobs * 4], False) for i in range(args.jobs * 4))]
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for text in pool.map(lambda part: run(checker, calls, [watch.number[k] for k in part[0]], args.trials, args.seed, wishes, usual, part[1])
                             if part[0] else "", parts):
            outcomes |= report.outcomes(text, args.verbose)
        if not wishes and not args.run:             # what the port's CHECK_WITH and CHECK_ONLY_WITH lines ask for
            states = [(k, state) for k in keys for state in symbols.states.get(symbols.functions[k].name, ())]
            texts = pool.map(lambda one: run(checker, calls, [watch.number[one[0]]], args.trials, args.seed,
                                             [Wishes(symbols, [one[0]]).read(text) for text in one[1]], usual), states)
            for (key, state), text in zip(states, texts):
                outcomes[key].add(report.outcomes(text, args.verbose)[key], state)
    if args.run:
        keys = [k for k in keys if outcomes[k].compared]
        print(f"{args.run}, frames {args.frames}: {sum(outcomes[k].same_calls for k in keys)} calls of {len(keys)} functions are the same")
        bad = [k for k in keys if outcomes[k].differences]
        for key in bad:
            print(f"{reader.called(key)}  {program.show(key)}: DIFFERENT")
            print("\n".join(outcomes[key].text))
        if len(bad) > 1:
            print("One of them may only differ because of another one that it calls.")
        for key in keys:
            if outcomes[key].leftovers:
                print(f"{reader.called(key)}  {program.show(key)} leaves something that the original only has from leftovers: "
                      + ", ".join(report.place(a, [], key >> 32) for a in sorted(outcomes[key].leftovers)))
        return 1 if bad else 0
    note = folder / "checked.json"
    known = json.loads(note.read_text(encoding="utf-8")) if note.is_file() else {}
    bad = made_up = unproven = 0
    for key in keys:
        o = outcomes[key]
        blocks = set(program.blocks(key))
        seen = {b for b in blocks if b & 0x1FFFFF in set(o.covered)}
        before = known.get(program.show(key), {}) if wishes else {}             # one state shows this, another one that
        known[program.show(key)] = {"same": not o.differences and o.compared > 0, "compared": o.compared, "calls": o.calls,
                                    "missing": sorted((blocks - seen) & set(before.get("missing", blocks)))}
        said = f"{o.compared} comparisons, {o.same_calls} of them captured calls; {len(seen)} of {len(blocks)} blocks"
        if o.joined:
            said += f"; {o.joined} left out in which one thing stood in for two"
        if o.by_chance:
            said += f"; {o.by_chance} left out in which the original's way depends on leftovers"
        if o.differences or not o.compared:
            bad += 1
            made_up += o.differences > 0 and not (o.captured and not wishes)
            how = "NOT COMPARED" if not o.differences else "DIFFERENT" if o.captured and not wishes else "DIFFERENT in calls that are made up"
            print(f"{reader.called(key)}  {program.show(key)}: {how}; {said}")
            print("\n".join(o.text))
        elif len(seen) < len(blocks) or len(keys) < 40 or o.leftovers:
            print(f"{reader.called(key)}  {program.show(key)}: the same; {said}")
        if o.leftovers:
            print("    not compared, since the original only has them from leftovers on the stack or in registers: "
                  + ", ".join(report.place(a, [], key >> 32) for a in sorted(o.leftovers)))
        unproven += len(seen) < len(blocks)
    note.write_text(json.dumps(known, indent=1, sort_keys=True), encoding="utf-8")
    returns = {k: f.returns for k, f in symbols.functions.items()}
    for key in keys:                                                        # a result that the headers do not know of?
        readers = [k for k in watch.flow.readers.get(key, ()) if returns.get(k, "void") != "void"] if returns[key] == "void" else []
        if readers:
            print(f"{reader.called(key)} is void in its header, but {', '.join(reader.called(k) for k in readers)} "
                  "goes on with what it leaves in v0")
    print(f"{len(keys) - bad} of {len(keys)} functions do the same as the original; "
          + (f"{made_up} differ only in calls that are made up; " if made_up else "")
          + f"{unproven} have parts that no comparison went through (`read --missing` shows them)")
    return 1 if bad else 0


def coverage(game, edition, argv) -> int:
    from .program import Program
    parser = argparse.ArgumentParser(prog=f"{game.script} coverage")
    parser.add_argument("--edition")
    parser.add_argument("--files", action="store_true", help="by file of the port")
    args = parser.parse_args(argv)
    program = Program(game, edition)
    symbols = glue.Symbols(game, edition)
    own = [k for k in program.own if k not in edition.switches]
    ported = [k for k in own if k in symbols.ported]
    gone = [k for k in own if k in symbols.gone]
    own = [k for k in own if k not in symbols.gone]
    size = sum(program.size(k) for k in own)
    done = sum(program.size(k) for k in ported)
    print(f"{edition.name}: {len(ported)} of {len(own)} functions of the game's own are in C "
          f"({len(ported) / len(own):.1%}), {done / size:.1%} of its {size} instructions"
          + (f"; {len(gone)} more have nothing left to do" if gone else ""))
    calls = {to for k in program.own if k not in symbols.gone for to in program.calls(k)}
    libraries = [k for k in program.replaced if k in calls]
    if libraries:
        print(f"{edition.name}: {sum(k in symbols.ported or k in symbols.host for k in libraries)} of {len(libraries)} library "
              "functions that the game calls are in C; all others are native")
    if args.files:
        by = collections.Counter(symbols.defined[symbols.functions[k].name][0].name for k in ported)
        for name, n in sorted(by.items()):
            print(f"  {n:5} {name}")
    return 0


def main(game, command, argv):
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--edition")
    edition = game.edition(parser.parse_known_args(argv)[0].edition)
    return {"check": check, "coverage": coverage}[command](game, edition, argv)
