#!/usr/bin/env python3
"""Recompile a PS-X EXE, raw overlay or System 12 program ROM to C11 for the psyq-recomp runtime.

    python -B -m recomp.psxrecomp GAME.EXE --out generated/ [--config game.json] [--base 0x80122600]
                                  [--overlay NAME=FILE@BASE ...]
    python -B -m recomp.psxrecomp mainrom.bin --target system12 --config board.json --out generated/

Writes one C function per guest function into `recomp_NNN.c` files, `recomp_funcs.h`, the
function table `recomp_table.c` (looked up at run time for indirect calls), and
`recomp-report.txt`: what was found, and everything that needs a person's attention (indirect
jumps with no table, paths that run into data, load delay hazards).

Functions that nothing refers to are recompiled too when they hold together as code, and listed:
the reference may be in a data file this program never sees.

Each `--overlay` recompiles a file the game loads at BASE at run time into `ovl_<name>_*` files
with a `psx_overlay` table; `recomp_overlays.c` lists them for psx_register_overlays. The
functions an overlay uses in the main program are among the main program's. The addresses the main
program calls inside an overlay's range are among the overlay's, unless they hold something else
there: overlays that load at the same address share those calls.

The config (JSON) can add function starts the analysis misses, name native functions that replace
guest functions, and name hooks: native functions called whenever a guest function is entered, which
still runs. A `wrappers` entry calls native code with (psx_cpu *, psx_func reference, uint32_t entry)
so it can run
the original body for comparison or fallback. Use one of override, hook or wrapper per entry.
`overlay_wrappers`, `overlay_roots`, `overlay_overrides` and `overlay_hooks` hold the same by overlay name.

    {"roots": ["0x80012345"], "overrides": {"0x800164c0": "game_process_dispatch"},
     "hooks": {"0x8006f02c": "game_on_new_game"}}

Generated code is derived from the game: it stays out of the repository (see AGENTS.md).
"""
from __future__ import annotations

import argparse
import collections
import dataclasses
import hashlib
import os
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from recomp import system12  # noqa: E402
from recomp.mips import analysis, emit, isa  # noqa: E402


def parse_address(text: str | int) -> int:
    return text if isinstance(text, int) else int(text, 0)


def natives(config: dict, key: str, taken: dict[int, str] | None = None) -> dict[int, str]:
    """The native functions a config names under `key`, by guest address."""
    found = {parse_address(a): name for a, name in config.get(key, {}).items()}
    if both := sorted(set(found) & set(taken or {})):
        raise SystemExit(f"{key}: {', '.join(f'{a:#010x}' for a in both)} is overridden already, so it is never entered")
    return found


def report(program: analysis.Program, options: emit.Options, sha256: str, notes: str,
           named_by: dict[int, list[str]] | None = None) -> str:
    """`named_by`: who else refers to an address of this image, such as an overlay."""
    image = program.image
    lines = [f"psyq-recomp report for {image.kind} at {image.base:#010x}..{image.end:#010x} (sha256 {sha256})"]
    if image.entry is not None:
        lines.append(f"entry {image.entry:#010x}")
    insns = sum(len(f.body) for f in program.functions.values())
    lines.append(f"functions {len(program.entries)}; instructions emitted {insns} "
                 f"({4 * len(program.code)} bytes of code found, {len(program.roots_from_pointers)} starts from "
                 f"pointers in data); switch tables {len(program.tables)}; BIOS stubs {len(program.bios_stubs)}")
    if program.unreferenced:
        lines.append(f"functions nothing in this image refers to: {len(program.unreferenced)}")
        for a in sorted(program.unreferenced):
            others = (named_by or {}).get(a)
            lines.append(f"  {a:#010x}, {len(program.functions[a].body)} instructions" +
                         (f"; named by {', '.join(others)}" if others else ""))
    if options.overrides:
        lines.append("native overrides:")
        lines += [f"  {a:#010x} -> {name}" for a, name in sorted(options.overrides.items())]
    if options.wrappers:
        lines.append("native wrappers with reference body:")
        lines += [f"  {a:#010x} -> {name}" for a, name in sorted(options.wrappers.items())]
    if options.hooks:
        lines.append("native hooks, called when the function is entered:")
        lines += [f"  {a:#010x} -> {name}" for a, name in sorted(options.hooks.items())]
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


@dataclasses.dataclass
class Overlay:
    """One `--overlay`: the file as the game loads it, and what the config says about it."""
    name: str
    data: bytes
    image: analysis.Image
    roots: set[int]
    options: emit.Options      # its overrides and hooks
    switches: dict[int, list[int]]
    exact: bool                # the config names its roots: take no others from the main program's calls

    def analyse(self, main_external: set[int]) -> analysis.Program:
        starts = self.roots | set(self.options.overrides) | set(self.options.hooks) | set(self.options.wrappers)
        program = analysis.analyse(self.image, starts, extra_switches=self.switches)
        # The main program's calls into the region are meant for whichever overlay is loaded; one that
        # lands inside code this overlay already has (a delay slot, the middle of a function), or on
        # data, is meant for another. When the config names this overlay's roots, they are taken as exact.
        if not self.exact:
            extra = {t for t in main_external - set(program.entries)
                     if self.image.contains(t) and t not in program.code and
                     analysis.whole_function(self.image, t, program.code, set(program.entries), self.switches)}
            if extra:
                program = analysis.analyse(self.image, starts | extra, extra_switches=self.switches)
        return program


