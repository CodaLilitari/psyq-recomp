"""Plays recorded runs with the port's C and without it, and compares all that the game does to the outside (follow.c).

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import argparse
import array
import concurrent.futures
import difflib
import hashlib
import os
import re
import shutil
import subprocess
import time
import tempfile
import wave
from collections.abc import Callable
from pathlib import Path

from . import build, glue
from .check import folder_of
from .program import MASK, Program

GAME, CALLBACK = 0, 1
WHERE = {GAME: "the game", CALLBACK: "a callback or an interrupt"}
WORDS = 4                                                                   # of a note without `where`
MOTORS = 0xFFFF0000                                                         # what a note is of that is no call (follow.c)


def notes(path: Path) -> dict[int, array.array]:
    """{where: what, frame, hash and number of each note}"""
    words = array.array("I")
    with open(path, "rb") as f:
        words.frombytes(f.read(path.stat().st_size // (4 + 4 * WORDS) * (4 + 4 * WORDS)))
    where, streams = words[0::1 + WORDS], {k: array.array("I") for k in WHERE}
    if set(where) <= set(WHERE):
        for i, k in enumerate(where):
            at = i * (1 + WORDS) + 1
            streams[k].extend(words[at:at + WORDS])
        return streams
    raise SystemExit(f"{path}: damaged")


def said_of(program: Path, arguments: list[str], out: Path, wanted: dict[str, str], name: Callable[[str], str]) -> list[tuple[int, str]]:
    """Of some calls in a run: which native function it is, who makes the call, with what, and what is there where its pointers
    lead."""
    said = subprocess.run([str(program), *arguments], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                          env={**os.environ, "PORT_FOLLOW": str(out) + ".again", **wanted}).stderr
    Path(str(out) + ".again").unlink(missing_ok=True)
    calls = [(m, re.findall(r"\((\w*)\+(0x[0-9a-f]+)\)", m[3])) for m in re.finditer(r"^AT (\w+)((?: \w+)*)\n((?:(?!AT ).*\n?)*)", said, re.M)]
    tool, unnamed = shutil.which("addr2line"), sorted({at for _, places in calls for known, at in places if not known})
    found = subprocess.run([tool, "-f", "-e", str(program), *unnamed], capture_output=True, text=True).stdout.splitlines()[::2] if tool else []
    lines, told = dict(zip(unnamed, found)), []
    for m, places in calls:
        way = [n for n in map(name, (known or lines.get(at, "") for known, at in places)) if n]
        what = "".join(f"\n      argument {n}: {text}" for n, text in re.findall(r"^GIVEN (\d+) (.*)", m[3], re.M))
        told.append((int(m[1], 16), f"{' < '.join(dict.fromkeys(way)) or 'somebody'}, with{m[2]}{what}"))
    return told


def who(program: Path, arguments: list[str], out: Path, where: int, number: int, name: Callable[[str], str]) -> str:
    told = said_of(program, arguments, out, {"PORT_FOLLOW_AT": f"{where}:{number}"}, name)
    return told[0][1] if told else "nobody knows"


def side_by_side(programs: tuple[Path, Path], arguments: list[str], out: Path, frame: int, show, name) -> str:
    """every call of one frame, in the original and in ours"""
    both = [[f"{show(what)}: {text}" for what, text in said_of(p, arguments, out, {"PORT_FOLLOW_FRAME": str(frame)}, name)] for p in programs]
    plain = [[re.sub(r", with .*", "", line, flags=re.S) for line in lines] for lines in both]
    text = []
    for tag, a, b, c, d in difflib.SequenceMatcher(None, *plain, autojunk=False).get_opcodes():
        text += [f"          {line}" for line in both[0][a:b]] if tag == "equal" else \
            [f"original  {line}" for line in both[0][a:b]] + [f"ours      {line}" for line in both[1][c:d]]
    return "\n".join(text)


def play(program: Path, arguments: list[str], out: Path) -> None:
    part = out.with_name(out.name + ".part")
    log = out.with_name(out.name + ".log")
    with open(log, "w", encoding="utf-8") as f:
        code = subprocess.run([str(program), *arguments, "--report", str(out) + ".report"], stdout=f, stderr=f,
                              env={**os.environ, "PORT_FOLLOW": str(part)}).returncode
    if code not in range(8) or not part.is_file():
        raise SystemExit(f"{out.name}: the run ended with {code}\n{log.read_text(encoding='utf-8')[-2000:]}")
    os.replace(part, out)


def play_and_listen(program: Path, arguments: list[str], out: Path) -> tuple[str, int]:
    """Hash the complete recording, including the format. Leave no game audio behind."""
    with tempfile.TemporaryDirectory(dir=out.parent) as scratch:
        wav = Path(scratch) / "mix.wav"
        # Some arguments prepare clean media on iteration (e.g. a blank card).
        play(program, [*arguments, "--sound", str(wav)], out)
        try:
            with wave.open(str(wav), "rb") as recording:
                frames = recording.getnframes()
                if not frames:
                    raise ValueError("empty audio")
            digest = hashlib.sha256()
            with wav.open("rb") as f:
                for block in iter(lambda: f.read(1 << 18), b""):
                    digest.update(block)
            return digest.hexdigest(), frames
        except (OSError, ValueError, EOFError, wave.Error) as exc:
            raise SystemExit(f"{out.name}: cannot verify mixer output: {exc}") from None


def first_difference(a: array.array, b: array.array) -> int | None:
    """the first note that is not the same, by its number"""
    low, high = 0, min(len(a), len(b)) // WORDS
    if a[:WORDS * high] == b[:WORDS * high]:
        return None if len(a) == len(b) else high
    while low + 1 < high:
        middle = (low + high) // 2
        low, high = (middle, high) if a[WORDS * low:WORDS * middle] == b[WORDS * low:WORDS * middle] else (low, middle)
    return low


def compare(name: str, original: Path, ours: Path, show, ask) -> tuple[bool, list[str]]:
    a, b, text, worst = notes(original), notes(ours), [], None
    for where, title in WHERE.items():
        at = first_difference(a[where], b[where])
        if at is None:
            continue
        x, y = (z[where][WORDS * at:WORDS * (at + 1)] for z in (a, b))
        frame = min([z[1] for z in (x, y) if z], default=0)
        worst = frame if worst is None else min(worst, frame)
        say = lambda z: f"{show(z[0])} in frame {z[1]}" if z else "nothing more"           # noqa: E731
        text.append(f"  {title}: native call {at + 1} is {say(x)} in the original, {say(y)} in ours")
        if x and y and x[:2] == y[:2]:
            more = (y[3] - x[3] + 0x80000000 & MASK) - 0x80000000
            text[-1] += f"; the one before it comes {abs(more)} times {'more' if more > 0 else 'less'} often there" if more else \
                "; it is given something else"
        text += [f"    {title}: {ask(which, where, at)}" for title, which, z in (("the original", 0, x), ("ours", 1, y)) if z]
    counts = f"{len(a[GAME]) // WORDS} native calls, {len(a[CALLBACK]) // WORDS} in callbacks"
    if worst is None:
        return True, [f"{name}: the same; {counts}"]
    return False, [f"{name}: DIFFERENT from frame {worst} on; {counts}", *text]


def main(game, command, argv):
    parser = argparse.ArgumentParser(prog=f"{game.script} {command}")
    parser.add_argument("--edition")
    parser.add_argument("--sound", action="store_true",
                        help="play both runs afresh and compare every byte of the mixed WAV as well")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    parser.add_argument("--frame", type=int, help="show every native call of this frame, in the original and in ours")
    parser.add_argument("what", nargs="*", help="recorded runs; all if there are none")
    args = parser.parse_args(argv)
    if args.frame is not None and args.sound:
        parser.error("--sound compares whole runs and cannot be used with --frame")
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
        if address == MOTORS:
            return "a change of the controllers' motors"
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

    if args.frame is not None:
        for name, arguments in cases:
            print(f"{name}, frame {args.frame}\n{side_by_side((original, ours), arguments, mine / name, args.frame, show, called)}")
        return 0

    def one(case):
        name, arguments = case
        began, reference = time.time(), kept / f"{name}-{stamp}"
        if args.sound:
            # The regular reference may be cached without audio, or made with
            # different user assets. A sound check depends on these too.
            reference = mine / (name + "-reference")
            before = play_and_listen(original, arguments, reference)
            after = play_and_listen(ours, arguments, mine / name)
        else:
            if not reference.is_file():
                play(original, arguments, reference)
            play(ours, arguments, mine / name)
        good, text = compare(name, reference, mine / name, show,
                             lambda which, where, number: who((original, ours)[which], arguments, mine / name, where, number, called))
        if args.sound:
            if before != after:
                good = False
                text.append(f"{name}: DIFFERENT sound, {before[1]} vs {after[1]} sample frames, {before[0]} vs {after[0]}")
            else:
                text.append(f"{name}: identical sound, {before[1]} sample frames, sha256 {before[0]}")
        print("\n".join(text) + f" ({time.time() - began:.0f} s)", flush=True)
        return good
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        good = sum(pool.map(one, cases))
    print(f"{good} of {len(cases)} runs are the same")
    return 0 if good == len(cases) else 1


__all__ = ["main", "Program"]
