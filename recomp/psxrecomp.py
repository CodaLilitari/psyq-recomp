#!/usr/bin/env python3
"""Recompile a PS-X EXE (or a raw overlay) to C11 for the psyq-recomp runtime.

    python -B -m recomp.psxrecomp GAME.EXE --out generated/ [--config game.json] [--base 0x80122600]

Writes one C function per guest function into `recomp_NNN.c` files, `recomp_funcs.h`, the
function table `recomp_table.c` (looked up at run time for indirect calls), and
`recomp-report.txt`: what was found, and everything that needs a person's attention (indirect
jumps with no table, paths that run into data, load delay hazards).

The config (JSON) can add function starts the analysis misses and name native functions that
replace guest functions:

    {"roots": ["0x80012345"], "overrides": {"0x800164c0": "game_process_dispatch"}}

Generated code is derived from the game: it stays out of the repository (see AGENTS.md).
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from recomp.mips import analysis, emit, isa  # noqa: E402


def parse_address(text: str | int) -> int:
    return text if isinstance(text, int) else int(text, 0)


def report(program: analysis.Program, options: emit.Options, sha256: str, notes: str) -> str:
    image = program.image
    lines = [f"psyq-recomp report for {image.kind} at {image.base:#010x}..{image.end:#010x} (sha256 {sha256})"]
    if image.entry is not None:
        lines.append(f"entry {image.entry:#010x}")
    insns = sum(len(f.body) for f in program.functions.values())
    lines.append(f"functions {len(program.entries)}; instructions emitted {insns} "
                 f"({4 * len(program.code)} bytes of code found, {len(program.roots_from_pointers)} starts from "
                 f"pointers in data); switch tables {len(program.tables)}; BIOS stubs {len(program.bios_stubs)}")
    if options.overrides:
        lines.append("native overrides:")
        lines += [f"  {a:#010x} -> {name}" for a, name in sorted(options.overrides.items())]
    external = collections.Counter()
    for func in program.functions.values():
        for target in func.external_calls:
            external[target] += 1
    if external:
        lines.append("calls that leave the image (resolved at run time):")
        lines += [f"  {t:#010x} from {n} function(s)" for t, n in sorted(external.items())]
    indirect = [(e, a) for e, f in sorted(program.functions.items()) for a in f.indirect_jumps
                if e not in program.bios_stubs]
    if indirect:
        lines.append("jr to a register with no switch table (emitted as indirect tail calls):")
        for e, a in indirect:
            insn = image.insn(a)
            lines.append(f"  {a:#010x} in {e:#010x}: {insn.text()}")
    broken = [(e, a, why) for e, f in sorted(program.functions.items()) for a, why in sorted(f.broken.items())]
    if broken:
        lines.append("paths that stop (emitted as psx_invalid):")
        lines += [f"  {a:#010x} in {e:#010x}: {why}" for e, a, why in broken]
    hazards = [(e, a, why) for e, f in sorted(program.functions.items()) for a, why in sorted(f.load_hazards.items())]
    lines.append(f"load delay hazards: {len(hazards)}")
    lines += [f"  {a:#010x} in {e:#010x}: {why}" for e, a, why in hazards]
    if notes.strip():
        lines.append("emitter notes:")
        lines += ["  " + n for n in notes.strip().splitlines()]
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("binary")
    parser.add_argument("--out", required=True, help="directory for the generated C")
    parser.add_argument("--config", help="JSON: extra roots, native overrides")
    parser.add_argument("--base", type=lambda s: int(s, 0), help="load address of a raw overlay")
    parser.add_argument("--per-file", type=int, default=120, help="functions per generated C file")
    parser.add_argument("--no-comments", action="store_true", help="leave out the disassembly comments")
    args = parser.parse_args(argv)

    data = Path(args.binary).read_bytes()
    sha256 = hashlib.sha256(data).hexdigest()
    config = json.loads(Path(args.config).read_text(encoding="utf-8")) if args.config else {}
    roots = {parse_address(r) for r in config.get("roots", [])}
    overrides = {parse_address(a): name for a, name in config.get("overrides", {}).items()}
    image = analysis.Image.from_bytes(data, args.base)
    program = analysis.analyse(image, roots | set(overrides))
    options = emit.Options(overrides=overrides, comments=not args.no_comments)
    files = emit.emit_program(program, options, args.per_file)

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for old in out.glob("recomp_*.c"):
        if old.name not in files:
            old.unlink()
    for name, text in files.items():
        if name == "recomp_notes.txt":
            continue
        path = out / name
        if not path.exists() or path.read_text(encoding="utf-8") != text:
            path.write_text(text, encoding="utf-8", newline="\n")
    text = report(program, options, sha256, files["recomp_notes.txt"])
    (out / "recomp-report.txt").write_text(text, encoding="utf-8", newline="\n")
    print(text.splitlines()[0])
    print(text.splitlines()[2] if image.entry is not None else text.splitlines()[1])
    print(f"wrote {sum(1 for n in files if n.endswith('.c'))} C files to {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
