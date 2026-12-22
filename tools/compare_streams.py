#!/usr/bin/env python3
"""Play made-up movies to a game's own streaming library and to its native replacement, and compare.

    python -B tools/compare_streams.py --exe GAME.EXE --config game.json --src src --script names.txt

compare_calls.py with the calls made up. Each movie is a small disc image of its own: frames of a few
sectors, some of them with a sector missing, out of turn or numbered from the start again. The player
gives the library a ring and limits, takes and returns frames when it likes, and now and then sets
other limits or clears the ring. After every vertical blank the whole ring has to be the same on both
sides, and so do the answers and the callbacks. The names file names the library's functions, as for
compare_calls.py. A number gives the same movie everywhere: --first 1234 --count 1 repeats one. The
exit status is 0 when nothing differed.

The ring is at 0x80100000. If the game's own variables are there, name 28 KB that are free in the names
file: let Ring 0x80140000.

Two things no movie does, because the original itself goes wrong: a frame as large as the ring (it
reads on past the end), and a new StSetStream over half a frame (which then stays in the ring for good).

Needs a C11 compiler ($CC, gcc or clang). Everything built comes from your copy of the game and stays
under --out.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import difflib
import os
import random
import struct
import sys
import tempfile
from pathlib import Path

import compare_calls

FUNCTIONS = ["ResetCallback", "CdInit", "CdIntToPos", "CdControlB", "CdRead2", "StSetRing", "StSetStream", "StSetMask",
             "StGetNext", "StFreeRing", "StClearRing"]
OPTIONAL = {"StSetMask", "StClearRing"}
RING, WORK = 0x80100000, 0x80180000
HEADER, DATA = 32, 2016           # bytes in RAM for each slot of the ring
START = 30                        # the movie's first sector


def sector(lba: int, submode: int, data: bytes) -> bytes:
    """A raw Mode 2 sector (psx-spx, "CDROM XA Subheader, File, Channel, Interleave")."""
    minute, second, frame = (lba + 150) // 4500, (lba + 150) // 75 % 60, (lba + 150) % 75
    place = bytes((n // 10) << 4 | n % 10 for n in (minute, second, frame))
    return (b"\0" + b"\xFF" * 10 + b"\0" + place + b"\2" + bytes([1, 1, submode, 1 if submode & 4 else 0]) * 2 + data).ljust(2352, b"\0")


def disc(movie: list[tuple[int, int, int] | None]) -> bytes:
    """Four sectors of silence follow each of the movie's, so that at double speed it has two vertical blanks to itself."""
    image = [sector(lba, 0x08, b"") for lba in range(START)]
    for step in movie:
        data = b""                                               # no movie: the library should not mind it
        if step:
            number, part, parts = step
            data = struct.pack("<HHHHIIHH12x", 0x0160, 0x8001, part, parts, number, parts * DATA, 320, 240)
            data += bytes([number & 0xFF, part]) * (DATA // 2)
        image.append(sector(len(image), 0x48, data))
        image += [sector(len(image) + k, 0x64, b"") for k in range(4)]
    return b"".join(image + [sector(len(image) + k, 0x64, b"") for k in range(20)])


def make(number: int, base: int = RING) -> tuple[int, list[tuple[int, int, int] | None], list[str]]:
    """The movie with this number: the slots in its ring, its sectors as (frame, sector, sectors), and the calls."""
    rng = random.Random(number)
    slots, frame, size = rng.randrange(4, 15), rng.choice((1, 1, 1, 2, 5)), rng.randrange(1, 5)
    movie: list[tuple[int, int, int] | None] = []
    for _ in range(rng.randrange(6, 16)):
        parts = max(1, min(slots - 1, size + rng.randrange(-1, 2)))
        whole: list[tuple[int, int, int] | None] = [(frame, part, parts) for part in range(parts)]
        fault = rng.random()
        if fault < 0.06 and parts > 1:
            whole.pop(rng.randrange(parts))
        elif fault < 0.10:
            whole.insert(rng.randrange(parts + 1), None)
        movie += whole
        jump = rng.random()
        frame = 1 if jump < 0.05 else frame + 2 if jump < 0.10 else frame + 1

    ends = (5, 8, 0xFFFFFFFF)
    end = rng.choice((*ends, *ends, 0))                          # 0: the ring is used once, and nothing may disturb it
    ring, answer = f"StSetRing! {base:#x} {slots}", WORK + 0x100
    script = ["ResetCallback?", "CdInit", ring,
              f"StSetStream! 1 {rng.choice((0, 1, 1, 1, 2, 3))} {end} {rng.choice(('@1 @2', '@1 @2', '0 0'))}",
              f"CdIntToPos {START} {WORK:#x}", f"CdControlB 0x15 {WORK:#x} {WORK + 0x300:#x}",     # be there first
              f"CdRead2 {rng.choice((0x1C0, 0x1E0)):#x}"]          # 2,048 bytes of each sector, or the whole sector
    takes, returns = rng.random(), rng.random()
    for _ in range(2 * len(movie) + 3):
        script.append("frames 1")
        if rng.random() < takes:
            script += [f"poke {answer:#x} 0 0", f"StGetNext {answer:#x} {answer + 4:#x}", f"peek {answer:#x} 2"]
        if rng.random() < returns:
            script += [f"StFreeRing {base + slots * HEADER + slot * DATA:#x}" for slot in range(slots)]
        if end and rng.random() < 0.02:
            script += rng.choice(([f"StSetMask! {rng.randrange(2)} {rng.randrange(6)} {rng.choice(ends)}"], ["StClearRing!"],
                                  [ring], [ring, f"StSetStream! 1 {rng.randrange(4)} {rng.choice(ends)} @1 @2"]))
        script += [f"peek {base + slot * HEADER:#x} {HEADER // 4}" for slot in range(slots)]
    return slots, movie, script + [f"peek {base + slots * HEADER + slot * DATA:#x} 4" for slot in range(slots)]


def without_free_slots(lines: list[str], slots: int, base: int = RING) -> list[str]:
    """What stands in the header of a slot that is free or passed over does not count, only that it is."""
    out = []
    for line in lines:
        words = line.split()
        if len(words) > 2 and words[0] == "peek" and int(words[2], 16) & 0xFFFF < 2:
            slot = (int(words[1].rstrip(":"), 16) - base) // HEADER
            if 0 <= slot < slots:
                line = f"slot {slot}: {('free', 'passed over')[int(words[2], 16) & 0xFFFF]}"
        out.append(line)
    return out


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                     epilog=__doc__.split("\n\n", 2)[2], formatter_class=argparse.RawDescriptionHelpFormatter)
    compare_calls.add_game_arguments(parser)
    parser.add_argument("--first", type=int, default=0, help="the first movie's number")
    parser.add_argument("--count", type=int, default=1000, help="how many movies")
    parser.add_argument("--out", type=Path, default=Path("build/compare-streams"))
    args = parser.parse_args(argv)

    names, missing = compare_calls.read_scripts(args.script), set()
    lines = [line.split("#", 1)[0].split() for _, line in names]
    ring = next((int(words[2], 0) for words in lines if words[:2] == ["let", "Ring"] and len(words) > 2), RING)
    calls = compare_calls.resolve([*names, *(("", f"{name}! 0") for name in FUNCTIONS)], missing)
    if missing - OPTIONAL:
        raise SystemExit(f"no address given for {', '.join(sorted(missing - OPTIONAL))}")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    programs = compare_calls.build_sides(args, calls, out, ("original", "native"))

    def compare(number: int) -> tuple[list[str], bool]:
        slots, movie, script = make(number, ring)
        resolved = compare_calls.resolve([*names, *((f"movie {number}", line) for line in script)], set())
        printed, finished = {}, True
        with tempfile.TemporaryDirectory(dir=out) as folder:
            image, calls = Path(folder, "movie.bin"), Path(folder, "script.txt")
            image.write_bytes(disc(movie))
            calls.write_text("\n".join(resolved) + "\n", encoding="utf-8")
            for side, program in programs.items():
                output, ended = compare_calls.play(program, args.exe, calls, image)
                printed[side] = without_free_slots(compare_calls.compared(output), slots, ring) + ([] if ended else ["stopped"])
                finished &= bool(ended) or side != "original"
        return list(difflib.unified_diff(printed["original"], printed["native"], "original", "native", lineterm="",
                                         n=slots + 4)), finished

    different = stopped = 0
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 2) as pool:
        for number, (difference, finished) in enumerate(pool.map(compare, range(args.first, args.first + args.count)), args.first):
            stopped += not finished
            if difference:
                different += 1
                if different <= 3:
                    print("\n".join([f"movie {number}:", *difference[:60]]), flush=True)
    print(f"{different} of {args.count} movies differ" if different else f"the same: {args.count} movies")
    if stopped:
        print(f"the original itself stopped in {stopped}: is the ring, at {ring:#x}, among the game's own variables?")
    return int(different > 0)


if __name__ == "__main__":
    sys.exit(main())
