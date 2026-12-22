#!/usr/bin/env python3
"""Call library functions in the recompiled original and in their native replacements, and compare.

    python -B tools/compare_calls.py --exe GAME.EXE --config game.json --src src --script names.txt --script libetc.txt

This is how a replacement is checked, and how its behaviour is learnt in the first place, without
reading the library's code (AGENTS.md, "How a replacement is written"). The game's executable is
recompiled twice: once with nothing overridden, so its own libraries run over the device models, and
once with the config's overrides, so the native functions in --src and runtime/ answer. Both make the
script's calls, and everything visible from outside is printed: the answers, the callbacks with their
order, the registers a function must preserve, the memory and device state the script asks for. The
exit status is 0 when both print the same. --original prints the original's side alone.

The script, one command a line (# starts a comment; numbers in C notation). Give --script more than
once to keep one build's addresses apart from calls that every build shares:

    let NAME ADDRESS         name an entry point of this game's build
    NAME args...             call it; @1 to @9 are callbacks that log when they run
    NAME? args...            the same, but its answer is only compared as 0 or not 0
    NAME! args...            the same, for a function that answers nothing
    arguments N COUNT        log this many of callback N's arguments
    count N                  callback N comes when the hardware is ready: count its runs until `frames`
    watch time irq dma timers gpu sound      also compare these; nothing after `watch` stops it
    frames N                 let N vertical blanks pass
    poke ADDRESS words...    write words; peek ADDRESS COUNT prints them; text ADDRESS LETTERS... writes a string
    pixels X Y W H           print a rectangle of VRAM; sound ADDRESS COUNT prints words of sound RAM
    load ADDRESS FILE        put a file in memory (what --overlay names is there from the start)
    gp VALUE                 the $gp the calls are made with
    card PORT [0]            put a new memory card in port 1 or 2, formatted unless a 0 follows
    trace 1                  also print every BIOS call and register access until `trace 0` (for --original)

Needs a C11 compiler ($CC, gcc or clang). Everything built comes from your copy of the game and stays
under --out.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import difflib
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HOSTS = {"headless.c", "play.c", "gpu_hw.c", "png_io.c", "game_none.c"}       # programs and their windows
WATCH = {"time": 1, "irq": 2, "dma": 4, "timers": 8, "gpu": 16, "sound": 32}
CALLBACKS = 0x80008F00


def resolve(lines: list[tuple[str, str]], missing: set[str] | None = None) -> list[str]:
    """The script with its names and callbacks replaced by numbers, as compare_calls.c reads it.

    With a set for `missing`, calls this build has no name for are left out and named there."""
    names: dict[str, str] = {}
    out = []
    where = ""

    def value(word: str) -> str:
        if word.startswith("@") and word[1:].isdigit() and 1 <= int(word[1:]) <= 9:
            return hex(CALLBACKS + 4 * (int(word[1:]) - 1))
        try:
            return hex(int(names.get(word, word), 0) & 0xFFFFFFFF)
        except ValueError:
            raise SystemExit(f"{where}: {word!r} is not a number, a callback or a name") from None

    for where, line in lines:
        words = line.split("#", 1)[0].split()
        if not words:
            continue
        verb, rest = words[0], words[1:]
        if verb == "let":
            names[rest[0]] = rest[1]
        elif verb == "watch":
            unknown = set(rest) - set(WATCH)
            if unknown:
                raise SystemExit(f"{where}: cannot watch {', '.join(sorted(unknown))}")
            out.append(f"watch {sum(WATCH[w] for w in set(rest))}")
        elif verb in ("load", "text"):
            out.append(f"{verb} {value(rest[0])} {' '.join(rest[1:])}")
        elif verb in ("arguments", "count", "frames", "poke", "peek", "pixels", "sound", "gp", "card", "trace"):
            out.append(" ".join([verb, *map(value, rest)]))
        elif verb.rstrip("?!") in names:
            name = verb.rstrip("?!")
            kind = {"?": "test", "!": "void"}.get(verb[-1], "call")
            out.append(" ".join([kind, value(name), name, *map(value, rest)]))
        elif missing is not None and re.fullmatch(r"[A-Z]\w*[?!]?", verb):
            missing.add(verb.rstrip("?!"))
        else:
            raise SystemExit(f"{where}: {verb!r} is neither a command nor a name")
    return out


def find_cc() -> str:
    cc = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
    if not cc and Path(r"C:\Program Files\LLVM\bin\clang.exe").exists():
        cc = r"C:\Program Files\LLVM\bin\clang.exe"
    if not cc:
        raise SystemExit("no C11 compiler found: install gcc or clang, or set CC")
    return cc


def compile_all(units: list[Path], level: str, include: list[Path], objects: Path) -> list[Path]:
    """Compile what is out of date, into objects/."""
    objects.mkdir(parents=True, exist_ok=True)
    cc = find_cc()
    flags = ["-std=c11", "-fwrapv", "-fno-strict-aliasing", "-w", level]
    for folder in include:
        flags += ["-I", folder]
    if platform.system() == "Windows":
        flags.append("-D_CRT_SECURE_NO_WARNINGS")
    newest = max(p.stat().st_mtime for folder in include for p in folder.glob("*.h"))

    def compile_one(source: Path) -> Path:
        target = objects / f"{source.parent.name}_{source.stem}.o"
        if not target.exists() or target.stat().st_mtime < max(newest, source.stat().st_mtime):
            subprocess.run([cc, *flags, "-c", source, "-o", target], check=True)
        return target

    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 2) as pool:
        return list(pool.map(compile_one, units))


def build(side: str, exe: Path, config: dict, shared: list[Path], overlays: list[str], out: Path) -> Path:
    """One side's program: the game recompiled with this config, linked with the shared objects."""
    folder = out / side
    generated = folder / "generated"
    folder.mkdir(parents=True, exist_ok=True)
    (folder / "config.json").write_text(json.dumps(config), encoding="utf-8")
    command = [sys.executable, "-B", ROOT / "recomp" / "psxrecomp.py", exe, "--out", generated,
               "--config", folder / "config.json"]
    for overlay in overlays:
        command += ["--overlay", overlay]
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL)
    units = sorted([*generated.glob("recomp_*.c"), *generated.glob("ovl_*.c")])
    linked = compile_all(units, "-O1", [ROOT / "runtime", generated], folder / "objects") + shared
    program = folder / ("calls.exe" if platform.system() == "Windows" else "calls")
    libraries = ["-lws2_32"] if platform.system() == "Windows" else ["-lm"]
    subprocess.run([find_cc(), *linked, "-o", program, *libraries], check=True)
    return program


