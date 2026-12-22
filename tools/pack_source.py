"""Pack a port's source with its pinned toolkit inside, which GitHub's own archives leave out.

    pack_source.py REPOSITORY NAME VERSION FOLDER       writes FOLDER/NAME-VERSION-source.zip and .tar.gz

It packs the commit that is checked out, not the files lying there. The same commit always gives the same archives.
"""
from __future__ import annotations

import gzip
import io
from pathlib import Path
import subprocess
import sys
import tarfile
import time
import zipfile


def git(folder: Path, *arguments) -> bytes:
    return subprocess.run(["git", "-C", str(folder), *arguments], check=True, stdout=subprocess.PIPE).stdout


def collect(folder: Path, commit: str, prefix: str, files: dict):
    with tarfile.open(fileobj=io.BytesIO(git(folder, "archive", "--format=tar", commit))) as archive:
        for member in archive:
            if member.isfile():
                files[prefix + member.name] = (archive.extractfile(member).read(), 0o775 if member.mode & 0o100 else 0o664)
            elif not member.isdir():
                raise SystemExit(f"{prefix}{member.name} is neither a file nor a folder")


def main():
    if len(sys.argv) != 5:
        raise SystemExit(__doc__)
    root, folder = Path(sys.argv[1]).resolve(), Path(sys.argv[4])
    top, files = f"{sys.argv[2]}-{sys.argv[3]}-source", {}
    when = int(git(root, "log", "-1", "--format=%ct"))
    toolkit = git(root, "ls-tree", "HEAD", "psyq-recomp").split()[2].decode()
    collect(root, "HEAD", "", files)
    collect(root / "psyq-recomp", toolkit, "psyq-recomp/", files)
    folder.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(folder / f"{top}.zip", "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name, (data, mode) in sorted(files.items()):
            info = zipfile.ZipInfo(f"{top}/{name}", time.gmtime(when)[:6])
            info.compress_type, info.create_system, info.external_attr = zipfile.ZIP_DEFLATED, 3, (0o100000 | mode) << 16
            archive.writestr(info, data)
    with (folder / f"{top}.tar.gz").open("wb") as raw, gzip.GzipFile("", "wb", 9, raw, mtime=when) as packed:
        with tarfile.open(fileobj=packed, mode="w", format=tarfile.PAX_FORMAT) as archive:
            for name, (data, mode) in sorted(files.items()):
                info = tarfile.TarInfo(f"{top}/{name}")
                info.size, info.mtime, info.mode = len(data), when, mode
                archive.addfile(info, io.BytesIO(data))
    print(f"{top}: {len(files)} files, toolkit {toolkit[:7]}")


if __name__ == "__main__":
    main()
