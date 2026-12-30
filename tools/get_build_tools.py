"""Download what psxpackage.py and psxpackage_linux.py build with: get_build_tools.py windows|linux FOLDER [WHEEL ...]

WHEEL is a Python package for a port whose tools need one, by its name in psxpackage.WHEELS. Each file is pinned there by
its SHA-256. One that is already in FOLDER and matches is kept.
"""
from __future__ import annotations

import os
from pathlib import Path
import sys
import urllib.parse
import urllib.request

import psxpackage as windows
import psxpackage_linux as linux

GITHUB = "https://github.com/{}/releases/download/{}/"
PYPI = "https://files.pythonhosted.org/packages/"
SOURCES = {
    "windows": [("https://www.python.org/ftp/python/3.13.15/", windows.PYTHON),
                (GITHUB.format("libsdl-org/SDL", "release-3.4.2"), windows.SDL),
                (GITHUB.format("mstorsjo/llvm-mingw", "20261215"), windows.LLVM)],
    "linux": [(GITHUB.format("astral-sh/python-build-standalone", "20261215"), linux.PYTHON),
              (GITHUB.format("libsdl-org/SDL", "release-" + linux.SDL), linux.SDL_SOURCE),
              (GITHUB.format("mstorsjo/llvm-mingw", "20261215"), linux.LLVM)],
}


def wheel(name, system):
    source, expected = windows.WHEELS[name][system]
    place, _, file = source.rpartition("/")
    return f"{PYPI}{place}/", (file, expected)


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in SOURCES or not set(sys.argv[3:]) <= set(windows.WHEELS):
        raise SystemExit(__doc__)
    folder = Path(sys.argv[2])
    folder.mkdir(parents=True, exist_ok=True)
    for place, (name, expected) in [*SOURCES[sys.argv[1]], *(wheel(name, sys.argv[1]) for name in sys.argv[3:])]:
        path = folder / name
        if not path.is_file() or windows.digest(path) != expected:
            part = path.with_name(name + ".part")
            with urllib.request.urlopen(place + urllib.parse.quote(name), timeout=60) as source, part.open("wb") as output:
                while block := source.read(1024 * 1024):
                    output.write(block)
            if windows.digest(part) != expected:
                raise SystemExit(f"{name} is not the pinned file (SHA-256 {expected})")
            os.replace(part, path)
        print(f"{expected}  {path}", flush=True)


if __name__ == "__main__":
    main()