def analyse_together(image: analysis.Image, roots: set[int], switches: dict[int, list[int]], overlays: list[Overlay]
                     ) -> tuple[analysis.Program, list[analysis.Program]]:
    """The main program and its overlays, each with the functions the others use among its starts. An overlay
    is often the only caller of a main program function. If that has no other trace and does not hold together
    well enough to be found without one, the main program is walked again with it, until no more turn up."""
    roots = set(roots)
    while True:
        program = analysis.analyse(image, roots, extra_switches=switches)
        external = {t for f in program.functions.values() for t in f.external_calls}
        overlay_programs = [o.analyse(external) for o in overlays]
        more = {t for p in overlay_programs for t in analysis.roots_into(p, program, switches)} - roots
        if not more:
            return program, overlay_programs
        roots |= more


class Ported:
    """The functions of the game that a port has in C (tools/port/glue.py reads which)."""

    def __init__(self, folder: Path, overlays: list[str]):
        from types import SimpleNamespace
        sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
        from port import glue
        edition = SimpleNamespace(name="")
        self.glue = glue
        self.symbols = glue.Symbols(SimpleNamespace(root=folder.parent, port=folder.name, editions=[edition]), edition, overlays)
        self.modules = ["", *map(emit.overlay_id, overlays)]

    def take(self, module: int, overrides: dict[int, str], *around: dict[int, str]) -> None:
        """Send calls of what is in C to it. A hook or a wrapper that the config has for it is gone then: calls from C would
        not come by there, and C can call what is added to the game by itself."""
        for key in sorted(self.symbols.ported):
            if key >> 32 != module:
                continue
            address, name = key & 0xFFFFFFFF, self.symbols.functions[key].name
            if address in overrides:
                raise SystemExit(f"{name} ({address:#010x}) is in the port, and the config has {overrides[address]} for it")
            overrides[address] = f"port_{name}"
            for table in around:
                table.pop(address, None)

    def files(self, programs: dict[int, analysis.Program]) -> dict[str, str]:
        """what the port is built with"""
        def symbol(key: int) -> str | None:
            module, address = key >> 32, key & 0xFFFFFFFF
            if module not in programs or address not in programs[module].functions:
                return None
            return emit.fname(address, self.modules[module] + "_" if module else "")
        stubs = {module << 32 | address: ({"A": 0xA0, "B": 0xB0, "C": 0xC0}[table], number)
                 for module, program in programs.items() for address, (table, number) in analysis.find_bios_stubs(program.image).items()}
        return {"port_names.h": self.glue.names_header(self.symbols),
                "port_glue.c": self.glue.glue(self.symbols, symbol, stubs.get)}


def written_before(out: Path) -> list[Path]:
    """What an earlier run has left in a folder. A neighbouring ovl_*.bin may be an input to this or another build."""
    generated = re.compile(r"(?:recomp|ovl_\w+)_(?:[0-9]{3,}\.c|table\.c|funcs\.h|notes\.txt)|recomp_overlays\.c|port_(?:names\.h|glue\.c)")
    return [p for p in out.glob("*") if generated.fullmatch(p.name) and p.is_file()]


def write_files(out: Path, files: dict[str, str]) -> None:
    """Writes those that are not there like that yet, and takes away what belongs to an earlier run."""
    out.mkdir(parents=True, exist_ok=True)
    for old in written_before(out):
        if old.name not in files:
            old.unlink()
    for name, content in files.items():
        path = out / name
        if not path.exists() or path.read_text(encoding="utf-8") != content:
            path.write_text(content, encoding="utf-8", newline="\n")


