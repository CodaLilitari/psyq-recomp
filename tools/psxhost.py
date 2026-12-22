"""What a packaged port's one-time setup does differently on Windows and Linux. Python 3.10+, standard library.

Each game's launcher/setup_game.py uses this. On both systems the translated game is compiled on the player's
computer, by the compiler in the package, and linked with the engine's object files and SDL3 into one program.

A Linux package brings what a compiler otherwise takes from the distribution's development packages: a small
<string.h>, the code a program starts with, and a list of the C library's names and versions to link against
(linux/ and psxpackage_linux.py). Nothing of the C library itself is in the package.
"""
from __future__ import annotations

import json
import os
from pathlib import Path

WINDOWS = os.name == "nt"
SDL = "SDL3.dll" if WINDOWS else "libSDL3.so.0"
JOBS = 3 if WINDOWS else 6
FLAGS = ["-std=c11", "-O1", "-w", "-fwrapv", "-fno-strict-aliasing"]
# At a fixed address the game's RAM needs no register of its own: a quarter less work than position-independent code.
LINUX_FLAGS = ["--no-default-config", "--target=x86_64-linux-gnu", "-fno-pie"]
C_LIBRARY = "libc-names.so"             # the list to link against
# Settings of the caller's shell that could send the bundled compiler to other files.
FOREIGN = ("INCLUDE", "LIB", "CPATH", "C_INCLUDE_PATH", "LIBRARY_PATH", "COMPILER_PATH", "GCC_EXEC_PREFIX",
           "LD_LIBRARY_PATH", "LD_PRELOAD")


def program(name: str) -> str:
    return name + ".exe" if WINDOWS else name


def data_folder() -> Path:
    """Where programs keep the current user's files."""
    if WINDOWS:
        return Path(os.environ["LOCALAPPDATA"])
    folder = os.environ.get("XDG_DATA_HOME", "")
    return Path(folder) if os.path.isabs(folder) else Path.home() / ".local/share"


def existing(path: Path) -> Path:
    """`path`, or the one file whose name differs only in case, as Windows would find it.

    Disc images often come with a CUE sheet that spells a name differently from the file.
    """
    if path.exists() or path.parent == path:
        return path
    found = existing(path.parent) / path.name
    if found.exists():
        return found
    try:
        matches = [p for p in found.parent.iterdir() if p.name.casefold() == path.name.casefold()]
    except OSError:
        return path
    return matches[0] if len(matches) == 1 else path


class Compiler:
    """The compiler in the package at `app`, working in the folder `work`."""

    def __init__(self, app: Path, work: Path):
        self.app, self.cc = app, app / "cc/bin" / program("clang")
        self.env = {k: v for k, v in os.environ.items() if k.upper() not in FOREIGN}
        self.env.update(TEMP=str(work), TMP=str(work), TMPDIR=str(work))
        path = [str(self.cc.parent)]
        if WINDOWS:
            path.append(str(Path(os.environ["SystemRoot"]) / "System32"))
        self.env["PATH"] = os.pathsep.join(path)

    def compile(self, source: str) -> list:
        """The command that compiles a file of translated code in the work folder."""
        system = [] if WINDOWS else [*LINUX_FLAGS, "-nostdlibinc", "-isystem", self.app / "cc/include"]
        return [self.cc, *FLAGS, *system, "-I", self.app / "psyq-recomp/runtime", "-I", ".", "-c", source,
                "-o", Path(source).stem + ".o"]

    def link(self, target: str, player: Path, sources: list[str]) -> list:
        """The command that links the compiled `sources` with the engine for `target` into `player`."""
        engine = self.app / "engine"
        names = json.loads((engine / "objects.json").read_text(encoding="utf-8"))[target]
        objects = [Path(source).stem + ".o" for source in sources] + [engine / name for name in names]
        if WINDOWS:
            return [self.cc, "-s", "-o", player, *objects, engine / "SDL3.lib", "-lws2_32"]
        # The names stay in for the engine's own report of a crash.
        return [self.cc.with_name("ld.lld"), "-s", "--export-dynamic", "--hash-style=gnu", "--build-id=none",
                "-z", "now", "-z", "relro", "-z", "nocopyreloc", "-dynamic-linker", "/lib64/ld-linux-x86-64.so.2",
                "-rpath", "$ORIGIN", "-o", player, engine / "start.o", *objects, engine / SDL, engine / C_LIBRARY]
