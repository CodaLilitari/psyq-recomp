#!/usr/bin/env python3
"""Write what a game is built with once all of its own code is in C: nothing is recompiled, and nothing of the game is needed.

    python -B recomp/psxport.py PORT --out generated/ [--config game.json] [--overlay NAME=BYTES@BASE ...]

PORT is the folder with the port's headers and C (docs/port.md). Written are

- `port_names.h` and `port_glue.c`, as psxrecomp.py --port writes them;
- `recomp_table.c`, in place of recompiled code: which function is at which address, for the calls that the game makes through
  pointers, in the main program and in each overlay.

The config is the one of psxrecomp.py. Of it only the native functions count (`overrides`, `overlay_overrides`). Hooks and
wrappers belong to recompiled code: what a project adds to its game is called by the C.

An overlay is only named here, with its size and its place. Which one is in memory the game's C has to say as it loads it, with
port_overlay_loaded (runtime/port.h), since there is no recompiled code by which it could be told.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
sys.path.insert(1, str(Path(__file__).resolve().parent.parent / "tools"))
from port import glue  # noqa: E402
from recomp.mips import emit  # noqa: E402
from recomp.psxrecomp import natives, write_files  # noqa: E402


def files(port: Path, config: dict, overlays: list[glue.Place]) -> tuple[glue.Symbols, dict[str, str]]:
    """what the headers in a folder say, and {name: text} of what is written"""
    edition = SimpleNamespace(name="")
    symbols = glue.Symbols(SimpleNamespace(root=port.parent, port=port.name, editions=[edition]), edition, [o.name for o in overlays])
    ours = natives(config, "overrides")
    names = [emit.overlay_id(o.name) for o in overlays]
    for name in config.get("overlay_overrides", {}):
        if emit.overlay_id(name) not in names:
            raise SystemExit(f"overlay_overrides: no overlay is called {name}")
        module = names.index(emit.overlay_id(name)) + 1
        ours |= {module << 32 | address: native for address, native in natives(config["overlay_overrides"], name).items()}
    return symbols, glue.whole(symbols, ours, overlays)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("port", type=Path, help="the folder with the port's headers and C")
    parser.add_argument("--out", type=Path, required=True, help="directory for what is written")
    parser.add_argument("--config", type=Path, help="JSON: the native functions, as for psxrecomp.py")
    parser.add_argument("--overlay", action="append", default=[], metavar="NAME=BYTES@BASE",
                        help="an overlay that the game loads: its name, its size and its load address")
    args = parser.parse_args(argv)
    overlays = []
    for text in args.overlay:
        m = re.fullmatch(r"([^=]+)=(\w+)@(\w+)", text)
        if not m:
            parser.error(f"--overlay {text}: expected NAME=BYTES@BASE")
        overlays.append(glue.Place(m[1], int(m[3], 0), int(m[2], 0)))
    config = json.loads(args.config.read_text(encoding="utf-8")) if args.config else {}
    symbols, found = files(args.port.resolve(), config, overlays)
    write_files(args.out, found)
    print(f"{args.port}: {len(symbols.ported)} functions in C, nothing recompiled; wrote {len(found)} files to {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
