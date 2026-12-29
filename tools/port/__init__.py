"""Tools for a port: a game's own code rewritten in C, one function at a time (docs/port.md).

A game's repository has a small script that describes the game to these tools and calls main():

    read FUNCTION ...        show functions as short pseudo-code, to read, never to commit
    list [LOW HIGH]          the functions of a stretch: size, callers, what each calls, which are C
    uses ADDRESS ...         every place that reads, writes or takes an address of the game's data
    fields FUNCTION ...      which offsets from which argument a function and what it calls use, and how wide
    check [FUNCTION ...]     run the C and the original on captured calls and compare what they do
    runs [RUN ...]           play whole recorded runs with the C and without it, and compare all the game does
    coverage                 how much of the game's own code is C now
    seen                     which functions the recorded runs call, and what another run would add
    capture                  play the recorded runs and keep calls of every function for `check`
    headers                  write the headers and glue the C is built with (check does it by itself)

What they make from the game's code goes to a work folder outside the checkout. The method is the one of
katana-recomp's tools/port; what differs is how a function is checked (docs/port.md).

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import dataclasses
import importlib
import os
import sys
from collections.abc import Callable
from pathlib import Path

KIT = Path(__file__).resolve().parents[2]
COMMANDS = {"read": "read", "list": "read", "uses": "read", "fields": "read", "check": "check", "coverage": "check",
            "capture": "capture", "headers": "glue", "runs": "runs", "seen": "seen"}


@dataclasses.dataclass(frozen=True)
class Edition:
    """One build of the game the port covers."""
    name: str
    exe_sha256: str
    config: str                                     # recompiler settings, relative to the repository
    code: tuple[tuple[int, int], ...]               # the game's own code in the main program, without the libraries
    gp: int                                         # what the program keeps in gp
    overlays: Callable[[], list]                    # [(name, file, load address)]
    exe: Callable[[], Path]                         # the boot executable
    runs: Callable[[], list]                        # [(name, [arguments of the headless runner])] for `capture`
    own_overlays: Callable[[str], bool] = lambda name: True   # is an overlay the game's own, or a library?
    switches: tuple[int, ...] = ()                  # native functions during which the rest of the game goes on: a
                                                    # process gives up the CPU there and is entered again later
    shows: tuple[int, ...] = ()                     # native functions that put a new picture on the screen
    usual: tuple[str, ...] = ()                     # what is so while the game's functions run, as for `check --with`. The memory
                                                    # that calls are made up with is from between two frames, when it is not.
    gives_memory: tuple[tuple[int, int], ...] = ()  # functions that give out memory, and which argument says how many bytes. In
                                                    # whole runs the original finds 0 there too, as C does (port_fresh).


@dataclasses.dataclass(frozen=True)
class Game:
    """What the tools need to know about a game. Paths are relative to its repository."""
    name: str
    root: Path
    script: str                                     # the game's own script that calls main()
    editions: tuple[Edition, ...]                   # the first is the one whose addresses the C names
    work: Path                                      # folder for everything made from the game
    port: str = "port"                              # the folder with the port's C
    sources: Callable[[], list] = list              # the C files of the headless runner, the game's own native code too
    added: Callable[[], list] = list                # those of what the project adds to the game, for a build with its C

    def edition(self, name: str | None) -> Edition:
        return next(e for e in self.editions if e.name == name) if name else self.editions[0]


def main(game: Game, argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if not argv or argv[0] not in COMMANDS:
        print(f"usage: python3 -B {game.script} COMMAND ...\n\n{__doc__.strip()}")
        return 0 if argv and argv[0] in ("-h", "--help") else 2
    sys.path.insert(0, str(KIT))
    try:
        return importlib.import_module(f".{COMMANDS[argv[0]]}", __package__).main(game, argv[0], argv[1:]) or 0
    except BrokenPipeError:                         # "... | head" has seen enough
        os.dup2(os.open(os.devnull, os.O_WRONLY), sys.stdout.fileno())
        return 0
