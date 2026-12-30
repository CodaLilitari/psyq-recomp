"""Package an offline Linux x64 launcher from a port's explicit source list.

Run it on Ubuntu 22.04. What it builds needs the C library (glibc) of the system it was built on or a newer one, so
the oldest supported system has to build it. That system provides the C headers and start files (libc6-dev and
libgcc-11-dev); tools/linux/build_sdl3.sh makes SDL3. Everything is compiled by the LLVM release that also goes in the
package, where it compiles the player's game. The build takes no game image, installed game or generated code as input.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import gzip
import json
import os
from pathlib import Path
import re
import subprocess
import tarfile
import time

import psxhost
from psxpackage import (KIT, add_wheels, copy, digest, engine_units, helper_sources, launcher_notices, own_launcher, port_units,
                        program_sources, run, seal, shared_payload, write)

LINUX = KIT / "tools/linux"
PYTHON = ("cpython-3.13.18+20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
          "ff74eb4cbfedf13968cb04545b4626bbcd1c05bf976f7dbaa625cb5143ef44b7")
LLVM = ("llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64.tar.xz",
        "7f4e94c4c3a22644d55d161c15c3c0cb4aae2373a83af87e460bb8c0af7058be")
SDL = "3.4.22"
SDL_SOURCE = (f"SDL3-{SDL}.tar.gz", "60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427")
GLIBC = (2, 35)
# The compiler: name in the archive, name in the package. Setup compiles C and links libraries, nothing else.
COMPILER = {"bin/clang-23": "bin/clang", "bin/lld": "bin/ld.lld", "LICENSE.TXT": "LICENSE.TXT",
            "lib/libLLVM.so.23.1": "lib/libLLVM.so.23.1", "lib/libclang-cpp.so.23.1": "lib/libclang-cpp.so.23.1"}
HEADERS = re.compile(r"lib/clang/23/include/(stdint|stddef|__stddef_\w+)\.h")
BUILD_ONLY = re.compile(r"lib/clang/23/include/[\w/]+\.h|bin/llvm-objdump")
# The parts of Python's library that setup, updates and the MCP adapter never load.
UNUSED = re.compile(r"(test|idlelib|tkinter|turtledemo|ensurepip|site-packages|pydoc_data|curses|sqlite3|dbm|__phello__"
                    r"|config-[^/]*)/|turtle\.py|lib-dynload/(_tkinter|_curses|_sqlite3|_dbm|_test|_xxtest|_ctypes_test"
                    r"|_codecs_|readline|xx)")


def members(archive: Path, expected: tuple[str, str]):
    """The regular files of a pinned archive, without its top folder: (name, executable, contents)."""
    if digest(archive) != expected[1]:
        raise ValueError(f"Expected {expected[0]} with SHA-256 {expected[1]}")
    with tarfile.open(archive) as source:
        for member in source:
            name = member.name.partition("/")[2]
            if member.isreg() and name and ".." not in Path(name).parts:
                yield name, bool(member.mode & 0o100), source.extractfile(member)


def store(path: Path, stream, executable=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("xb") as output:
        while block := stream.read(1024 * 1024):
            output.write(block)
    path.chmod(0o755 if executable else 0o644)


def dependencies(app: Path, work: Path, args) -> Path:
    """Put the compiler, Python and SDL3 in the package. Returns the folder of the compiler that builds the rest."""
    llvm = work / "llvm"
    for name, executable, stream in members(args.compiler, LLVM):
        if name in COMPILER or HEADERS.fullmatch(name) or BUILD_ONLY.fullmatch(name):
            store(llvm / name, stream, executable)
            if name in COMPILER or HEADERS.fullmatch(name):
                copy(llvm / name, app / "cc" / COMPILER.get(name, name))
    for name in ("bin/clang", "bin/ld.lld"):
        (app / "cc" / name).chmod(0o755)
    (llvm / "bin/clang").symlink_to("clang-23")
    (llvm / "bin/ld.lld").symlink_to("lld")
    copy(LINUX / "include/string.h", app / "cc/include/string.h")

    for name, executable, stream in members(args.python, PYTHON):
        library = name.removeprefix("lib/python3.13/")
        if name == "bin/python3.13":
            store(app / "python/bin/python3", stream, True)
        elif library != name and not UNUSED.match(library):
            store(app / "python" / name, stream)
    copy(LINUX / "python-licenses.txt", app / "notices/Python.txt")

    version = (args.sdl / "include/SDL3/SDL_version.h").read_text(encoding="utf-8")
    found = ".".join(re.search(rf"define SDL_{part}_VERSION\s+(\d+)", version)[1] for part in ("MAJOR", "MINOR", "MICRO"))
    if found != SDL:
        raise ValueError(f"Expected SDL {SDL} at {args.sdl}, not {found}")
    copy(args.sdl / "lib/libSDL3.so.0", app / "engine/libSDL3.so.0")
    copy(args.sdl / "share/licenses/SDL3/LICENSE.txt", app / "notices/SDL3.txt")
    return llvm


class Build:
    """The commands that make the engine and the launcher."""

    def __init__(self, llvm: Path, work: Path, sdl: Path, prefixes: dict[Path, str]):
        self.work, self.sdl, self.tools = work, sdl, llvm / "bin"
        self.env = {k: v for k, v in os.environ.items() if k not in psxhost.FOREIGN}
        self.flags = ["-O2", "-isystem", sdl / "include",
                      *[f"-ffile-prefix-map={path}={name}" for path, name in prefixes.items()]]

    def run(self, tool, *arguments) -> str:
        done = subprocess.run([self.tools / tool, *arguments], cwd=self.work, env=self.env, timeout=300,
                              stdout=subprocess.PIPE, text=True, check=True)
        return done.stdout

    def compile(self, source: Path, output: Path, *options):
        flags = self.flags if source.suffix == ".c" else []
        self.run("clang", *psxhost.LINUX_FLAGS, *flags, *options, "-c", source, "-o", output)

    def link(self, output: Path, *inputs):
        """Link with this system's own C library."""
        self.run("clang", "--no-default-config", "--target=x86_64-linux-gnu", "-fuse-ld=lld", "-no-pie", "-s",
                 "-Wl,-z,now", "-Wl,-z,relro", *inputs, "-L", self.sdl / "lib", "-lSDL3", "-lm", "-o", output)

    def imports(self, path: Path) -> dict[str, tuple[str, str]]:
        """What a finished file takes from the C library: name -> (version, F for a function or O for data)."""
        lines = self.run("llvm-objdump", "-T", path).splitlines()
        found = [re.fullmatch(r"\S+\s+\w*?([FO ]?)\s+\*UND\*\s+\S+\s+\(?(GLIBC_[\d.]+)\)?\s+(\S+)", line) for line in lines]
        return {m[3]: (m[2], m[1]) for m in found if m}

    def glibc(self, path: Path) -> tuple[int, ...]:
        """The newest C library that a finished file asks for."""
        return max((tuple(map(int, version[6:].split("."))) for version, _ in self.imports(path).values()), default=(0,))


