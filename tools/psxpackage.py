"""Package an offline Windows x64 launcher from a port's explicit source list.

Adapted from Coda's OpenMKSF tools/package_windows.py. See windows/OpenMKSF.
The package build takes no game image, installed game or generated code as input.
psxpackage_linux.py makes the Linux package and shares the parts that are the same.

A port whose launcher is launcher/launcher.c, one program for both systems written with linux/ui.h, can have this
package built on Linux too. One with a launcher/Launcher.cs needs Windows for its C# compiler.

A game that is recompiled is compiled on the player's computer, from his own copy: for those in `sources` the package has
the engine's object files and a compiler. A game that is all C (docs/port.md, "All of it in C") needs none of that. Those
in `ports` are in the package as finished programs, app/engine/TARGET(.exe), and all that setup does is to take the
game's files from the player's disc.

A port whose own tools need more than Python's standard library names what in `wheels`: see WHEELS below.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import dataclasses
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

KIT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(KIT))
from recomp import psxport  # noqa: E402
WINDOWS = KIT / "tools/windows"
PYTHON = ("python-3.13.15-embed-amd64.zip", "d1f04d990aee1253d8569e8e5104e30fa9f5fa830899f14843448872d936a2cf")
SDL = ("SDL3-devel-3.4.2-VC.zip", "fd4c60400634df13a86b69432b22b32f23bccd6a2f4c6a34b42b471c65eb4fd2")
LLVM = ("llvm-mingw-20261215-ucrt-x86_64.zip", "3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797")
CSC = Path(os.environ.get("SystemRoot", "C:/Windows")) / "Microsoft.NET/Framework64/v4.0.30319/csc.exe"
# Python packages that a port's own tools may ask for by name (`wheels`), for the Python in the package: where PyPI keeps
# the files under https://files.pythonhosted.org/packages/, and their hashes.
WHEELS = {
    "numpy": {
        "windows": ("f3/ec/100f2b1794ede74a9b3d7ec6b9736927f56713414c1dfe19ab6c383494bf/numpy-2.5.3-cp313-cp313-win_amd64.whl",
                    "71cad2b2a7451ab79d8f5e71b453485b6775963d5cf794179144a7463fe6e8ec"),
        "linux": ("3a/1b/3b16a9bc514a440a7a0883684111dcb1ef1aee960af2ca95da8fc775f124/"
                  "numpy-2.5.3-cp313-cp313-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl",
                  "a5fa86b80fd24bcd1aff83ad23be44ea323de3f787be8f8b15d4a65621e25321")},
    "pillow": {
        "windows": ("d7/ed/1b16fb66a37e1b9e41370b93b2c614c7da761a5b2a41dc333f7af4639962/pillow-13.0.0-cp313-cp313-win_amd64.whl",
                    "9dda0788a9932776a75d8bcc020076edc308ce2508b51f6739a45e3158b3fc42"),
        "linux": ("ef/fe/f5cdaa2d1c4086e757430f368c271a58ee29cfe7378e7ae7b9d964015c25/"
                  "pillow-13.0.0-cp313-cp313-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl",
                  "5f56499c1a74d2b862beb0c33b8016f99d095858455df9d21583bbbc1c15b582")},
}
# What only their developers need.
WHEEL_LEFTOVERS = re.compile(r"(.*/)?(tests|include|f2py|sboms)/.*|.*\.(pyi|pxd|a|lib|h)")
# Headers that building on Windows needs besides those of the smaller compiler (windows/llvm-mingw-files.txt), which the
# package has for setup: the first two for the engine's failure.h, the others for a port's sources and programs.
MORE_HEADERS = ("signal.h", "pthread_signal.h", "errno.h", "fcntl.h", "math.h")
RECOMP = ("recomp/__init__.py recomp/psxrecomp.py recomp/system12.py recomp/mips/__init__.py recomp/mips/isa.py "
          "recomp/mips/emit.py recomp/mips/analysis.py tools/psxdisc.py tools/psxruns.py tools/psxhost.py").split()
HEADERS = "psx.h runtime.h runner.h agent.h devices.h net.h cdda.h png_io.h audio_pack.h gpu_hw.h gpu_hw_shaders.h".split()


@dataclasses.dataclass(frozen=True)
class Port:
    """A game that is all C. Paths are relative to the project."""
    config: str                                             # the native functions: config/GAME.json
    sources: tuple[str, ...]                                # of src/, such as "added/remains.c"
    overlays: tuple[tuple[str, int, int], ...] = ()         # name, bytes and load address of each
    folder: str = "port"                                    # its own C and its headers


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            sha.update(block)
    return sha.hexdigest()


def copy(source, dest):
    dest.parent.mkdir(exist_ok=True, parents=True)
    shutil.copyfile(source, dest)


def write(path, value):
    path.parent.mkdir(exist_ok=True, parents=True)
    path.write_text(value.rstrip() + "\n", encoding="utf-8", newline="\n")


def extract(z, member, dest):
    dest.parent.mkdir(exist_ok=True, parents=True)
    with z.open(member) as source, dest.open("xb") as output:
        shutil.copyfileobj(source, output)


def dependencies(app, work, args):
    for src, (name, expected) in ((args.compiler, LLVM), (args.python_zip, PYTHON), (args.sdl, SDL)):
        if digest(src) != expected:
            raise ValueError(f"Expected {name} with SHA-256 {expected}")
    with zipfile.ZipFile(args.python_zip) as z:
        z.extractall(app / "python")
    with zipfile.ZipFile(args.compiler) as z:
        for name in (WINDOWS / "llvm-mingw-files.txt").read_text(encoding="utf-8").splitlines():
            if not name or ".." in Path(name).parts or Path(name).anchor:
                raise ValueError("Invalid compiler archive path")
            extract(z, LLVM[0][:-4] + "/" + name, app / "cc" / name)
    copy(WINDOWS / "llvm-mingw-wrapper-LICENSE.txt", app / "cc/llvm-mingw-wrapper-LICENSE.txt")
    with zipfile.ZipFile(args.sdl) as z:
        prefix = "SDL3-3.4.2/"
        for name in ("SDL3.dll", "SDL3.lib"):
            extract(z, prefix + "lib/x64/" + name, app / "engine" / name)
        extract(z, prefix + "LICENSE.txt", app / "notices/SDL3.txt")
        for name in z.namelist():
            if name.startswith(prefix + "include/SDL3/") and name.endswith(".h"):
                extract(z, name, work / name[len(prefix):])


def add_wheels(names, system, downloads, app, place):
    """Put the Python packages `names` in `place`, where the package's own Python finds them, and their licences in notices/."""
    for name in names:
        source, expected = WHEELS[name][system]
        wheel = downloads / source.rpartition("/")[2]
        if digest(wheel) != expected:
            raise ValueError(f"Expected {wheel.name} with SHA-256 {expected}")
        with zipfile.ZipFile(wheel) as z:
            for member in z.namelist():
                if ".." in Path(member).parts or Path(member).is_absolute():
                    raise ValueError(f"Invalid path in {wheel.name}")
                if member.endswith("/") or WHEEL_LEFTOVERS.fullmatch(member):
                    continue
                extract(z, member, place / member)
                if licence := re.fullmatch(r"[^/]+\.dist-info/licenses/(.+)", member):
                    extract(z, member, app / "notices" / name / licence[1])


