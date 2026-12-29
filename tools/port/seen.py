"""Says what runs of a game are good for: which of its functions, and which parts of them, they go through (seen.c). `check`
can only compare what some run has been through, or what it makes up itself.

    seen                            plays the recorded runs that were not played yet, and sums up
    seen --missing LOW-HIGH ...     functions that no recorded run calls, with who would call them
    seen --try -- ARGUMENTS         plays something else, and says what it reaches that no recorded run does; ARGUMENTS are
                                    those of the headless runner without the files: --input FILE --option NAME=VALUE --frames N

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import os
import subprocess
import tempfile
import time
from pathlib import Path

from . import build, glue

Marks = dict[int, set[int]]                         # {function: the parts of it that were gone through, by their address}


def play(program: Path, arguments: list[str], out: Path) -> str:
    """the run's last words, if it did not end well"""
    with tempfile.TemporaryDirectory(dir=out.parent) as scratch:
        note, log = Path(scratch) / "seen", Path(scratch) / "log"
        with open(log, "w", encoding="utf-8") as f:
            code = subprocess.run([str(program), *arguments, "--report", str(Path(scratch) / "report")], stdout=f, stderr=f,
                                  env={**os.environ, "PORT_SEEN": str(note)}).returncode
        if not note.is_file():
            raise SystemExit(f"{out.name}: the run ended with {code}\n{log.read_text(encoding='utf-8')[-2000:]}")
        os.replace(note, out)
        return "" if code in range(8) else f"it ended with {code}: {log.read_text(encoding='utf-8')[-300:].strip()}"


def marks(watch, path: Path) -> Marks:
    found = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        number, _, *parts = line.split()
        key = watch.functions[int(number)]
        found[key] = {int(p, 16) for p in parts} & set(watch.program.blocks(key))
    return found


def total(found: Marks) -> int:
    return sum(map(len, found.values()))


def main(game, command, argv):
    parser = argparse.ArgumentParser(prog=f"{game.script} {command}")
    parser.add_argument("--edition")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    parser.add_argument("--missing", nargs="*", metavar="LOW-HIGH", help="list the functions that no recorded run calls")
    parser.add_argument("--try", dest="attempt", action="store_true", help="play what is given behind --")
    parser.add_argument("arguments", nargs="*")
    args = parser.parse_args(argv)
    edition = game.edition(args.edition)
    watch, symbols = build.watch(game, edition), glue.Symbols(game, edition)
    program = watch.seer()
    folder = watch.programs / "seen"
    folder.mkdir(parents=True, exist_ok=True)
    runs = edition.runs()

    def place(name: str, arguments: list[str]) -> Path:
        # By what is played: a run that was changed is played again.
        parts = [Path(a).read_bytes() if i and arguments[i - 1] == "--input" else a.encode() for i, a in enumerate(arguments)]
        return folder / f"{name}-{hashlib.sha256(bytes(1).join(parts)).hexdigest()[:10]}"

    def one(case):
        name, arguments = case
        out = place(name, arguments)
        if not out.is_file():
            began = time.time()
            said = play(program, arguments, out)
            print(f"{name}: {len(marks(watch, out))} functions ({time.time() - began:.0f} s) {said}", flush=True)
        return marks(watch, out)
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        each = list(pool.map(one, runs))
    every: Marks = {}
    for found in each:
        for key, parts in found.items():
            every.setdefault(key, set()).update(parts)
    own = watch.functions
    parts = sum(len(watch.program.blocks(k)) for k in own)
    summary = f"{len(every)} of {len(own)} functions are called in the {len(runs)} recorded runs, with {total(every)} of {parts} parts"
    called = lambda key: symbols.functions[key].name if key in symbols.functions else watch.program.symbol(key)      # noqa: E731
    if args.missing is not None:
        from . import read
        keys = {k for text in args.missing for k in read.select(watch.program, symbols, text)} if args.missing else set(own)
        for key in own:
            if key in keys and key not in every:
                callers = watch.program.callers.get(key, [])
                who = ", ".join(called(c) + ("" if c in every else " (never called itself)") for c in callers[:5])
                print(f"{watch.program.show(key)}  {called(key)}  {watch.program.size(key)} instructions; "
                      + (f"called by {who}{' ...' if len(callers) > 5 else ''}" if callers else "no direct caller")
                      + ("; its address is taken" if key in watch.program.pointed_at else ""))
    print(summary)
    if args.attempt:
        base = runs[0][1]                           # the files and settings of any run, without what is special to it
        keep, skip = [base[0]], 0
        for i, a in enumerate(base[1:], 1):
            if skip:
                skip -= 1
            elif a in ("--input", "--option", "--poke", "--frames"):
                skip = 1
            else:
                keep.append(a)
        out = folder / "attempt"
        began = time.time()
        said = play(program, [*keep, *args.arguments], out)
        found = marks(watch, out)
        fresh = [k for k in found if k not in every]
        more = sum(len(p - every.get(k, set())) for k, p in found.items())
        print(f"this one ({time.time() - began:.0f} s): {len(found)} functions; {len(fresh)} functions and {more} parts that no "
              f"recorded run reaches{'; ' + said if said else ''}")
        for key in sorted(fresh):
            print(f"  {watch.program.show(key)}  {called(key)}")
    return 0
