"""Try an unpacked Windows or Linux package of a port on this computer, without a game disc.

    FOLDER/app/python/python.exe      -I -B -X utf8 check_package.py FOLDER [--pictures DIR]      (Windows)
    FOLDER/app/python/bin/python3     -I -B -X utf8 check_package.py FOLDER [--pictures DIR]      (Linux)

It runs with the package's own Python. A small PlayStation program written here takes the way a game takes in the
one-time setup: the package's recompiler translates it, its compiler builds it together with the engine of each of the
port's programs, and the player runs it. Then the launcher draws its pages, answers without an installed game, and
the updater reaches GitHub. The packages' release workflows run this on Windows and on several Linux distributions.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import urllib.error

GREEN, SHOWN = 0x0000C000, (0, 0xC6, 0)                      # 5 bits for each colour in video memory
WIDTH, HEIGHT = 320, 240
PAGES = ("setup", "ready", "online", "controls", "update", "working")


def program() -> bytes:
    """Paint the screen green, switch the display on, then count for ever."""
    from asm import Asm, T0, T1, T2
    a = Asm(0x80010000)
    a.label("main")
    a.li(T0, 0x1F801810)                                     # GP0, and GP1 behind it
    for port, value in ((4, 0x00000000), (0, 0x02000000 | GREEN), (0, 0), (0, HEIGHT << 16 | WIDTH),
                        (4, 0x05000000), (4, 0x06C60260), (4, 0x07040010), (4, 0x08000001), (4, 0x03000000)):
        a.li(T1, value)
        a.sw(T1, port, T0)
    a.label("loop")
    a.addiu(T2, T2, 1)
    a.j("loop")
    a.nop()
    return a.exe("main")


def run(command, folder, *, expected=0, **more) -> str:
    done = subprocess.run([str(part) for part in command], cwd=folder, capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=300, **more)
    if done.returncode != expected:
        raise SystemExit(f"{Path(str(command[0])).name} ended with {done.returncode}, not {expected}\n{done.stdout[-2000:]}{done.stderr[-2000:]}")
    return done.stdout


def check_players(app: Path, setup, host, work: Path):
    (work / "TEST.EXE").write_bytes(program())
    tools = host.Compiler(app, work)
    run([sys.executable, "-I", "-B", "-X", "utf8", app / "psyq-recomp/recomp/psxrecomp.py", "TEST.EXE", "--out", "."],
        work, env=tools.env)
    sources = sorted(p.name for p in work.glob("recomp_*.c"))
    for source in sources:
        run(tools.compile(source), work, env=tools.env)
    (work / host.SDL).write_bytes((app / "engine" / host.SDL).read_bytes())
    for target in setup.TARGETS:
        player = work / setup.player(target)
        run(tools.link(target, player, sources), work, env=tools.env)
        run([player, "TEST.EXE", "--renderer", "cpu", "--unthrottled", "--frames", "10", "--frame", "frame.ppm"], work,
            expected=6, env=dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy"))
        frame = (work / "frame.ppm").read_bytes()
        if frame[:15] != b"P6\n320 240\n255\n" or set(zip(*[iter(frame[15:])] * 3)) != {SHOWN}:
            raise SystemExit(f"{player.name} drew something else: {frame[:24]!r}")
        print(f"{player.name}: built and run", flush=True)


def check_launcher(launcher: Path, pictures: Path, work: Path):
    pictures.mkdir(parents=True, exist_ok=True)
    empty = dict(os.environ, LOCALAPPDATA=str(work / "empty"), XDG_DATA_HOME=str(work / "empty"))
    if "--setup-only" not in run([launcher, "--help"], work):
        raise SystemExit("The launcher's help is missing.")
    for page in PAGES:
        picture = pictures / f"{launcher.stem}-{page}.png"
        run([launcher, "--preview", picture, "--preview-state", page], work)
        if picture.read_bytes()[:8] != b"\x89PNG\r\n\x1a\n" or picture.stat().st_size < 50000:
            raise SystemExit(f"The launcher did not draw its {page} page.")
    run([launcher, "--smoke-test"], work, expected=10, env=empty)
    print(f"{launcher.name}: {len(PAGES)} pages drawn, asks for a disc", flush=True)


def check_updater(app: Path):
    import psxupdate
    if psxupdate.installed() != (app / "release.txt").read_text(encoding="ascii").strip():
        raise SystemExit("The updater reports another version.")
    try:
        with psxupdate.fetch(f"https://api.github.com/repos/CodaLilitari/{psxupdate.PROJECT}", 20) as response:
            json.load(response)
    except urllib.error.HTTPError as error:                  # too many requests from this address: it was reached
        if error.code not in (403, 429):
            raise
    print("psxupdate.py: reaches GitHub", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("folder", type=Path)
    parser.add_argument("--pictures", type=Path, help="keep the launcher's pages here")
    args = parser.parse_args()
    folder = args.folder.resolve()
    app = folder / "app"
    if not Path(sys.executable).resolve().is_relative_to(app):
        parser.error("Run this with the Python in the package.")
    sys.path[:0] = [str(app), str(Path(__file__).resolve().parent)]
    import setup_game
    import psxhost
    with tempfile.TemporaryDirectory(prefix="check ") as temp:
        work = Path(temp).resolve()
        check_players(app, setup_game, psxhost, work)
        check_launcher(folder / psxhost.program(setup_game.PROJECT), (args.pictures or work / "pictures").resolve(), work)
        check_updater(app)
    print("The package works here.")


if __name__ == "__main__":
    main()
