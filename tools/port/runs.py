"""Plays recorded runs with the port's C and without it, and compares all that the game does to the outside (follow.c).

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import argparse
import array
import concurrent.futures
import hashlib
import os
import re
import shutil
import subprocess
import time
from collections.abc import Callable
from pathlib import Path

from . import build, glue
from .check import folder_of
from .program import MASK, Program

GAME, CALLBACK = 0, 1
WHERE = {GAME: "the game", CALLBACK: "a callback or an interrupt"}


def notes(path: Path) -> dict[int, array.array]:
    """{where: what, frame and hash of each note}"""
    words = array.array("I")
    with open(path, "rb") as f:
        words.frombytes(f.read(path.stat().st_size // 16 * 16))
    where, streams = words[0::4], {k: array.array("I") for k in WHERE}
    if set(where) <= set(WHERE):
        what, frame, value = words[1::4], words[2::4], words[3::4]
        for k, stream in streams.items():
            for i in (i for i, w in enumerate(where) if w == k):
                stream.extend((what[i], frame[i], value[i]))
        return streams
    raise SystemExit(f"{path}: damaged")


def who(program: Path, arguments: list[str], out: Path, where: int, number: int, name: Callable[[str], str]) -> str:
    """who makes that call in a run, and with what"""
    said = subprocess.run([str(program), *arguments], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                          env={**os.environ, "PORT_FOLLOW": str(out) + ".again", "PORT_FOLLOW_AT": f"{where}:{number}"}).stderr
    Path(str(out) + ".again").unlink(missing_ok=True)
    m = re.search(r"^AT \w+((?: \w+)*)\n((?:.*\n?)*)", said, re.M)
    if not m:
        return "nobody knows"
    places = re.findall(r"\((\w*)\+(0x[0-9a-f]+)\)", m[2])
    tool, unnamed = shutil.which("addr2line"), [at for known, at in places if not known]
    found = subprocess.run([tool, "-f", "-e", str(program), *unnamed], capture_output=True, text=True).stdout.splitlines()[::2] if tool else []
    lines = iter(found)
    way = [n for n in map(name, (known or next(lines, "") for known, _ in places)) if n]
    return f"{' < '.join(dict.fromkeys(way)) or 'somebody'}, with{m[1]}"


def play(program: Path, arguments: list[str], out: Path) -> None:
    part = out.with_name(out.name + ".part")
    log = out.with_name(out.name + ".log")
    with open(log, "w", encoding="utf-8") as f:
        code = subprocess.run([str(program), *arguments, "--report", str(out) + ".report"], stdout=f, stderr=f,
                              env={**os.environ, "PORT_FOLLOW": str(part)}).returncode
    if code not in range(8) or not part.is_file():
        raise SystemExit(f"{out.name}: the run ended with {code}\n{log.read_text(encoding='utf-8')[-2000:]}")
    os.replace(part, out)


def first_difference(a: array.array, b: array.array) -> int | None:
    """the first note that is not the same, by its number"""
    low, high = 0, min(len(a), len(b)) // 3
    if a[:3 * high] == b[:3 * high]:
        return None if len(a) == len(b) else high
    while low + 1 < high:
        middle = (low + high) // 2
        low, high = (middle, high) if a[3 * low:3 * middle] == b[3 * low:3 * middle] else (low, middle)
    return low


def compare(name: str, original: Path, ours: Path, show, ask) -> tuple[bool, list[str]]:
    a, b, text, worst = notes(original), notes(ours), [], None
    for where, title in WHERE.items():
        at = first_difference(a[where], b[where])
        if at is None:
            continue
        x, y = a[where][3 * at:3 * at + 3], b[where][3 * at:3 * at + 3]
        frame = min([z[1] for z in (x, y) if z], default=0)
        worst = frame if worst is None else min(worst, frame)
        say = lambda z: f"{show(z[0])} in frame {z[1]}" if z else "nothing more"           # noqa: E731
        same = x and y and x[0] == y[0] and x[1] == y[1]
        text.append(f"  {title}: native call {at + 1} is {say(x)} in the original, {say(y)} in ours"
                    + ("; it is given something else" if same else ""))
        text += [f"    {title}: {ask(which, where, at)}" for title, which, z in (("the original", 0, x), ("ours", 1, y)) if z]
    counts = f"{len(a[GAME]) // 3} native calls, {len(a[CALLBACK]) // 3} in callbacks"
    if worst is None:
        return True, [f"{name}: the same; {counts}"]
    return False, [f"{name}: DIFFERENT from frame {worst} on; {counts}", *text]


def main(game, command, argv):
    parser = argparse.ArgumentParser(prog=f"{game.script} {command}")
    parser.add_argument("--edition")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    parser.add_argument("what", nargs="*", help="recorded runs; all if there are none")
    args = parser.parse_args(argv)
    edition = game.edition(args.edition)
    watch = build.watch(game, edition)
    symbols = glue.Symbols(game, edition)
    cases = [r for r in edition.runs() if not args.what or r[0] in args.what]
    if args.what and len(cases) != len(set(args.what)):
        raise SystemExit(f"recorded runs: {' '.join(name for name, _ in edition.runs())}")
    mine = folder_of(game, edition) / "follow"
    ours = watch.follower(symbols, game.root / game.port, mine)
    # The original's notes hold for as long as nothing changes that they depend on.
    kept = watch.programs / "follow"
    original = watch.follower(symbols, None, kept)
    stamp = hashlib.sha256(original.read_bytes()).hexdigest()[:10]

    def show(address: int) -> str:
        if address < 0x1000000:
            return f"BIOS function {address >> 8:X}:{address & 0xFF:02X}"
        key = next((k for k in watch.natives if k & MASK == address), address)
        return symbols.functions[key].name if key in symbols.functions else f"{address:08x}"

    def called(text: str) -> str:
        """a function of the program that ran, by its name in the game, or nothing for the tools' own"""
        m = re.search(r"([0-9a-fA-F]{8})$", text)
        key = next((k for k in watch.functions if m and k & MASK == int(m[1], 16)), None)
        if key is not None:
            return symbols.functions[key].name if key in symbols.functions else text
        return text if text in symbols.by_name or text in symbols.defined else ""

    def one(case):
        name, arguments = case
        began, reference = time.time(), kept / f"{name}-{stamp}"
        if not reference.is_file():
            play(original, arguments, reference)
        play(ours, arguments, mine / name)
        good, text = compare(name, reference, mine / name, show,
                             lambda which, where, number: who((original, ours)[which], arguments, mine / name, where, number, called))
        print("\n".join(text) + f" ({time.time() - began:.0f} s)", flush=True)
        return good
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        good = sum(pool.map(one, cases))
    print(f"{good} of {len(cases)} runs are the same")
    return 0 if good == len(cases) else 1


__all__ = ["main", "Program"]