def engine_units(root, runtime, sources):
    """The object files to compile, {name: source}, and those of each executable. The runtime is compiled once."""
    units = {"rt_" + Path(name).stem + ".o": KIT / "runtime" / name for name in runtime}
    common = list(units)
    targets = {}
    for target, filenames in sources.items():
        objects = common.copy()
        for name in filenames:
            obj = "port_" + name.removesuffix(".c").replace("/", "_") + ".o"
            path = root / "src" / name
            if units.setdefault(obj, path) != path:
                raise ValueError(f"Object name collision at {name}")
            objects.append(obj)
        targets[target] = objects
    for name, source in units.items():
        if source.suffix != ".c" or not any(source.resolve().is_relative_to(p) for p in (root / "src", KIT / "runtime")):
            raise ValueError(f"Expected a native source file for {name}")
    return units, targets


def port_units(root, runtime, port, generated):
    """What a game that is all C is compiled from, {object: (source, folders with headers)}. What lies between its C and the
    runtime is written to `generated`."""
    config = json.loads((root / port.config).read_text(encoding="utf-8"))
    places = [psxport.glue.Place(name, base, size) for name, size, base in port.overlays]
    folder = root / port.folder
    psxport.write_files(generated, psxport.files(folder, config, places)[1])
    units, _ = engine_units(root, runtime, {"": [name for name in port.sources if "/" not in name]})
    units = {name: (source, []) for name, source in units.items()}
    here = [generated, folder]
    for name in port.sources:
        if "/" in name:
            units[f"src_{name.removesuffix('.c').replace('/', '_')}.o"] = root / "src" / name, here
    units |= {f"game_{path.stem}.o": (path, here) for path in (*sorted(folder.glob("*.c")), *sorted(generated.glob("*.c")))}
    for name, (source, _) in units.items():
        if source.suffix != ".c" or not source.is_file():
            raise ValueError(f"Expected a source file for {name}")
    return units


