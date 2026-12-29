"""Check for a stable release and install its package for this system beside the current one.

The launcher owns opt-in and asks permission for each individual installation.
The interaction follows OpenMKGold's docs/updates.md. This helper never starts
a downloaded program, reads game files or sends local settings to GitHub.
"""
from __future__ import annotations

import argparse
import contextlib
from dataclasses import dataclass
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import ssl
import stat
import sys
import tarfile
import tempfile
import time
import urllib.parse
import urllib.request
import zipfile
import zlib

# psxpackage fixes the repository at build time, and what the names of the files have for a region. A checkout has no
# update feed.
PROJECT = ""
REGION = "-US"
APP = Path(__file__).resolve().parent
MAX_METADATA = 2 * 1024**2
MAX_DOWNLOAD = 512 * 1024**2
MAX_PAYLOAD = 2 * 1024**3
MAX_MEMBERS = 8192
REQUIRED = (
    "Start here.txt", "app/edition.txt", "app/release.txt", "app/version.txt",
    "app/setup_game.py", "app/disc_setup.py", "app/psxupdate.py",
    "app/data/disc-us.json", "app/psyq-recomp/recomp/psxrecomp.py",
)


@dataclass(frozen=True)
class System:
    """What differs between the packages for Windows and Linux."""
    name: str
    package: str                # what follows the project's name and region in the file on GitHub
    suffix: str                 # of the launcher
    required: tuple[str, ...]


WINDOWS = System("Windows", "-win64.zip", ".exe", (
    "app/python/python.exe", "app/engine/objects.json", "app/engine/SDL3.dll", "app/cc/bin/clang.exe"))
LINUX = System("Linux", "-linux-x64.tar.gz", "", (
    "app/python/bin/python3", "app/engine/libSDL3.so.0", "app/cc/bin/clang", "app/cc/bin/ld.lld"))
HOST = WINDOWS if os.name == "nt" else LINUX
# Where Linux distributions keep the certificates that HTTPS needs. Python's own build only looks in Debian's place.
CERTIFICATES = ("/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem",
                "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", "/etc/ssl/cert.pem")


def version(tag: str) -> tuple[int, ...]:
    number = r"(?:0|[1-9][0-9]{0,5})"
    if not isinstance(tag, str) or not re.fullmatch(rf"v{number}\.{number}\.{number}", tag):
        raise ValueError("Expected a stable vMAJOR.MINOR.PATCH release.")
    return tuple(int(part) for part in tag[1:].split("."))


def installed() -> str:
    if not re.fullmatch(r"[A-Za-z][A-Za-z0-9-]{0,62}", PROJECT):
        raise ValueError("Use the updater from a packaged release.")
    if (APP / "edition.txt").read_text(encoding="ascii").strip() != PROJECT:
        raise ValueError("This installation's edition does not match its updater.")
    tag = (APP / "release.txt").read_text(encoding="ascii").strip()
    version(tag)
    return tag


class ReleaseRedirects(urllib.request.HTTPRedirectHandler):
    """Allow GitHub to redirect downloads to its HTTPS release storage."""
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        target = urllib.parse.urlsplit(newurl)
        if (req.host == "api.github.com" or target.scheme != "https" or target.netloc not in {
                "release-assets.githubusercontent.com", "objects.githubusercontent.com",
                "github-releases.githubusercontent.com"}):
            raise ValueError("Unexpected redirect while checking or downloading the release.")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def fetch(url: str, timeout: int):
    request = urllib.request.Request(url, headers={"User-Agent": f"{PROJECT}-{HOST.name}-updater"})
    handlers = [ReleaseRedirects()]
    if HOST is LINUX and "SSL_CERT_FILE" not in os.environ:
        found = next((path for path in CERTIFICATES if os.path.isfile(path)), None)
        handlers.append(urllib.request.HTTPSHandler(context=ssl.create_default_context(cafile=found)))
    return urllib.request.build_opener(*handlers).open(request, timeout=timeout)


def data_folder() -> Path:
    """Where programs keep the current user's files. The same as psxhost.data_folder."""
    if HOST is WINDOWS:
        base = Path(os.environ["LOCALAPPDATA"])
        if not base.is_absolute():
            raise ValueError("The local application data folder is unavailable.")
        return base
    folder = os.environ.get("XDG_DATA_HOME", "")
    return Path(folder) if os.path.isabs(folder) else Path.home() / ".local/share"