def c_library_names(engine: Path, build: Build, wanted: dict[str, tuple[str, str]]):
    """A library of the names in `wanted` with nothing behind them, to link against in place of the real one."""
    code, script = ["        .text"], {}
    for name, (version, kind) in sorted(wanted.items()):
        script.setdefault(version, []).append(name)
        if kind == "O":
            code += [f"        .globl {name}", f"        .type {name}, @object", f"        .size {name}, 8",
                     "        .data", f"{name}: .quad 0", "        .text"]
        else:
            code += [f"        .globl {name}", f"        .type {name}, @function", f"{name}: hlt"]
    source, versions, output = build.work / "names.s", build.work / "names.map", engine / psxhost.C_LIBRARY
    write(source, "\n".join([*code, '        .section .note.GNU-stack, "", @progbits']))
    write(versions, "\n".join(f"{version} {{ global: {'; '.join(names)}; }};" for version, names in sorted(script.items())))
    build.compile(source, build.work / "names.o")
    build.run("ld.lld", "-shared", "-soname", "libc.so.6", f"--version-script={versions}", "-o", output, build.work / "names.o")
    output.chmod(0o644)


def compile_units(build: Build, units, *options):
    """Compiles {object file: (source, folders with headers)}."""
    def compile_one(item):
        output, (source, folders) = item
        build.compile(source, output, *options, "-std=c11", "-fwrapv", "-fno-strict-aliasing", "-fno-direct-access-external-data",
                      *[part for path in (KIT / "runtime", *folders) for part in ("-I", path)])

    with ThreadPoolExecutor(max_workers=os.cpu_count() or 2) as pool:
        list(pool.map(compile_one, units.items()))