def windows_compiler(app, work, args):
    """The command of the clang that builds for Windows: the one in the package, or on Linux the same release there."""
    if os.name == "nt":
        return [app / "cc/bin/clang.exe"]
    from psxpackage_linux import LLVM as HOSTED
    if digest(args.downloads / HOSTED[0]) != HOSTED[1]:
        raise ValueError(f"Expected {HOSTED[0]} with SHA-256 {HOSTED[1]}")
    folder = work / "llvm"
    folder.mkdir()
    subprocess.run(["tar", "-xf", args.downloads / HOSTED[0], "-C", folder, "--strip-components=1",
                    *[f"--exclude=*/{cpu}-w64-mingw32" for cpu in ("aarch64", "armv7", "i686")]], check=True)
    return [folder / "bin/clang", "--target=x86_64-w64-mingw32"]


def compile_units(root, work, compiler, units):
    """Compiles {object file: (source, folders with headers)}."""
    def compile_one(item):
        output, (source, folders) = item
        command = [*compiler, "-std=c11", "-O2", "-fwrapv", "-fno-strict-aliasing",
                   "-D_CRT_SECURE_NO_WARNINGS", *[part for path in (KIT / "runtime", work / "include", *folders) for part in ("-I", path)],
                   "-ffile-prefix-map=" + str(KIT) + "=psyq-recomp", "-ffile-prefix-map=" + str(root) + "=port",
                   "-ffile-prefix-map=" + str(work) + "=work", "-c", source, "-o", output]
        subprocess.run(command, cwd=work, timeout=180, check=True)
    with ThreadPoolExecutor(max_workers=max(3, os.cpu_count() or 1)) as pool:
        list(pool.map(compile_one, units.items()))


def build_engine(root, app, work, runtime, sources, compiler):
    units, targets = engine_units(root, runtime, sources)
    compile_units(root, work, compiler, {app / "engine" / name: (source, []) for name, source in units.items()})
    write(app / "engine/objects.json", json.dumps(targets, indent=2))
    print(f"Compiled {len(units)} native objects for {len(targets)} targets.", flush=True)


def build_ports(root, app, work, runtime, ports, compiler):
    """The finished programs of games that are all C"""
    for target, port in ports.items():
        folder = work / f"port-{target}"
        units = {folder / name: unit for name, unit in port_units(root, runtime, port, folder / "generated").items()}
        compile_units(root, work, [*compiler, "-DPSYQ_PORT_ONLY=1"], units)
        names = folder / "objects.txt"                      # there are more of them than Windows takes in a command
        write(names, "\n".join(f'"{path.as_posix()}"' for path in units))
        subprocess.run([*compiler, "-s", "-o", app / "engine" / (target + ".exe"), f"@{names}", app / "engine/SDL3.lib", "-lws2_32"],
                       cwd=work, timeout=180, check=True)
        print(f"Built {target}, all of it from {len(units)} sources.", flush=True)