def add_game_arguments(parser: argparse.ArgumentParser) -> None:
    """What it takes to build both sides."""
    parser.add_argument("--exe", required=True, type=Path, help="the game's boot executable, from your disc")
    parser.add_argument("--config", required=True, type=Path, help="its recompiler config, with the overrides")
    parser.add_argument("--src", type=Path, action="append", default=[], help="a folder with the game's native C (repeatable)")
    parser.add_argument("--script", required=True, type=Path, action="append", help="names and calls to make (repeatable)")
    parser.add_argument("--overlay", action="append", default=[], metavar="NAME=FILE@BASE",
                        help="recompile this overlay too (as for psxrecomp.py), and have it in memory")
    parser.add_argument("--keep", action="append", default=[], metavar="ADDRESS", help="an override the original keeps too")


def read_scripts(paths: list[Path]) -> list[tuple[str, str]]:
    return [(f"{path.name}:{number}", line) for path in paths
            for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1)]


def build_sides(args: argparse.Namespace, script: list[str], out: Path, sides: tuple[str, ...]) -> dict[str, Path]:
    """The recompiled original and the native replacements, each a program that plays a script with these calls."""
    config = json.loads(args.config.read_text(encoding="utf-8"))
    base, size = struct.unpack_from("<2I", args.exe.read_bytes(), 0x18)          # t_addr, t_size (psx-spx, "PSX EXE")
    called = {line.split()[1] for line in script if line.startswith(("call ", "test ", "void "))}
    config["roots"] = sorted({*config.get("roots", []), *(a for a in called if base <= int(a, 0) < base + size)})
    kept = {int(a, 0) for a in args.keep}
    plain = dict(config, overrides={a: n for a, n in config.get("overrides", {}).items() if int(a, 0) in kept},
                 overlay_overrides={}, roots=sorted({*config["roots"], *config.get("overrides", {})}),
                 overlay_roots={**config.get("overlay_roots", {}),
                                **{name: [*config.get("overlay_roots", {}).get(name, []), *functions]
                                   for name, functions in config.get("overlay_overrides", {}).items()}})
    runtime = [p for p in (ROOT / "runtime").glob("*.c") if p.name not in HOSTS]
    sources = [p.resolve() for folder in args.src for p in folder.glob("*.c")]
    shared = compile_all(sorted(runtime) + sorted(sources) + [ROOT / "tools" / "compare_calls.c"], "-O2",
                         [ROOT / "runtime"], out / "objects")
    return {side: build(side, args.exe.resolve(), plain if side == "original" else config, shared, args.overlay, out)
            for side in sides}


