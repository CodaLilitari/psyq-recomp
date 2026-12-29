"""Try an unpacked Windows or Linux package of a port on this computer, without a game disc.

    FOLDER/app/python/python.exe      -I -B -X utf8 check_package.py FOLDER [--pictures DIR]      (Windows)
    FOLDER/app/python/bin/python3     -I -B -X utf8 check_package.py FOLDER [--pictures DIR]      (Linux)

It runs with the package's own Python. A small PlayStation program written here takes the way a game takes in the
one-time setup: the package's recompiler translates it, its compiler builds it together with the engine of each of the
port's programs, and the player runs it. Then the launcher draws its pages, answers without an installed game, and
the updater reaches GitHub. On Windows the launcher's window is opened too. The packages' release workflows run this
on Windows and on several Linux distributions.

The graphics card's renderer is tried as well where there is a screen and a driver, if only in software. Without one
the player falls back to its own renderer, so that part is reported and not required, unless --gpu asks for it.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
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


def start(command, folder, **more):
    return subprocess.run([str(part) for part in command], cwd=folder, capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=300, **more)


def run(command, folder, *, expected=0, **more) -> str:
    done = start(command, folder, **more)
    if done.returncode != expected:
        raise SystemExit(f"{Path(str(command[0])).name} ended with {done.returncode}, not {expected}\n{done.stdout[-2000:]}{done.stderr[-2000:]}")
    return done.stdout


def colours(picture: Path) -> set:
    data = picture.read_bytes()
    header, _, pixels = data.partition(b"\n255\n")
    if not header.startswith(b"P6\n") or not pixels or len(pixels) % 3:
        raise SystemExit(f"{picture.name} is not a picture: {data[:24]!r}")
    return set(zip(*[iter(pixels)] * 3))


def check_players(app: Path, setup, host, work: Path, gpu: bool):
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
        if colours(work / "frame.ppm") != {SHOWN}:
            raise SystemExit(f"{player.name} drew something else: {sorted(colours(work / 'frame.ppm'))[:4]}")
        print(f"{player.name}: built and run", flush=True)
    if getattr(setup, "BOARD_TARGETS", ()):
        # Exercise the packaged target reader without including any commercial ROM data.
        image = (work / "TEST.EXE").read_bytes()
        (work / "mainrom.bin").write_bytes(image[2048:])
        layout = dict(offset=0, size=len(image) - 2048, load=0x80010000, entry=0x80010000,
                      gp=0, sp=0x803FFF00)
        (work / "test.json").write_text(json.dumps({"system12": layout}), encoding="utf-8")
        run([sys.executable, "-I", "-B", app / "psyq-recomp/recomp/psxrecomp.py", "mainrom.bin",
             "--target", "system12", "--config", "test.json", "--out", "board"], work, env=tools.env)
        if (work / "board/system12.exe").read_bytes()[2048:] != image[2048:]:
            raise SystemExit("System 12 loader changed the program")
        ready = run([player, "board/system12.exe", "--agent", "--target", "system12"], work, input="STOP\n")
        if not ready.startswith("READY "):
            raise SystemExit("System 12 agent failed to start")
    for target in getattr(setup, "BOARD_TARGETS", ()):
        # A synthetic program should link but cannot boot a board without its local ROMs.
        board = work / setup.player(target)
        run(tools.link(target, board, sources), work, env=tools.env)
        run([board, "board/system12.exe", "--target", "system12", "--renderer", "cpu", "--unthrottled", "--frames", "5"], work,
            expected=70, env=dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy"))
        print(f"{board.name}: missing board media refused", flush=True)
    for driver in ("direct3d12", "vulkan") if host.WINDOWS else ("vulkan",):
        done = start([player, "TEST.EXE", "--renderer", "gpu", "--gpu-driver", driver, "--unthrottled", "--frames", "60",
                      "--frame", "gpu.ppm"], work, env=dict(os.environ, SDL_AUDIO_DRIVER="dummy"))
        if done.returncode == 6 and max(abs(a - b) for c in colours(work / "gpu.ppm") for a, b in zip(c, SHOWN)) <= 8:
            print(f"{player.name}: draws with {driver} in a window", flush=True)
        elif gpu and driver == ("direct3d12" if host.WINDOWS else "vulkan"):
            raise SystemExit(f"{player.name} does not draw with {driver}: exit {done.returncode}\n{done.stderr[-2000:]}")
        else:
            print(f"{player.name}: no {driver} here ({(done.stderr.strip().splitlines() or ['no message'])[-1][:150]})", flush=True)


def check_launcher(launcher: Path, pictures: Path, work: Path, pages, editions=()):
    pictures.mkdir(parents=True, exist_ok=True)
    empty = dict(os.environ, LOCALAPPDATA=str(work / "empty"), XDG_DATA_HOME=str(work / "empty"))
    if "--setup-only" not in run([launcher, "--help"], work):
        raise SystemExit("The launcher's help is missing.")
    for page in (*pages, *editions):
        picture = pictures / f"{launcher.stem}-{page}.png"
        run([launcher, "--preview", picture, "--preview-state", page], work)
        if picture.read_bytes()[:8] != b"\x89PNG\r\n\x1a\n" or picture.stat().st_size < 50000:
            raise SystemExit(f"The launcher did not draw its {page} page.")
    run([launcher, "--smoke-test"], work, expected=10, env=empty)
    for edition in editions:
        run([launcher, "--smoke-test", "--edition", edition], work, expected=10, env=empty)
    print(f"{launcher.name}: {len(pages) + len(editions)} pages drawn, asks for local media", flush=True)


def check_window(launcher: Path, work: Path):
    """Windows only. The window belongs in the middle of the screen at every display scale, where all of it can be
    reached, and its buttons take a click while another window is on top, as programs that control the screen send it."""
    import ctypes
    from ctypes import wintypes as win
    user = ctypes.WinDLL("user32")
    user.SetProcessDPIAware()
    each = ctypes.WINFUNCTYPE(win.BOOL, win.HWND, win.LPARAM)

    class Monitor(ctypes.Structure):
        _fields_ = [("size", win.DWORD), ("all", win.RECT), ("free", win.RECT), ("flags", win.DWORD)]

    def search(enumerate_windows, fits):
        found = []
        enumerate_windows(each(lambda window, _: bool(fits(window) and found.append(window)) or True), 0)
        return found

    def ours(window):
        owner = win.DWORD()
        user.GetWindowThreadProcessId(win.HWND(window), ctypes.byref(owner))
        return owner.value == process.pid and user.IsWindowVisible(win.HWND(window))

    def words(window):
        text = ctypes.create_unicode_buffer(300)
        user.SendMessageW(win.HWND(window), 0xD, 300, text)
        return text.value

    def wait(what, answer):
        for _ in range(150):
            if value := answer():
                return value
            time.sleep(.1)
        raise SystemExit(f"{launcher.name}: {what}")

    process = subprocess.Popen([launcher], cwd=work, env=dict(os.environ, LOCALAPPDATA=str(work / "empty")))
    try:
        window = win.HWND(wait("no window", lambda: search(user.EnumWindows, ours))[0])
        time.sleep(1)
        inside = search(lambda *call: user.EnumChildWindows(window, *call), words)
        kind = ctypes.create_unicode_buffer(16)
        user.GetClassNameW(window, kind, 16)
        if kind.value == "#32770":                           # a message box, for example about something missing
            raise SystemExit(f"{launcher.name} opens with a message: {' '.join(map(words, inside))}")
        box, monitor = win.RECT(), Monitor(ctypes.sizeof(Monitor))
        user.GetWindowRect(window, ctypes.byref(box))
        user.MonitorFromWindow.restype = win.HMONITOR
        user.GetMonitorInfoW(win.HMONITOR(user.MonitorFromWindow(window, 2)), ctypes.byref(monitor))
        free = monitor.free
        off = [(a + b - c - d) / 2 for a, b, c, d in ((box.left, box.right, free.left, free.right),
                                                      (box.top, box.bottom, free.top, free.bottom))]
        if max(map(abs, off)) > 2:
            raise SystemExit(f"{launcher.name} opens {off[0]:g} pixels to the right of the middle and {off[1]:g} below it.")
        buttons = [button for button in inside if words(button) == "\u2212"]                 # minimizes the window
        if buttons:                                          # launchers drawn with SDL have no windows for their buttons
            cover = user.CreateWindowExW(0x08000088, "BUTTON", "", 0x90000000, box.left, box.top, box.right - box.left,
                                         box.bottom - box.top, None, None, None, None)
            for message, held in ((0x201, 1), (0x202, 0)):   # the left button, pressed and released
                user.PostMessageW(win.HWND(buttons[0]), message, held, 10 << 16 | 10)
            wait("a button did not take a click", lambda: user.IsIconic(window))
            user.DestroyWindow(win.HWND(cover))
        user.PostMessageW(window, 0x10, 0, 0)
        process.wait(15)
    finally:
        process.kill()
        process.wait()
    print(f"{launcher.name}: opens in the middle of the screen" + ", takes clicks" * bool(buttons), flush=True)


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
    parser.add_argument("--gpu", action="store_true", help="fail if the graphics card's renderer does not work")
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
        check_players(app, setup_game, psxhost, work, args.gpu)
        check_launcher(folder / psxhost.program(setup_game.PROJECT), (args.pictures or work / "pictures").resolve(), work,
                       getattr(setup_game, "PAGES", PAGES), getattr(setup_game, "EDITION_PAGES", ()))
        if os.name == "nt":
            check_window(folder / psxhost.program(setup_game.PROJECT), work)
        check_updater(app)
    print("The package works here.")


if __name__ == "__main__":
    main()