def latest(current: str) -> tuple[str, str, int, str] | None:
    repo = f"CodaLilitari/{PROJECT}"
    with fetch(f"https://api.github.com/repos/{repo}/releases/latest", 8) as response:
        data = response.read(MAX_METADATA + 1)
    if len(data) > MAX_METADATA:
        raise ValueError("Unexpectedly large release metadata.")
    release = json.loads(data)
    if not isinstance(release, dict) or release.get("draft") is not False or release.get("prerelease") is not False:
        raise ValueError("GitHub did not return a published stable release.")
    tag = release.get("tag_name")
    if version(tag) <= version(current):
        return None

    filename = PROJECT + REGION + HOST.package
    url = f"https://github.com/{repo}/releases/download/{tag}/{filename}"
    assets = release.get("assets")
    if not isinstance(assets, list):
        raise ValueError("Missing release assets.")
    matches = [item for item in assets if isinstance(item, dict) and item.get("name") == filename]
    if len(matches) != 1 or matches[0].get("state") != "uploaded":
        raise ValueError(f"Expected exactly one completed {filename} upload.")
    asset = matches[0]
    if asset.get("browser_download_url", url) != url:
        raise ValueError("Unexpected release download URL.")
    size, checksum = asset.get("size"), asset.get("digest")
    if type(size) is not int or not 0 < size <= MAX_DOWNLOAD:
        raise ValueError(f"Invalid {HOST.name} release size.")
    if not isinstance(checksum, str) or not re.fullmatch(r"sha256:[a-f0-9]{64}", checksum):
        raise ValueError("Missing or invalid release SHA-256.")
    return tag, url, size, checksum[7:]


def destination(tag: str) -> Path:
    return APP.parent.parent / f"{PROJECT}-{tag}"


def check(force: bool) -> str:
    current = installed()
    stamp = data_folder() / PROJECT / "us" / "last-update-check"
    if not force and stamp.is_file() and 0 <= time.time() - stamp.stat().st_mtime < 86400:
        return "SKIP"
    release = latest(current)
    stamp.parent.mkdir(exist_ok=True, parents=True)
    stamp.touch()
    if release is None:
        return "CURRENT"
    tag = release[0]
    if os.path.lexists(destination(tag)):
        if force:
            raise FileExistsError(f"The update folder already exists. Check {destination(tag)}.")
        return "SKIP"
    return "UPDATE " + tag


def download(path: Path, url: str, size: int, checksum: str) -> None:
    sha = hashlib.sha256()
    remaining = size
    deadline = time.monotonic() + 300
    with fetch(url, 30) as response, path.open("xb") as output:
        while True:
            block = response.read(min(remaining + 1, 256 * 1024))
            if time.monotonic() > deadline:
                raise TimeoutError("Release download exceeded five minutes.")
            if not block:
                break
            if len(block) > remaining:
                raise ValueError("Download exceeds the published file size.")
            output.write(block)
            sha.update(block)
            remaining -= len(block)
    if remaining or sha.hexdigest() != checksum:
        raise ValueError("Download size or SHA-256 does not match the GitHub release.")


def valid_part(part: str) -> bool:
    if (not part or len(part) > 255 or part.endswith((" ", ".")) or part.casefold() == ".git"
            or re.search(r'[\x00-\x1f<>:"\\|?*]', part)):
        return False
    base = part.split(".", 1)[0].rstrip(" ").upper()
    return not re.fullmatch(r"CON|CONIN\$|CONOUT\$|PRN|AUX|NUL|(?:COM|LPT)[1-9¹²³]", base)


@dataclass
class Member:
    """A file or folder in a package."""
    name: str
    size: int
    folder: bool
    executable: bool
    plain: bool                 # neither a link, a device nor encrypted
    source: object


class Package:
    """A release's ZIP or tar.gz, read the same way."""

    def __init__(self, path: Path):
        self.archive = zipfile.ZipFile(path) if HOST is WINDOWS else tarfile.open(path, "r:gz")

    def close(self):
        self.archive.close()

    def members(self) -> list[Member]:
        found = []
        if HOST is LINUX:
            for item in self.archive:
                if len(found) == MAX_MEMBERS + 1:
                    break
                found.append(Member(item.name + "/" * item.isdir(), item.size, item.isdir(), bool(item.mode & 0o100),
                                    item.type in (tarfile.REGTYPE, tarfile.DIRTYPE) and item.sparse is None, item))
            return found
        for item in self.archive.infolist():
            folder, kind = item.is_dir(), stat.S_IFMT(item.external_attr >> 16)
            allowed = stat.S_IFDIR if folder else stat.S_IFREG
            plain = (kind in (0, allowed) and not item.flag_bits & 1 and not item.external_attr & 0x400
                     and (folder or not item.external_attr & 0x10))
            found.append(Member(item.orig_filename, item.file_size, folder, False, plain, item))
        return found

    def open(self, member: Member):
        return self.archive.extractfile(member.source) if HOST is LINUX else self.archive.open(member.source)

    def text(self, member: Member) -> str:
        with self.open(member) as stream:
            return stream.read(128).decode("ascii").strip()