def play(program: Path, exe: Path, script: Path, disc: Path | None = None) -> tuple[str, bool]:
    """What one side prints for a script, and whether it came to the script's end."""
    command = [program, exe.resolve(), script, *([disc.resolve()] if disc else [])]
    result = subprocess.run(command, capture_output=True, text=True, timeout=600, cwd=program.parent)
    if result.returncode not in (0, 1):
        raise SystemExit(f"{program.parent.name}: exit {result.returncode}\n{result.stderr}")
    return result.stdout, result.returncode == 0


def compared(output: str) -> list[str]:
    """The lines that have to match: all but the game's own debug text."""
    return [line for line in output.splitlines() if not line.startswith("[game]")]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                     epilog=__doc__.split("\n\n", 2)[2], formatter_class=argparse.RawDescriptionHelpFormatter)
    add_game_arguments(parser)
    parser.add_argument("--disc", type=Path, help="your disc's .bin, for functions that read it")
    parser.add_argument("--original", action="store_true", help="only run the original, and print what it does")
    parser.add_argument("--partial", action="store_true", help="leave out calls that no names file names, and say which")
    parser.add_argument("--out", type=Path, default=Path("build/compare-calls"))
    args = parser.parse_args(argv)

    missing: set[str] | None = set() if args.partial else None
    script = resolve(read_scripts(args.script), missing)
    if missing:
        print(f"left out, with no name here: {', '.join(sorted(missing))}")
    for overlay in args.overlay:
        path, address = overlay.split("=", 1)[1].rsplit("@", 1)
        script.insert(0, f"load {address} {Path(path).resolve()}")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    (out / "script.txt").write_text("\n".join(script) + "\n", encoding="utf-8")

    printed, stopped = {}, []
    for side, program in build_sides(args, script, out, ("original",) if args.original else ("original", "native")).items():
        output, ended = play(program, args.exe, out / "script.txt", args.disc)
        if not ended:
            stopped.append(side)
        printed[side] = compared(output)
        (out / f"{side}.txt").write_text(output, encoding="utf-8")
    if args.original:
        print("\n".join(printed["original"]))
        return len(stopped)
    difference = list(difflib.unified_diff(printed["original"], printed["native"], "original", "native", lineterm="", n=3))
    if difference or stopped:
        print("\n".join(difference or printed["original"][-3:]))
        if stopped:
            print(f"the script did not finish: stopped in the {' and the '.join(stopped)}")
        return 1
    print(f"the same: {len(script)} commands, {len(printed['native'])} lines")
    return 0


if __name__ == "__main__":
    sys.exit(main())