def starts(program: Path, env):
    """Whether a player gets as far as to ask for a game"""
    usage = subprocess.run([program], env=env, capture_output=True, text=True)
    if usage.returncode != 64 or not usage.stderr.startswith("usage: play"):
        raise RuntimeError(f"{program.name} does not start: exit {usage.returncode} {usage.stderr[-300:]}")


def build_ports(root: Path, app: Path, build: Build, runtime, ports):
    """The finished programs of games that are all C"""
    for target, port in ports.items():
        folder = build.work / f"port-{target}"
        units = {folder / name: unit for name, unit in port_units(root, runtime, port, folder / "generated").items()}
        compile_units(build, units, "-DPSYQ_PORT_ONLY=1")
        build.link(app / "engine" / target, "-rdynamic", "-Wl,-rpath,$ORIGIN", *units)
        starts(app / "engine" / target, build.env)
        print(f"Built {target}, all of it from {len(units)} sources.", flush=True)


def build_engine(root: Path, app: Path, build: Build, runtime, sources):
    units, targets = engine_units(root, runtime, sources)
    engine = app / "engine"
    compile_units(build, {engine / name: (source, []) for name, source in units.items()})
    build.compile(LINUX / "start.s", engine / "start.o")
    write(engine / "objects.json", json.dumps(targets, indent=2))

    # Link each program without a game, first with this system's C library to see what it takes from there, then the
    # way setup will, with the tools in the package. Both have to start and ask for the same.
    game = build.work / "game.c"
    game.write_text('#include "psx.h"\nconst psx_function recomp_functions[1];\nconst unsigned recomp_function_count = 0;\n'
                    "const psx_overlay *const recomp_overlays[1];\nconst unsigned recomp_overlay_count = 0;\n", encoding="ascii")
    setup = psxhost.Compiler(app, build.work)
    subprocess.run(setup.compile(game.name), cwd=build.work, env=setup.env, check=True)
    wanted, programs = {}, {}
    for target, names in targets.items():
        programs[target] = build.work / f"{target}-here"
        build.link(programs[target], "-rdynamic", f"-Wl,-rpath,{build.sdl / 'lib'}", "game.o", *[engine / name for name in names])
        wanted.update(build.imports(programs[target]))
    wanted = {name: entry for name, entry in wanted.items() if name != "__cxa_finalize"}
    c_library_names(engine, build, wanted)
    copy(engine / psxhost.SDL, build.work / psxhost.SDL)
    for target in targets:
        player = build.work / f"{target}-player"
        subprocess.run(setup.link(target, player, [game.name]), cwd=build.work, env=setup.env, check=True)
        ours = build.imports(player)
        if set(ours) - set(wanted) or any(ours[name] != wanted[name] for name in ours):
            raise ValueError(f"{target}: the linked player takes something else from the C library")
        for program in (programs[target], player):
            starts(program, setup.env)
    print(f"Compiled {len(units)} native objects for {len(targets)} targets, with {len(wanted)} names of the C library.", flush=True)