def inspect_members(package: Package) -> dict[str, Member]:
    """Validate the entire tree before creating files in a fresh staging folder."""
    members = package.members()
    if not 0 < len(members) <= MAX_MEMBERS:
        raise ValueError("Unexpected number of release files.")
    files, seen = {}, set()
    total = 0
    for member in members:
        parts = member.name.removesuffix("/").split("/")
        if len(parts) > 32 or parts[0] != PROJECT or not all(map(valid_part, parts)) or not member.plain:
            raise ValueError("Invalid archive name or file attributes.")
        relative = "/".join(parts[1:])
        key = relative.casefold()
        if key in seen:
            raise ValueError("Duplicate release path.")
        seen.add(key)
        if member.folder:
            if member.size or (relative and parts[1] != "app"):
                raise ValueError("Unexpected folder in the release.")
            continue
        if not (relative.startswith("app/") or relative in {PROJECT + HOST.suffix, "Start here.txt"}):
            raise ValueError("Unexpected release file.")
        total += member.size
        if total > MAX_PAYLOAD:
            raise ValueError("Unpacked release exceeds the size limit.")
        files[relative] = member
    for name in (*REQUIRED, *HOST.required, PROJECT + HOST.suffix):
        if name not in files or not files[name].size:
            raise ValueError(f"Missing or empty release file: {name}")
    return files


def unpack(path: Path, staging: Path, tag: str) -> None:
    records = []
    with contextlib.closing(Package(path)) as package:
        files = inspect_members(package)
        for name, expected in (("app/edition.txt", PROJECT), ("app/release.txt", tag)):
            if files[name].size > 128 or package.text(files[name]) != expected:
                raise ValueError(f"Incorrect package marker: {name}")
        if files["app/version.txt"].size > 128:
            raise ValueError("Invalid package version digest.")
        staging.mkdir()
        for name, member in files.items():
            target = staging / name
            target.parent.mkdir(exist_ok=True, parents=True)
            sha = hashlib.sha256()
            with package.open(member) as src, target.open("xb") as dst:
                while chunk := src.read(256 * 1024):
                    dst.write(chunk)
                    sha.update(chunk)
                if dst.tell() != member.size:
                    raise ValueError("Incomplete archive member.")
            if member.executable:
                target.chmod(0o755)
            if name.startswith("app/") and name != "app/version.txt":
                records.append((name[4:], sha.hexdigest()))
    # Same canonical file list as psxpackage.seal, independent of filesystem order.
    actual = hashlib.sha256(json.dumps(sorted(records)).encode()).hexdigest()
    if (staging / "app/version.txt").read_text(encoding="ascii").strip() != actual:
        raise ValueError("The unpacked app does not match its package version digest.")


def install(approved: str) -> Path:
    current = installed()
    if version(approved) <= version(current):
        raise ValueError("Only a newer release can be installed.")
    target = destination(approved)
    if any((p / ".git").exists() for p in (APP, *APP.parents)):
        raise ValueError("Install updates from an unpacked release outside Git.")
    if os.path.lexists(target):
        raise FileExistsError(f"Update folder already exists: {target}")
    release = latest(current)
    if not release or release[0] != approved:
        raise ValueError("The latest release changed. Check again and confirm its version.")
    with tempfile.TemporaryDirectory(prefix=".update-", dir=target.parent) as tmp:
        package, staging = Path(tmp) / "release", Path(tmp) / "new"
        download(package, *release[1:])
        unpack(package, staging, approved)
        if os.path.lexists(target):
            raise FileExistsError(f"Update folder already exists: {target}")
        # If the destination appeared after the check, rename fails: on Windows always, on Linux unless it is empty.
        staging.rename(target)
    return target / (PROJECT + HOST.suffix)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(allow_abbrev=False)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--check", action="store_true")
    action.add_argument("--check-now", action="store_true")
    action.add_argument("--install", metavar="APPROVED_TAG")
    args = parser.parse_args(argv)
    try:
        result = install(args.install) if args.install is not None else check(args.check_now)
    except (OSError, ValueError, KeyError, RuntimeError, http.client.HTTPException,
            zipfile.BadZipFile, tarfile.TarError, EOFError, zlib.error) as error:
        print(f"Update failed: {error}", file=sys.stderr)
        return 1
    print(result)
    return 0


if __name__ == "__main__":
    sys.exit(main())
