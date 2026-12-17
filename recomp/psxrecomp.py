#!/usr/bin/env python3
"""Recompile a PS-X EXE (or a raw overlay) to C11 for the psyq-recomp runtime.

    python -B -m recomp.psxrecomp GAME.EXE --out generated/ [--config game.json] [--base 0x80122600]
                                  [--overlay NAME=FILE@BASE ...]

Writes one C function per guest function into `recomp_NNN.c` files, `recomp_funcs.h`, the
function table `recomp_table.c` (looked up at run time for indirect calls), and
`recomp-report.txt`: what was found, and everything that needs a person's attention (indirect
jumps with no table, paths that run into data, load delay hazards).

Each `--overlay` recompiles a file the game loads at BASE at run time into `ovl_<name>_*` files
with a `psx_overlay` table; `recomp_overlays.c` lists them for psx_register_overlays. The
addresses the main program calls inside an overlay's range are among its function starts.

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
    parser.add_argument("--overlay", action="append", default=[], metavar="NAME=FILE@BASE",
                        help="also recompile an overlay: its name, the file as the game loads it, its load address")
    args = parser.parse_args(argv)

    data = Path(args.binary).read_bytes()
    sha256 = hashlib.sha256(data).hexdigest()
    config = json.loads(Path(args.config).read_text(encoding="utf-8")) if args.config else {}
    roots = {parse_address(r) for r in config.get("roots", [])}
    overrides = {parse_address(a): name for a, name in config.get("overrides", {}).items()}
    switches = {parse_address(k): [parse_address(t) for t in v]
                for k, v in config.get("switches", {}).items()}
    image = analysis.Image.from_bytes(data, args.base)
    program = analysis.analyse(image, roots | set(overrides), extra_switches=switches)
    options = emit.Options(overrides=overrides, comments=not args.no_comments)
    files = emit.emit_program(program, options, args.per_file)

    text = report(program, options, sha256, files.pop("recomp_notes.txt"))
    main_external = {t for f in program.functions.values() for t in f.external_calls}
    overlay_names: list[str] = []
    overlay_text: list[str] = []
    for spec in args.overlay:
        try:
            name, rest = spec.split("=", 1)
            path, base_text = rest.rsplit("@", 1)
            base = int(base_text, 0)
        except ValueError:
            parser.error(f"--overlay {spec}: expected NAME=FILE@BASE")
        blob = Path(path).read_bytes()
        if len(blob) < 4:
            overlay_text.append(f"overlay {name}: {len(blob)} bytes, nothing to recompile")
            continue
        ov_image = analysis.Image(base, blob)
        ov_roots_cfg = config.get("overlay_roots", {})
        given = {parse_address(r) for r in ov_roots_cfg.get(name, [])}
        ov_overrides = {parse_address(a): n for a, n in config.get("overlay_overrides", {}).get(name, {}).items()}
        ov_switches = {parse_address(k): [parse_address(t) for t in v]
                       for k, v in config.get("overlay_switches", {}).get(name, {}).items()}
        ov_program = analysis.analyse(ov_image, given | set(ov_overrides), extra_switches=ov_switches)
        # The main program's calls into the region are meant for whichever overlay is loaded; one that
        # lands inside code this overlay already has (a delay slot, the middle of a function) is meant
        # for another. When the config names this overlay's roots explicitly, keep them exact so calls
        # meant for sibling overlays at the same base address do not turn this overlay's data into code.
        targets = {t for t in main_external if base <= t < base + len(blob)}
        if name not in ov_roots_cfg:
            extra = {t for t in targets - set(ov_program.entries)
                     if t not in ov_program.code and ov_image.insn(t) is not None}
            if extra:
                ov_program = analysis.analyse(ov_image, given | set(ov_overrides) | extra, extra_switches=ov_switches)
        ov_roots = {t for t in targets if t in ov_program.functions}
        ov_options = emit.Options(overrides=ov_overrides, comments=not args.no_comments)
        ov_files = emit.emit_program(ov_program, ov_options, args.per_file, overlay=name)
        ident = emit.overlay_id(name)
        notes = ov_files.pop(f"ovl_{ident}_notes.txt")
        files.update(ov_files)
        overlay_names.append(name)
        ov_report = report(ov_program, ov_options, hashlib.sha256(blob).hexdigest(), notes)
        called = sorted(ov_roots)
        overlay_text.append(f"overlay {name} at {base:#010x}, {len(blob)} bytes; called by the main program at "
                            f"{', '.join(f'{t:#010x}' for t in called) or 'no address'}; "
                            f"{len(ov_program.entries)} functions")
        overlay_text += ["  " + line for line in ov_report.splitlines()[1:]]
    files["recomp_overlays.c"] = emit.emit_overlay_list(overlay_names)
    if overlay_text:
        text += "overlays:\n" + "\n".join("  " + line for line in overlay_text) + "\n"

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for old in list(out.glob("recomp_*.c")) + list(out.glob("ovl_*")):
        if old.name not in files:
            old.unlink()
    for name, content in files.items():
        path = out / name
        if not path.exists() or path.read_text(encoding="utf-8") != content:
            path.write_text(content, encoding="utf-8", newline="\n")
    (out / "recomp-report.txt").write_text(text, encoding="utf-8", newline="\n")
    print(text.splitlines()[0])
    print(text.splitlines()[2] if image.entry is not None else text.splitlines()[1])
    if overlay_names:
        print(f"overlays: {len(overlay_names)} recompiled ({', '.join(overlay_names)})")
    print(f"wrote {sum(1 for n in files if n.endswith('.c'))} C files to {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
