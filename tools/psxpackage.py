"""Package an offline Windows x64 launcher from a port's explicit source list.

Adapted from Coda's OpenMKSF tools/package_windows.py. See windows/OpenMKSF.
The package build takes no game image, installed game or generated code as input.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

KIT = Path(__file__).resolve().parents[1]
WINDOWS = KIT / "tools/windows"
PYTHON = ("python-3.13.15-embed-amd64.zip", "d1f04d990aee1253d8569e8e5104e30fa9f5fa830899f14843448872d936a2cf")
SDL = ("SDL3-devel-3.4.2-VC.zip", "fd4c60400634df13a86b69432b22b32f23bccd6a2f4c6a34b42b471c65eb4fd2")
LLVM = ("llvm-mingw-20261215-ucrt-x86_64.zip", "3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797")
CSC = Path(os.environ.get("SystemRoot", "C:/Windows")) / "Microsoft.NET/Framework64/v4.0.30319/csc.exe"
RECOMP = ("recomp/__init__.py recomp/psxrecomp.py recomp/mips/__init__.py recomp/mips/isa.py "
          "recomp/mips/emit.py recomp/mips/analysis.py tools/psxdisc.py tools/psxruns.py").split()
HEADERS = "psx.h runtime.h runner.h agent.h devices.h net.h cdda.h png_io.h gpu_hw.h gpu_hw_shaders.h".split()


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


def build_engine(root, app, work, runtime, sources):
    """Compile the runtime once. Link only the callbacks for the selected executable."""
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

    def compile_one(item):
        name, source = item
        if source.suffix != ".c" or not any(source.resolve().is_relative_to(p) for p in (root / "src", KIT / "runtime")):
            raise ValueError(f"Expected a native source file for {name}")
        command = [app / "cc/bin/clang.exe", "-std=c11", "-O2", "-fwrapv", "-fno-strict-aliasing",
                   "-D_CRT_SECURE_NO_WARNINGS", "-I", KIT / "runtime", "-I", work / "include",
                   "-ffile-prefix-map=" + str(KIT) + "=psyq-recomp", "-ffile-prefix-map=" + str(root) + "=port",
                   "-c", source, "-o", app / "engine" / name]
        subprocess.run(command, cwd=work, timeout=180, check=True)
    with ThreadPoolExecutor(max_workers=3) as pool:
        list(pool.map(compile_one, units.items()))
    write(app / "engine/objects.json", json.dumps(targets, indent=2))
    print(f"Compiled {len(units)} native objects for {len(targets)} targets.", flush=True)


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


def include_updater(app, title, tag):
    if not re.fullmatch(r"[A-Za-z][A-Za-z0-9-]{0,62}", title) or not re.fullmatch(r"v\d+\.\d+\.\d+", tag):
        raise ValueError("Specify a project name and a stable vMAJOR.MINOR.PATCH release")
    source = (KIT / "tools/psxupdate.py").read_text(encoding="utf-8")
    marker = '\nPROJECT = ""\n'
    if source.count(marker) != 1:
        raise ValueError("Unexpected updater project marker")
    write(app / "psxupdate.py", source.replace(marker, f'\nPROJECT = "{title}"\n'))
    write(app / "release.txt", tag)
    write(app / "edition.txt", title)


def prepare_payload(root, title, runtime, sources, extras, work, args):
    folder, launch = work / title, root / "launcher"
    app = folder / "app"
    dependencies(app, work, args)
    build_engine(root, app, work, runtime, sources)
    for source, label in [(root, title), (KIT, "psyq-recomp"), (WINDOWS / "OpenMKSF", "OpenMKSF")]:
        for filename in ("LICENSE", "LICENSE-ADDENDUM.md", "NOTICE"):
            copy(source / filename, app / "notices" / label / filename)
    for name in RECOMP + ["runtime/" + h for h in HEADERS]:
        copy(KIT / name, app / "psyq-recomp" / name)
    copy(KIT / "tools/psxmcp.py", app / "psxmcp.py")
    for name in ("disc_setup.py", "setup_game.py", "agent.json"):
        copy(launch / name, app / name)
    for name in ("data/disc-us.json", "data/runs-us.json", "tools/build_headless.py", *extras):
        if not name.endswith((".tsv", ".json", ".py", ".txt")) or not (root / name).resolve().is_relative_to(root):
            raise ValueError(f"Invalid project file {name}")
        copy(root / name, app / name)
    for target in sources:
        copy(root / f"config/{target}.json", app / f"config/{target}.json")
    include_updater(app, title, (launch / "release.txt").read_text(encoding="ascii").strip())
    records = sorted((p.relative_to(app).as_posix(), digest(p)) for p in app.rglob("*") if p.is_file())
    write(app / "version.txt", hashlib.sha256(json.dumps(records).encode()).hexdigest())
    return folder


def package(root, title, define, runtime, sources, extras, work, args):
    folder = prepare_payload(root, title, runtime, sources, extras, work, args)
    launch = root / "launcher"
    build_gui(launch, folder, work, title, define)
    copy(launch / "Start here.txt", folder / "Start here.txt")
    dest = args.out / (title + "-US-win64.zip")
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


def main(root, title, define, runtime, sources, extras):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--python-zip", type=Path, required=True, help=PYTHON[0])
    parser.add_argument("--sdl", type=Path, required=True, help=SDL[0])
    parser.add_argument("--compiler", type=Path, required=True, help=LLVM[0])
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
        package(root.resolve(), title, define, runtime, sources, extras, Path(temp), args)