def ported(args) -> Ported:
    return Ported(Path(args.port).resolve(), [spec.partition("=")[0] for spec in args.overlay])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("binary", help="PS-X EXE, raw overlay or System 12 program ROM")
    system12.add_arguments(parser)
    parser.add_argument("--out", required=True, help="directory for the generated C")
    parser.add_argument("--config", help="JSON: System 12 layout, extra roots, native overrides")
    parser.add_argument("--base", type=lambda s: int(s, 0), help="load address of a raw overlay")
    parser.add_argument("--per-file", type=int, default=120, help="functions per generated C file")
    parser.add_argument("--no-comments", action="store_true", help="leave out the disassembly comments")
    parser.add_argument("--blocks", action="store_true", help="let the C say which basic block runs, for builds that watch the "
                                                              "program (PSX_SPY in runtime/psx.h)")
    parser.add_argument("--port", metavar="FOLDER", help="the game's own functions that are in C already, and the headers that say "
                                                         "where each belongs (docs/port.md): calls go to them, and port_glue.c and "
                                                         "port_names.h are written for them")
    parser.add_argument("--free", action="store_true", help="the C takes no virtual time, to compare with a port (docs/port.md); "
                                                            "compile it with PSX_FREE")
    parser.add_argument("--overlay", action="append", default=[], metavar="NAME=FILE@BASE",
                        help="also recompile an overlay: its name, the file as the game loads it, its load address")
    args = parser.parse_args(argv)
    if args.per_file <= 0:
        parser.error("--per-file needs a positive number of functions")

    try:
        config = system12.read_config(args)
        if args.target == "system12":
            image, data, target_report = system12.read_program(args, config)
        else:
            data = Path(args.binary).read_bytes()
            image = analysis.Image.from_bytes(data, args.base)
            target_report = ""
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    sha256 = hashlib.sha256(data).hexdigest()
    roots = {parse_address(r) for r in config.get("roots", [])}
    overrides = natives(config, "overrides")
    hooks = natives(config, "hooks", overrides)
    wrappers = natives(config, "wrappers", {**overrides, **hooks})
    port = ported(args) if args.port else None
    if port:
        port.take(0, overrides, hooks, wrappers)
    how = dict(comments=not args.no_comments, blocks=args.blocks, free=args.free)
    options = emit.Options(overrides=overrides, hooks=hooks, wrappers=wrappers, **how)
    switches = {parse_address(k): [parse_address(t) for t in v]
                for k, v in config.get("switches", {}).items()}
    overlays: list[Overlay] = []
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
        ov_roots_cfg = config.get("overlay_roots", {})
        ov_overrides = natives(config.get("overlay_overrides", {}), name)
        ov_hooks = natives(config.get("overlay_hooks", {}), name, ov_overrides)
        ov_wrappers = natives(config.get("overlay_wrappers", {}), name, {**ov_overrides, **ov_hooks})
        if port:
            port.take(port.modules.index(emit.overlay_id(name)), ov_overrides, ov_hooks, ov_wrappers)
        overlays.append(Overlay(
            name, blob, analysis.Image(base, blob, tables=image), {parse_address(r) for r in ov_roots_cfg.get(name, [])},
            emit.Options(overrides=ov_overrides, hooks=ov_hooks, wrappers=ov_wrappers, **how),
            {parse_address(k): [parse_address(t) for t in v]
             for k, v in config.get("overlay_switches", {}).get(name, {}).items()},
            name in ov_roots_cfg))

    program, overlay_programs = analyse_together(image, roots | set(overrides) | set(hooks) | set(wrappers), switches, overlays)
    files = emit.emit_program(program, options, args.per_file)
    named_by: dict[int, list[str]] = {}
    for overlay, ov_program in zip(overlays, overlay_programs):
        for t in program.unreferenced & ov_program.names():
            named_by.setdefault(t, []).append(overlay.name)
    text = report(program, options, sha256, files.pop("recomp_notes.txt"), named_by)
    main_names = program.names()
    main_external = {t for f in program.functions.values() for t in f.external_calls}
    for overlay, ov_program in zip(overlays, overlay_programs):
        ov_files = emit.emit_program(ov_program, overlay.options, args.per_file, overlay=overlay.name)
        notes = ov_files.pop(f"ovl_{emit.overlay_id(overlay.name)}_notes.txt")
        files.update(ov_files)
        overlay_names.append(overlay.name)
        ov_report = report(ov_program, overlay.options, hashlib.sha256(overlay.data).hexdigest(), notes,
                           {t: ["the main program"] for t in ov_program.unreferenced & main_names})
        called = sorted(main_external & set(ov_program.functions))
        overlay_text.append(f"overlay {overlay.name} at {overlay.image.base:#010x}, {len(overlay.data)} bytes; called by "
                            f"the main program at {', '.join(f'{t:#010x}' for t in called) or 'no address'}; "
                            f"{len(ov_program.entries)} functions")
        overlay_text += ["  " + line for line in ov_report.splitlines()[1:]]
    files["recomp_overlays.c"] = emit.emit_overlay_list(overlay_names)
    if port:
        found = {0: program, **{port.modules.index(emit.overlay_id(o.name)): p for o, p in zip(overlays, overlay_programs)}}
        files.update(port.files(found))
    if overlay_text:
        text += "overlays:\n" + "\n".join("  " + line for line in overlay_text) + "\n"

    out = Path(args.out)
    old_files = written_before(out)
    if args.target == "system12":
        image_path = out / system12.LOAD_FILE
        try:
            system12.protect_inputs(args, [image_path, out / "recomp-report.txt", *old_files,
                                          *(out / name for name in files)])
        except (OSError, ValueError) as exc:
            parser.error(str(exc))
    out.mkdir(parents=True, exist_ok=True)
    if args.target == "system12":
        if not image_path.exists() or image_path.read_bytes() != data:
            image_path.write_bytes(data)
        text += target_report
        print(f"System 12 load image: {image_path}")
    write_files(out, files)
    (out / "recomp-report.txt").write_text(text, encoding="utf-8", newline="\n")
    print(text.splitlines()[0])
    print(text.splitlines()[2] if image.entry is not None else text.splitlines()[1])
    if overlay_names:
        print(f"overlays: {len(overlay_names)} recompiled ({', '.join(overlay_names)})")
    print(f"wrote {sum(1 for n in files if n.endswith('.c'))} C files to {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