def build_gui(launcher, folder, work, title, define):
    helper, icon = work / "MakeIcon.exe", work / "app.ico"
    csc = [CSC, "/nologo", "/platform:x64", "/optimize+", "/codepage:65001",
           "/r:System.Drawing.dll", "/define:" + define]
    subprocess.run([*csc, "/target:exe", "/out:" + str(helper), launcher / "MakeIcon.cs"],
                   cwd=work, check=True, timeout=60)
    subprocess.run([helper, icon], cwd=work, check=True, timeout=30)
    subprocess.run([*csc, "/target:winexe", "/r:System.Windows.Forms.dll",
                    "/win32manifest:" + str(launcher / "Launcher.manifest"), "/win32icon:" + str(icon),
                    "/out:" + str(folder / (title + ".exe")), launcher / "Launcher.cs"],
                   cwd=work, check=True, timeout=60)


def build_launcher(root, folder, title, work, compiler):
    """The port's launcher.c. SDL3.dll is in app/engine, not beside it, so it loads when the launcher asks for it."""
    launch = root / "launcher"
    write(work / "launcher.rc", '1 ICON "launcher.ico"')
    copy(launch / "icon.ico", work / "launcher.ico")
    subprocess.run([compiler[0].with_name("llvm-windres"), "--target=x86_64-w64-mingw32", "launcher.rc", "launcher.o"],
                   cwd=work, check=True, timeout=60)
    subprocess.run([*compiler, "-std=gnu23", "-O2", "-Wall", "-Wextra", "-Werror", "-s", "-municode", "-mwindows",
                    "-isystem", work / "include", "-I", KIT / "tools/linux", f"--embed-dir={launch}",
                    "-ffile-prefix-map=" + str(KIT) + "=psyq-recomp", "-ffile-prefix-map=" + str(root) + "=port",
                    launch / "launcher.c", "launcher.o", folder / "app/engine/SDL3.lib", "-ldelayimp",
                    "-loleacc", "-loleaut32", "-lole32", "-luuid",
                    "-Wl,-Xlink=/delayload:SDL3.dll", "-o", folder / (title + ".exe")],
                   cwd=work, check=True, timeout=180)


def launcher_notices(folder):
    """The licences of what linux/ui.h puts in a launcher."""
    text = (KIT / "tools/linux/stb_truetype.h").read_text(encoding="utf-8")
    write(folder / "app/notices/stb_truetype.txt", text[text.index("This software is available under 2 licenses"):
                                                        text.rindex("---", 0, text.rindex("*/"))].strip("- \n"))
    copy(KIT / "tools/linux/Inter-OFL.txt", folder / "app/notices/Inter.txt")


def include_updater(app, title, tag, region):
    if (not re.fullmatch(r"[A-Za-z][A-Za-z0-9-]{0,62}", title) or not re.fullmatch(r"v\d+\.\d+\.\d+", tag)
            or not re.fullmatch(r"(-[A-Z]{2})?", region)):
        raise ValueError("Specify a project name and a stable vMAJOR.MINOR.PATCH release")
    source = (KIT / "tools/psxupdate.py").read_text(encoding="utf-8")
    for marker, value in (('\nPROJECT = ""\n', title), ('\nREGION = "-US"\n', region)):
        if source.count(marker) != 1:
            raise ValueError("Unexpected updater project marker")
        source = source.replace(marker, f'\n{marker.split()[0]} = "{value}"\n')
    write(app / "psxupdate.py", source)
    write(app / "release.txt", tag)
    write(app / "edition.txt", title)


def mixed_payload(root, app, extras):
    """Optional hand-written C for the local compiler alongside its translated units."""
    wanted = [name for name in extras if name.startswith("port/")]
    if not wanted:
        return
    for name in wanted:
        source = (root / name).resolve()
        if (not re.fullmatch(r"port/[a-zA-Z_]\w*\.[ch]", name)
                or name in ("port/port_glue.c", "port/port_names.h") or source.parent != root.resolve() / "port"
                or source != root.resolve() / name or not source.is_file()):
            raise ValueError(f"Invalid C port file {name}")
    for name in ("runtime/port.h", "runtime/psyq.h", "tools/port/__init__.py", "tools/port/program.py", "tools/port/glue.py"):
        copy(KIT / name, app / "psyq-recomp" / name)
    for name in wanted:
        copy(root / name, app / name)


