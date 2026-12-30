"""Builds the game so that it can be watched (spy.h): each function of its own goes through spy_enter, each native one
through spy_call_native. The same code is linked twice, with the headless runner to capture calls (capture.c), and with the
port's C to check it against them (check.c).

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import concurrent.futures
import copy
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

from recomp.mips import emit, isa

from . import KIT
from .flow import Flow
from .glue import Place, names_header, not_there_yet, shapes, whole, write_if_changed
from .program import CTRL, DATA, MASK, V0, Program

HERE = Path(__file__).resolve().parent
FLAGS = ["-std=c11", "-fwrapv", "-fno-strict-aliasing", "-g"]
WRAPPED = ("psx_call", "psx_syscall", "psx_events", "psx_read_slow", "psx_write_slow")
MOST_CONSTANTS = 96


def digest(files: list[Path]) -> str:
    return hashlib.sha256(b"".join(hashlib.sha256(f.read_bytes()).digest() for f in sorted(files))).hexdigest()[:10]


def compiler() -> str:
    cc = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise SystemExit("no C compiler found: install gcc or clang, or set CC")
    return cc


def run(command: list) -> None:
    result = subprocess.run([str(c) for c in command], capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f"{' '.join(str(c) for c in command[:6])} ...\n{result.stdout[:2000]}{result.stderr[:4000]}")
    if result.stderr.strip():
        print(result.stderr, file=sys.stderr)


def out_of_date(source: Path, target: Path) -> bool:
    """is an object older than anything it was made from, or made from something else?"""
    note = target.with_suffix(".d")
    if not target.is_file() or not note.is_file():
        return True
    made, parts = target.stat().st_mtime, note.read_text(encoding="utf-8").replace("\\\n", " ").partition(":")[2]
    names = re.split(r"(?<!\\)\s+", parts.strip())
    if names[0].replace("\\ ", " ") != str(source):
        return True
    for name in names:
        source = Path(name.replace("\\ ", " "))
        if not source.is_file() or source.stat().st_mtime > made:
            return True
    return False


def kept_objects() -> Path:
    """Where objects are kept by what they are made of, for every checkout on this computer. What nobody has used for two
    weeks goes; the whole folder may be deleted at any time."""
    folder = Path(os.environ.get("PSYQ_PORT_CACHE") or Path.home() / ".cache" / "psyq-recomp-port")
    folder.mkdir(parents=True, exist_ok=True)
    cleaned = folder / "cleaned"
    now = time.time()
    if not cleaned.is_file() or now - cleaned.stat().st_mtime > 24 * 3600:
        cleaned.touch()
        for f in folder.glob("*/*.o"):
            if now - f.stat().st_mtime > 14 * 24 * 3600:
                f.unlink(missing_ok=True)
    return folder


def compile_all(jobs: list[tuple[Path, Path, list]]) -> None:
    """[(source, object, flags)], those that are out of date. A source that comes out of the preprocessor as it did before, here
    or in another checkout, is not compiled again: most changes to a header are nothing to most files."""
    jobs = [job for job in jobs if out_of_date(job[0], job[1])]
    if not jobs:
        return
    cc, kept = compiler(), kept_objects()
    version = subprocess.run([cc, "--version"], capture_output=True, text=True).stdout

    def one(job):
        source, target, flags = job
        flags = [str(f) for f in (*FLAGS, *flags)]
        target.parent.mkdir(parents=True, exist_ok=True)
        mine = f"{target.name}.{os.getpid()}"                           # another process may be at the same
        part, note = target.with_name(mine), target.with_name(mine + ".d")
        text = subprocess.run([cc, *flags, "-E", "-P", "-MMD", "-MF", str(note), "-MT", "it", str(source)], capture_output=True)
        counts = [f for i, f in enumerate(flags) if f != "-I" and (not i or flags[i - 1] != "-I")]
        name = hashlib.sha256(repr((version, counts, text.returncode)).encode() + text.stdout).hexdigest()
        same = kept / name[:2] / f"{name}.o"
        if text.returncode or not same.is_file():
            run([cc, *flags, "-c", source, "-o", part])
            same.parent.mkdir(exist_ok=True)
            copy_of = same.with_name(f"{name}.{os.getpid()}")
            shutil.copyfile(part, copy_of)
            os.replace(copy_of, same)
        else:
            shutil.copyfile(same, part)
            os.utime(same)
        os.replace(note, target.with_suffix(".d"))
        os.replace(part, target)
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 2) as pool:
        list(pool.map(one, jobs))


class Watch:
    """The numbers that functions and natives go by in the calls and in the checker, and the build in the work folder."""

    def __init__(self, program: Program, flow: Flow):
        self.program, self.flow = program, flow
        edition = program.edition
        own, switches = set(program.own), set(edition.switches)
        self.natives = sorted(k for k in program.natives if k not in own or k in switches)
        kept = set(self.natives)
        self.functions = sorted({*program.own, *program.replaced} - kept)
        self.number = {k: i for i, k in enumerate(self.functions)}
        # By content: checkouts of the toolkit that differ can work in the same folder without rebuilding all the time.
        # The same goes for checkouts of the game whose settings differ, or what they take for its own code.
        runtime = KIT / "runtime"
        made_by = digest([runtime / "psx.h", *(KIT / "recomp").rglob("*.py")]) + json.dumps(self.config(), sort_keys=True)
        self.folder = program.game.work / edition.name / f"watched-{hashlib.sha256(made_by.encode()).hexdigest()[:10]}"
        self.programs = self.folder / f"programs-{digest([*HERE.glob('*.[ch]'), *runtime.glob('*.[ch]'), *program.game.sources()])}"

    # ---- the recompiled code ------------------------------------------------------------------------------------

    def config(self, functions: bool = True) -> dict:
        """the game's recompiler settings with everything of interest going through the spy: what is native, and the game's
        own functions or not"""
        p, config = self.program, copy.deepcopy(self.program.config)
        config["overrides"], config["overlay_overrides"] = {}, {}
        if functions:                                                   # capture.c calls the hooks and wrappers itself
            config["wrappers"], config["overlay_wrappers"] = {}, {}
            config.pop("hooks", None)
            config.pop("overlay_hooks", None)
        config.pop("known", None)
        kinds = [("overrides", self.natives, "spy_n"), ("wrappers", self.functions if functions else (), "spy_w")]
        for kind, keys, prefix in kinds:
            for i, key in enumerate(keys):
                table = config[kind] if not key >> 32 else \
                    config[f"overlay_{kind}"].setdefault(p.overlay_files[(key >> 32) - 1][0], {})
                table[f"0x{key & MASK:08x}"] = f"{prefix}{i}"
        return config

    def constants(self, key: int) -> list[int]:
        """the numbers a function compares with, for the checker to try"""
        p, found = self.program, {}
        for k in (key, *(to for to in p.calls(key) if to is not None)):
            image = p.image(k)
            for a in p.functions[k].body:
                insn = image.insn(a)
                if insn is None or insn.kind != isa.ALU:
                    continue
                if insn.op in ("slti", "sltiu") or (insn.op in ("addiu", "ori") and insn.rs == 0 and insn.rt):
                    found.setdefault(insn.imm & MASK if insn.op != "ori" else insn.uimm)
                elif insn.op in ("andi", "xori"):
                    found.setdefault(insn.uimm)
                elif insn.op == "lui" and not 0x8000 <= insn.uimm <= 0x801F:
                    found.setdefault(insn.uimm << 16)
        return list(found)[:MOST_CONSTANTS]

    def takes(self, key: int) -> int:
        given = self.flow.given(key)
        return sum(1 << i for i in range(4) if 4 + i in given) | sum(1 << (4 + (at - 16) // 4)
                                                                    for at in self.flow.given_on_stack(key) if at < 48)

    def table(self) -> str:
        """spy_table.c"""
        p, config = self.program, self.program.config
        hooks, wrappers = ({**{int(a, 16): n for a, n in config.get(kind, {}).items()},
                            **{p.modules.index(emit.overlay_id(o)) << 32 | int(a, 16): n
                               for o, table in config.get(f"overlay_{kind}", {}).items() for a, n in table.items()}}
                           for kind in ("hooks", "wrappers"))
        strays = [p.show(k) for k in (*hooks, *wrappers) if k not in self.number]
        if strays:
            raise SystemExit(f"hooks or wrappers of functions that are not the game's own: {', '.join(strays)}")
        out = ["/* Written by tools/port/build.py: do not edit, and never commit. */\n#include \"spy.h\"\n\n"
               "#ifdef SPY_REPLAY\n#define REAL(name) 0\n#else\n#define REAL(name) name\n"]
        out += [f"void {n}(psx_cpu *c);\n" for n in sorted({*(p.natives[k] for k in self.natives), *hooks.values()})]
        out += [f"void {n}(psx_cpu *c, psx_func original, uint32_t entry);\n" for n in sorted(set(wrappers.values()))]
        out.append("#endif\n")
        for i in range(len(self.natives)):
            out.append(f"void spy_n{i}(psx_cpu *c);\nvoid spy_n{i}(psx_cpu *c) {{ spy_call_native(c, {i}); }}\n")
        for i in range(len(self.functions)):
            out.append(f"void spy_w{i}(psx_cpu *c, psx_func original, uint32_t entry);\n"
                       f"void spy_w{i}(psx_cpu *c, psx_func original, uint32_t entry) {{ (void)entry; spy_enter(c, original, {i}); }}\n")
        out.append("const spy_native spy_natives[] = {\n")
        for k in self.natives:
            out.append(f"    {{0x{k & MASK:08X}u, {k >> 32}, \"{p.natives[k]}\", REAL({p.natives[k]}), "
                       f"{int(k in p.edition.switches)}, 0x{self.takes(k):x}, {int(k in p.edition.shows)}}},\n")
        out.append(f"    {{0}}\n}};\nconst unsigned spy_native_count = {len(self.natives)};\nspy_function spy_functions[] = {{\n")
        for k in self.functions:
            hook, wrapper = (f"REAL({table[k]})" if k in table else "0" for table in (hooks, wrappers))
            out.append(f"    {{0x{k & MASK:08X}u, {k >> 32}, \"{p.show(k)}\", {hook}, {wrapper}, 0, 0, 0}},\n")
        out.append(f"    {{0}}\n}};\nconst unsigned spy_function_count = {len(self.functions)};\nconst spy_shape spy_shapes[] = {{\n")
        constants, (_, addresses, loads) = [], self.flow.addresses
        memory = {address: 1 + argument for address, argument in p.edition.gives_memory}
        for k in self.functions:
            body, results, mine = p.functions[k].body, self.flow.results(k), self.constants(k)
            stacked = max((at + 4 for at in self.flow.given_on_stack(k)), default=16)
            gte = sum(1 << (r - DATA) for r in results if DATA <= r < CTRL)
            control = sum(1 << (r - CTRL) for r in results if CTRL <= r < CTRL + 31)
            out.append(f"    {{0x{min(body):08X}u, 0x{max(body) + 4:08X}u, 0x{self.takes(k):x}, 0x{addresses[k]:x}, {stacked}, "
                       f"{(1 + self.flow.only_pointed_at(k)) * (V0 in results)}, "
                       f"0x{gte:x}u, 0x{control:x}u, {len(constants)}, {len(mine)}, {self.flow.own_stack(k)}, {memory.get(k, 0)}}},\n")
            constants += mine
        out.append("    {0}\n};\nconst uint32_t spy_constants[] = {\n")
        out += ["    " + " ".join(f"{c}u," for c in constants[i:i + 12]) + "\n" for i in range(0, len(constants), 12)]
        loads = sorted({a for _, a in loads})
        out.append("    0u};\nconst uint32_t spy_address_loads[] = {\n")
        out += ["    " + " ".join(f"0x{a:08X}u," for a in loads[i:i + 10]) + "\n" for i in range(0, len(loads), 10)]
        out.append("    0u};\n" f"const unsigned spy_address_load_count = {len(loads)};\n")
        out.append(f"const uint32_t spy_image[2] = {{0x{p.image(0).base:08X}u, 0x{p.image(0).end:08X}u}};\n")
        regions = sorted({base for _, _, base in p.overlay_files})
        out.append("const uint32_t spy_overlay_regions[] = {" + "".join(f"0x{r:08X}u, " for r in regions) + "0};\n")
        return "".join(out)

    def _recompiled(self, folder: Path, settings: dict, options: list) -> Path:
        """the C that the recompiler writes with these settings, in `folder`/generated"""
        p, generated = self.program, folder / "generated"
        config = json.dumps(settings, indent=1, sort_keys=True)
        parts = [config.encode(), p.edition.exe_sha256.encode(), repr([str(o) for o in options]).encode()]
        parts += [Path(path).read_bytes() for _, path, _ in p.overlay_files]
        parts += [f.read_bytes() for f in sorted((KIT / "recomp").rglob("*.py"))]
        if "--port" in options:                                         # the headers, and which functions are in C
            port = options[options.index("--port") + 1]
            parts += [f.read_bytes() for f in (*sorted(port.glob("*.h")), *sorted(port.glob("*.c")), HERE / "glue.py")]
        stamp = hashlib.sha256(b"\0".join(hashlib.sha256(x).digest() for x in parts)).hexdigest()
        note = folder / "generated.stamp"
        if not note.is_file() or note.read_text() != stamp:
            write_if_changed(folder / "config.json", config)
            command = [sys.executable, "-B", KIT / "recomp" / "psxrecomp.py", p.exe, "--out", generated,
                       "--config", folder / "config.json", "--no-comments", "--per-file", "60", *options]
            for name, path, base in p.overlay_files:
                command += ["--overlay", f"{name}={path}@{base:#x}"]
            run(command)
            note.write_text(stamp)
        return generated

    def written_table(self) -> Path:
        """spy_table.c, which only changes with the game, its settings and the tools"""
        p, edition = self.program, self.program.edition
        parts = [digest([*HERE.glob("*.py"), *(KIT / "recomp").rglob("*.py")]), json.dumps(p.config, sort_keys=True),
                 edition.exe_sha256, repr(edition.code), repr(edition.switches), repr(edition.shows), repr(edition.gives_memory)]
        path = self.programs / f"spy_table-{hashlib.sha256(''.join(parts).encode()).hexdigest()[:10]}.c"
        if not path.is_file():
            write_if_changed(path, self.table())
        return path

    def objects(self, free: bool = False) -> list[Path]:
        """the watched game, compiled; `free`: its code takes no time"""
        folder = self.folder / "free" if free else self.folder
        generated = self._recompiled(folder, self.config(), ["--blocks", *(["--free"] if free else [])])
        flags = ["-DPSX_SPY", *(["-DPSX_FREE"] if free else []), "-O1", "-w", "-I", KIT / "runtime", "-I", generated]
        jobs = [(s, folder / "obj" / f"{s.stem}.o", flags) for s in sorted(generated.glob("*.c"))]
        compile_all(jobs)
        return [o for _, o, _ in jobs]

    # ---- the programs ----------------------------------------------------------------------------------------------

    def capturer(self, free: bool = False) -> Path:
        """the headless runner that captures calls; `free`: of a run as `runs` plays it"""
        return self._runner("capture", WRAPPED, free)

    def seer(self) -> Path:
        """the one that only notes which parts of the game's code a run goes through"""
        return self._runner("seen", ())

    def _runner(self, name: str, wrapped: tuple, free: bool = False) -> Path:
        kind = "-free" if free else ""
        runtime, build, shared = KIT / "runtime", self.programs / f"{name}{kind}", self.programs / f"runner{kind}"
        objects = self.objects(free)
        flags = ["-O2", *(["-DPSX_FREE"] if free else []), "-I", runtime, "-I", HERE,
                 "-I", (self.folder / "free" if free else self.folder) / "generated"]
        jobs = [(s, shared / f"{s.parent.name}_{s.stem}.o", flags) for s in self.program.game.sources()]
        jobs += [(s, build / f"{s.stem}.o", [*flags, "-Wall"]) for s in (HERE / f"{name}.c", self.written_table())]
        compile_all(jobs)
        program = build / name
        link(program, [*objects, *(o for _, o, _ in jobs)],
             ["-rdynamic", *(f"-Wl,--wrap={n}" for n in wrapped)])
        return program

    def checker(self, folder: Path | None = None, port: Path | None = None) -> Path:
        """The program that replays calls, with the C of `port` and the glue in `folder`, or without any."""
        runtime, build = KIT / "runtime", self.programs / "check"
        objects = self.objects()
        table = self.written_table()
        flags = ["-O2", "-DSPY_REPLAY", "-I", runtime, "-I", HERE]
        jobs = [(HERE / "check.c", build / "check.o", [*flags, "-Wall"]), (runtime / "gte.c", build / "gte.o", flags),
                (table, build / f"{table.stem}.o", flags),
                *((s, build / f"{s.stem}.o", [*flags, "-Wall"]) for s in (runtime / "port.c", *sorted(runtime.glob("psyq*.c"))))]
        compile_all(jobs)
        objects += [o for _, o, _ in jobs]
        if port is None:
            none = build / "none.c"
            write_if_changed(none, '#include "port.h"\n#include "spy.h"\nconst port_entry port_entries[] = {{0, 0, 0, 0}};\n'
                                   "const port_shape port_shapes[] = {{0}};\n"
                                   "const port_type port_types[] = {{0}};\nconst port_field port_fields[] = {{0}};\n"
                                   "const port_datum port_data[] = {{0}};\nconst port_range port_ranges[] = {{0}};\n"
                                   "const port_limit port_limits[] = {{0}};\nconst unsigned port_range_count = 0, port_limit_count = 0;\n"
                                   "const uint32_t port_gone[] = {0};\nconst unsigned port_gone_count = 0;\n"
                                   "const unsigned port_entry_count = 0, port_shape_count = 0, port_type_count = 1, port_datum_count = 0;\n")
            jobs, program = [(none, build / "none.o", flags)], build / "distill"
        else:
            flags = ["-O1", "-Wall", "-Wextra", "-Wno-unused-parameter", "-DSPY_REPLAY", "-I", runtime, "-I", port, "-I", folder, "-I", HERE]
            jobs = [(s, folder / "obj" / f"{s.stem}.o", flags)
                    for s in (*sorted(port.glob("*.c")), folder / "port_glue.c", folder / "port_shapes.c")]
            program = folder / "check"
        compile_all(jobs)
        link(program, [*objects, *(o for _, o, _ in jobs)], [])
        return program


    # ---- whole runs -------------------------------------------------------------------------------------------------

    def follower(self, symbols, port: Path | None, folder: Path) -> Path:
        """The headless runner that writes down all that the game does to the outside: all recompiled, or with the C of `port`.
        Once that has all that the game calls, nothing is recompiled for it. Code takes no virtual time in either."""
        runtime, p = KIT / "runtime", self.program
        natives = {key: f"spy_n{i}" for i, key in enumerate(self.natives)}
        # A self-contained subsystem may call only native libraries even
        # though the executable still boots through recompiled code.
        entry = p.programs[0].image.entry
        if port and (entry in symbols.ported or entry in natives) and not not_there_yet(symbols, natives)[1]:
            generated = folder / "whole"
            places = [Place(name, base, Path(path).stat().st_size) for name, path, base in p.overlay_files]
            for name, text in whole(symbols, natives, places).items():
                write_if_changed(generated / name, text)
        else:
            generated = self._recompiled(folder, self.config(functions=port is None), ["--free", *(["--port", port] if port else [])])
        # What the headers say of the native functions has to be the same for both, or the notes cannot be compared.
        write_if_changed(folder / "native_shapes.c", shapes(symbols, set(self.natives)))
        write_if_changed(folder / "names" / "port_names.h", names_header(symbols))
        named = ["-I", folder / "names", "-I", symbols.folder]
        flags = ["-O2", "-DPSX_FREE", "-I", runtime, "-I", generated, "-I", HERE]
        jobs = [(s, folder / "obj" / f"{s.stem}.o", ["-O1", "-w", *flags[1:]])
                for s in sorted(generated.glob("*.c")) if s.name != "port_glue.c"]
        jobs += [(s, folder / "obj" / f"{s.parent.name}_{s.stem}.o", flags) for s in p.game.sources()]
        if port:                                                        # what the project adds to the game's own C
            jobs += [(s, folder / "obj" / f"{s.parent.name}_{s.stem}.o", [*flags, "-I", port]) for s in p.game.added()]
        jobs += [(HERE / "follow.c", folder / "obj" / "follow.o", [*flags, "-Wall", "-D_GNU_SOURCE"]),
                 (self.written_table(), folder / "obj" / "spy_table.o", flags),
                 (folder / "native_shapes.c", folder / "obj" / "native_shapes.o", [*flags, *named])]
        if port:
            jobs += [(s, folder / "obj" / f"port_{s.stem}.o", [*flags, "-I", port])
                     for s in (*sorted(port.glob("*.c")), generated / "port_glue.c")]
        elif (symbols.folder / "allowed.c").is_file():
            jobs.append((symbols.folder / "allowed.c", folder / "obj" / "port_allowed.o", [*flags, *named]))
        compile_all(jobs)
        program = folder / "follow"
        link(program, [o for _, o, _ in jobs], ["-rdynamic", *(f"-Wl,--wrap={n}" for n in ("psx_call", "psx_events"))])
        return program


def link(program: Path, objects: list[Path], flags: list) -> None:
    if program.is_file() and program.stat().st_mtime >= max(o.stat().st_mtime for o in objects):
        return
    names = program.with_suffix(".objects")
    part = program.with_name(f"{program.name}.{os.getpid()}")
    write_if_changed(names, "".join(f'"{o.as_posix()}"\n' for o in objects))
    run([compiler(), f"@{names}", *flags, "-o", part, "-lm"])
    os.replace(part, program)


def watch(game, edition) -> Watch:
    program = Program(game, edition)
    return Watch(program, Flow(program))