def build_launcher(root: Path, folder: Path, title: str, build: Build):
    """The port's own launcher.c, or this toolkit's with the port's look."""
    source, look = (root / "launcher/launcher.c", root / "launcher") if own_launcher(root) else (
        LINUX / "launcher.c", root / "launcher/linux")
    build.compile(source, build.work / "launcher.o", "-std=gnu23", "-Wall", "-Wextra", "-Werror",
                  f"--embed-dir={look}", "-I", look, "-I", LINUX)
    build.link(folder / title, build.work / "launcher.o", "-Wl,-rpath,$ORIGIN/app/engine")
    launcher_notices(folder)
    copy(look / "Start here.txt", folder / "Start here.txt")


def pack(folder: Path, dest: Path, stamp: int):
    def clean(info):
        info.uid = info.gid = 0
        info.uname = info.gname = ""
        info.mtime = stamp
        info.mode = 0o755 if info.isdir() or info.mode & 0o100 else 0o644
        return info
    with dest.open("xb") as raw, gzip.GzipFile("", "wb", 9, raw, mtime=stamp) as packed:
        with tarfile.open(fileobj=packed, mode="w", format=tarfile.PAX_FORMAT) as archive:
            for path in [folder, *sorted(folder.rglob("*"))]:
                archive.add(path, path.relative_to(folder.parent).as_posix(), recursive=False, filter=clean)


def package(root, title, runtime, sources, extras, args, work, helpers=(), programs=(), region="-US", ports=None, wheels=()):
    folder = work / title
    app = folder / "app"
    llvm = dependencies(app, work, args)
    add_wheels(wheels, "linux", args.downloads, app, app / "python/lib/python3.13/site-packages")
    build = Build(llvm, work, args.sdl, {KIT: "psyq-recomp", root: "port", work: "work"})
    shared_payload(root, title, sources, extras, app, region)
    build_engine(root, app, build, runtime, sources)
    build_ports(root, app, build, runtime, ports or {})
    for name, path, define in helper_sources(root, helpers):
        build.compile(path, work / (name + ".o"), "-std=c11", "-fwrapv", define)
        build.run("clang", "--no-default-config", "--target=x86_64-linux-gnu", "-fuse-ld=lld", "-no-pie", "-s",
                  "-Wl,-z,now", "-Wl,-z,relro", work / (name + ".o"), "-o", app / "engine" / name)
    for name, paths, define in program_sources(root, programs):
        target = app / "engine" / name
        if target.exists():
            raise ValueError(f"Duplicate native program {name}")
        objects = []
        for i, source in enumerate(paths):
            obj = work / f"program-{name}-{i}.o"
            build.compile(source, obj, "-std=c11", "-I", root / "src", define)
            objects.append(obj)
        build.link(target, *objects, "-Wl,-rpath,$ORIGIN")
    build_launcher(root, folder, title, build)
    seal(app)
    for path in [folder / title, *(app / "engine").iterdir(), *(app / "cc").rglob("*")]:
        if path.is_file() and path.read_bytes()[:4] == b"\x7fELF" and build.glibc(path) > GLIBC:
            raise ValueError(f"{path.name} needs glibc {'.'.join(map(str, build.glibc(path)))}. Build on an older system.")
    links = [path for path in folder.rglob("*") if path.is_symlink()]
    if links:
        raise ValueError(f"Expected regular files only, not {links[0]}")
    dest = args.out / f"{title}{region}-linux-x64.tar.gz"
    pack(folder, dest, int(os.environ.get("SOURCE_DATE_EPOCH") or time.time()))
    line = digest(dest) + "  " + dest.name
    write(args.out / "SHA256SUMS.txt", line)
    print(line, flush=True)


def main(root, title, runtime, sources, extras, *, helpers=(), programs=(), region="-US", ports=None, wheels=()):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--downloads", type=Path, required=True,
                        help=f"folder with {PYTHON[0]} and {LLVM[0]} (tools/get_build_tools.py)")
    parser.add_argument("--sdl", type=Path, required=True, help=f"SDL {SDL} installed by tools/linux/build_sdl3.sh")

    def build(args, work):
        args.sdl, args.python, args.compiler = args.sdl.resolve(), args.downloads / PYTHON[0], args.downloads / LLVM[0]
        package(root.resolve(), title, runtime, sources, extras, args, work, helpers, programs, region, ports, wheels)
    run(parser, build)