def shared_payload(root, title, sources, extras, app, region):
    """What the packages for both systems contain."""
    launch = root / "launcher"
    owners = {"OpenMKSF": WINDOWS / "OpenMKSF", "psyq-recomp": KIT, title: root}
    for label, source in owners.items():
        for filename in ("LICENSE", "LICENSE-ADDENDUM.md", "NOTICE"):
            copy(source / filename, app / "notices" / label / filename)
    for name in RECOMP + ["runtime/" + h for h in HEADERS]:
        copy(KIT / name, app / "psyq-recomp" / name)
    for path in [launch / "disc_setup.py", launch / "setup_game.py", *sorted(launch.glob("*.tsv"))]:
        copy(path, app / path.name)
    if (launch / "agent.json").is_file():
        copy(launch / "agent.json", app / "agent.json")
        copy(KIT / "tools/psxmcp.py", app / "psxmcp.py")
    mixed_payload(root, app, extras)
    for name in ("data/disc-us.json", "data/runs-us.json", "tools/build_headless.py", *extras):
        if name.startswith("port/"):
            continue
        if not name.endswith((".tsv", ".json", ".py", ".txt")) or not (root / name).resolve().is_relative_to(root):
            raise ValueError(f"Invalid project file {name}")
        copy(root / name, app / name)
    for target in sources:
        copy(root / f"config/{target}.json", app / f"config/{target}.json")
    include_updater(app, title, (launch / "release.txt").read_text(encoding="ascii").strip(), region)


def seal(app):
    """Write the digest of everything in the package. The updater and the installed game are checked against it."""
    records = sorted((p.relative_to(app).as_posix(), digest(p)) for p in app.rglob("*") if p.is_file())
    write(app / "version.txt", hashlib.sha256(json.dumps(records).encode()).hexdigest())


def helper_sources(root, helpers):
    """Compile optional setup utilities on the build host, never from the player's files."""
    for name, source, define in helpers:
        path = (root / "src" / source).resolve()
        if (not re.fullmatch("[a-z][a-z0-9_]+", name) or not re.fullmatch("[A-Z][A-Z0-9_]+", define)
                or path.suffix != ".c" or not path.is_relative_to((root / "src").resolve())):
            raise ValueError(f"Invalid setup helper {name}")
        yield name, path, "-D" + define


def program_sources(root, programs):
    """Independent SDL applications. No runtime, guest objects or player media."""
    src = (root / "src").resolve()
    seen = set()
    for name, sources, define in programs:
        if (not re.fullmatch("[a-z][a-z0-9_-]{1,62}", name) or name in seen
                or not re.fullmatch("[A-Z][A-Z0-9_]*", define) or not sources or isinstance(sources, str)):
            raise ValueError(f"Invalid native program {name}")
        paths = [(src / source).resolve() for source in sources]
        if (not paths or len(set(paths)) != len(paths)
                or any(p.suffix != ".c" or not p.is_relative_to(src) or not p.is_file() for p in paths)):
            raise ValueError(f"Invalid native sources for {name}")
        seen.add(name)
        yield name, paths, "-D" + define


def development_headers(work, archive):
    """MORE_HEADERS, for the build only. dependencies() has verified the archive."""
    if os.name == "nt":
        with zipfile.ZipFile(archive) as z:
            for header in MORE_HEADERS:
                extract(z, LLVM[0][:-4] + "/include/" + header, work / "include" / header)


def build_programs(root, app, work, programs, compiler):
    for name, paths, define in program_sources(root, programs):
        target = app / "engine" / (name + ".exe")
        if target.exists():
            raise ValueError(f"Duplicate native program {name}")
        subprocess.run([*compiler, "-std=c11", "-O2", "-s", "-D_CRT_SECURE_NO_WARNINGS",
                        "-I", root / "src", "-I", work / "include", define, "-Wl,--subsystem,windows",
                        "-ffile-prefix-map=" + str(root) + "=port", *paths, app / "engine/SDL3.lib", "-o", target],
                       cwd=work, timeout=180, check=True)


def prepare_payload(root, title, runtime, sources, extras, work, args, compiler, helpers=(), programs=(), region="-US", ports=None):
    folder = work / title
    app = folder / "app"
    development_headers(work, args.compiler)
    build_engine(root, app, work, runtime, sources, compiler)
    build_ports(root, app, work, runtime, ports or {}, compiler)
    shared_payload(root, title, sources, extras, app, region)
    for name, path, define in helper_sources(root, helpers):
        subprocess.run([*compiler, "-std=c11", "-O2", "-fwrapv", "-s", define,
                        "-ffile-prefix-map=" + str(root) + "=port", path, "-o", app / "engine" / (name + ".exe")],
                       cwd=work, timeout=120, check=True)
    build_programs(root, app, work, programs, compiler)
    if own_launcher(root):
        launcher_notices(folder)
    seal(app)
    return folder


def own_launcher(root):
    return (root / "launcher/launcher.c").is_file()


def package(root, title, define, runtime, sources, extras, work, args, helpers=(), programs=(), region="-US", ports=None, wheels=()):
    launch, app = root / "launcher", work / title / "app"
    dependencies(app, work, args)
    add_wheels(wheels, "windows", args.python_zip.parent, app, app / "python")     # its python313._pth names this folder
    compiler = windows_compiler(app, work, args)
    folder = prepare_payload(root, title, runtime, sources, extras, work, args, compiler, helpers, programs, region, ports)
    if own_launcher(root):
        build_launcher(root, folder, title, work, compiler)
    else:
        build_gui(launch, folder, work, title, define)
    copy(launch / "Start here.txt", folder / "Start here.txt")
    dest = args.out / f"{title}{region}-win64.zip"
    with zipfile.ZipFile(dest, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for path in sorted(folder.rglob("*")):
            if path.is_file():
                z.write(path, path.relative_to(work).as_posix())
    with zipfile.ZipFile(dest) as z:
        if z.testzip() is not None:
            raise IOError("Release ZIP failed CRC validation")
    line = digest(dest) + "  " + dest.name
    write(args.out / "SHA256SUMS.txt", line)
    print(line, flush=True)


def run(parser, build):
    """Parse the arguments and call `build(args, work)` in a temporary folder outside all checkouts."""
    parser.add_argument("--scratch", type=Path, help="Existing directory for temporary compiler files")
    parser.add_argument("--out", type=Path, required=True, help="New directory outside all checkouts")
    args = parser.parse_args()
    args.out = args.out.resolve()
    scratch = (args.scratch or args.out).resolve()
    for path in (args.out, scratch):
        if any((p / ".git").exists() for p in (path, *path.parents)):
            parser.error("Use build directories outside all Git checkouts")
    args.out.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(prefix="pack-", dir=scratch) as temp:
        os.environ["TEMP"] = os.environ["TMP"] = temp
        build(args, Path(temp))


def main(root, title, define, runtime, sources, extras, *, helpers=(), programs=(), region="-US", ports=None, wheels=()):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--downloads", type=Path, help="folder with the three files below, and on Linux what "
                        "psxpackage_linux.py takes (tools/get_build_tools.py)")
    files = {"python_zip": PYTHON, "sdl": SDL, "compiler": LLVM}
    for name, (file, _) in files.items():
        parser.add_argument("--" + name.replace("_", "-"), type=Path, help=file)

    def build(args, work):
        for name, (file, _) in files.items():
            if getattr(args, name) is None:
                if args.downloads is None:
                    parser.error("Give --downloads, or all of --python-zip, --sdl and --compiler")
                setattr(args, name, args.downloads / file)
        package(root.resolve(), title, define, runtime, sources, extras, work, args, helpers, programs, region, ports, wheels)
    run(parser, build)
