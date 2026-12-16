#!/usr/bin/env python3
"""Read PlayStation disc images: identify them, list and extract files, read executables.

The tool only reads. It never writes into the image or next to it, and it uses
the Python standard library only (Python 3.10 or newer).

    python -B tools/psxdisc.py identify ../psx-work/game.cue
    python -B tools/psxdisc.py ls ../psx-work/game.cue --tsv ../psx-work/files.tsv --hash
    python -B tools/psxdisc.py extract ../psx-work/game.cue ../psx-work/extracted /SYSTEM.CNF
    python -B tools/psxdisc.py exe ../psx-work/extracted/SLUS_000.00

Images: a CUE sheet (MODE1/2048, MODE1/2352, MODE2/2336 or MODE2/2352 data
tracks), or a bare .bin/.img/.iso whose sector size can be told from its size
and sync pattern. Only the first data track is read; audio tracks are listed in
`identify` but not decoded.

Sector layout follows the CD-ROM XA format as described in psx-spx
("CDROM Disk Format" and "CDROM XA Subheader"): a raw 2352-byte Mode 2 sector is
12 bytes of sync, 4 of header, 8 of subheader (file, channel, submode, coding,
twice), then 2048 bytes of user data (Form 1) or 2324 (Form 2, submode bit 5).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
import zlib
from dataclasses import dataclass, field

SYNC = b"\x00" + b"\xff" * 10 + b"\x00"
SUBMODE_FORM2 = 0x20

# XA attribute bits in the ISO 9660 system use area (psx-spx, "CDROM ISO Volume Descriptors").
XA_MODE2_FORM1 = 0x0800
XA_MODE2_FORM2 = 0x1000
XA_INTERLEAVED = 0x2000
XA_CDDA = 0x4000
XA_DIRECTORY = 0x8000

CUE_MODES = {
    # mode: (sector size, user data offset, mode number)
    "MODE1/2048": (2048, 0, 1),
    "MODE1/2352": (2352, 16, 1),
    "MODE2/2336": (2336, 8, 2),
    "MODE2/2352": (2352, 24, 2),
}


class DiscError(Exception):
    pass


@dataclass
class Track:
    number: int
    mode: str
    path: str
    start: int  # first sector of INDEX 01, counted from the start of `path`
    sector_size: int = 2352
    data_offset: int = 24
    sectors: int = 0

    @property
    def is_data(self) -> bool:
        return self.mode != "AUDIO"


def _msf_to_sectors(text: str) -> int:
    minutes, seconds, frames = (int(x) for x in text.split(":"))
    return (minutes * 60 + seconds) * 75 + frames


def parse_cue(cue_path: str) -> list[Track]:
    """Return the tracks a CUE sheet describes, with paths resolved next to the sheet."""
    base = os.path.dirname(os.path.abspath(cue_path))
    tracks: list[Track] = []
    current_file = None
    with open(cue_path, "r", encoding="utf-8", errors="replace") as handle:
        for raw in handle:
            line = raw.strip()
            upper = line.upper()
            if upper.startswith("FILE "):
                first = line.find('"')
                last = line.rfind('"')
                if first != -1 and last > first:
                    name = line[first + 1:last]
                else:
                    name = line.split()[1]
                current_file = os.path.join(base, name)
            elif upper.startswith("TRACK "):
                parts = line.split()
                if current_file is None:
                    raise DiscError(f"{cue_path}: TRACK before FILE")
                mode = parts[2].upper()
                track = Track(number=int(parts[1]), mode=mode, path=current_file, start=0)
                if mode in CUE_MODES:
                    track.sector_size, track.data_offset, _ = CUE_MODES[mode]
                elif mode == "AUDIO":
                    track.sector_size, track.data_offset = 2352, 0
                else:
                    raise DiscError(f"{cue_path}: unsupported track mode {mode}")
                tracks.append(track)
            elif upper.startswith("INDEX 01") and tracks:
                tracks[-1].start = _msf_to_sectors(line.split()[2])
    if not tracks:
        raise DiscError(f"{cue_path}: no tracks")
    # A track ends where the next one in the same file starts, or at the end of the file.
    for i, track in enumerate(tracks):
        size = os.path.getsize(track.path)
        end = size // track.sector_size
        for later in tracks[i + 1:]:
            if later.path == track.path:
                end = later.start
                break
        track.sectors = end - track.start
    return tracks


def guess_bare_image(path: str) -> Track:
    """Describe a bare image (no CUE) by its size and the sync pattern of sector 16."""
    size = os.path.getsize(path)
    with open(path, "rb") as handle:
        for sector_size in (2352, 2336, 2048):
            if size % sector_size:
                continue
            if sector_size == 2352:
                handle.seek(16 * 2352)
                head = handle.read(16)
                if head[:12] != SYNC:
                    continue
                mode = head[15]
                return Track(1, f"MODE{mode}/2352", path, 0, 2352, 24 if mode == 2 else 16, size // 2352)
            if sector_size == 2336:
                handle.seek(16 * 2336 + 8)
                if handle.read(6)[1:6] == b"CD001":
                    return Track(1, "MODE2/2336", path, 0, 2336, 8, size // 2336)
                continue
            handle.seek(16 * 2048)
            if handle.read(6)[1:6] == b"CD001":
                return Track(1, "MODE1/2048", path, 0, 2048, 0, size // 2048)
    raise DiscError(f"{path}: cannot tell the sector size; use a CUE sheet")


@dataclass
class Entry:
    path: str
    lba: int
    size: int
    is_dir: bool
    xa_attributes: int | None = None
    date: str = ""
    form2_sectors: int = 0  # filled in by Disc.scan_forms

    @property
    def sectors(self) -> int:
        return (self.size + 2047) // 2048


@dataclass
class Disc:
    image: str
    tracks: list[Track] = field(default_factory=list)

    def __post_init__(self) -> None:
        if self.image.lower().endswith(".cue"):
            self.tracks = parse_cue(self.image)
        else:
            self.tracks = [guess_bare_image(self.image)]
        data = [t for t in self.tracks if t.is_data]
        if not data:
            raise DiscError(f"{self.image}: no data track")
        self.track = data[0]
        self._handle = open(self.track.path, "rb")

    def close(self) -> None:
        self._handle.close()

    def __enter__(self) -> "Disc":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    # Sectors -------------------------------------------------------------

    def raw_sector(self, lba: int) -> bytes:
        """The sector as stored in the image (2352, 2336 or 2048 bytes)."""
        if not 0 <= lba < self.track.sectors:
            raise DiscError(f"sector {lba} is outside the data track ({self.track.sectors} sectors)")
        self._handle.seek((self.track.start + lba) * self.track.sector_size)
        data = self._handle.read(self.track.sector_size)
        if len(data) != self.track.sector_size:
            raise DiscError(f"short read at sector {lba}")
        return data

    def submode(self, lba: int) -> int | None:
        """The XA submode byte, or None when the image does not keep subheaders."""
        if self.track.sector_size == 2048 or self.track.mode.startswith("MODE1"):
            return None
        raw = self.raw_sector(lba)
        return raw[self.track.data_offset - 6]

    def user_data(self, lba: int) -> bytes:
        """The 2048 bytes of Form 1 user data."""
        raw = self.raw_sector(lba)
        offset = self.track.data_offset
        return raw[offset:offset + 2048]

    # ISO 9660 ----------------------------------------------------------------

    def primary_volume_descriptor(self) -> bytes:
        for lba in range(16, 32):
            sector = self.user_data(lba)
            if sector[1:6] != b"CD001":
                raise DiscError(f"sector {lba}: no ISO 9660 volume descriptor")
            if sector[0] == 1:
                return sector
            if sector[0] == 255:
                break
        raise DiscError("no primary volume descriptor")

    def entries(self) -> list[Entry]:
        """Every file and directory, depth first, with its first sector and size."""
        pvd = self.primary_volume_descriptor()
        root = _parse_record(pvd[156:156 + 34], "")
        if root is None:
            raise DiscError("bad root directory record")
        found: list[Entry] = []
        seen: set[int] = set()
        self._walk(root, "", found, seen)
        return found

    def _walk(self, directory: Entry, prefix: str, found: list[Entry], seen: set[int]) -> None:
        if directory.lba in seen:
            return
        seen.add(directory.lba)
        children: list[Entry] = []
        for i in range(directory.sectors):
            sector = self.user_data(directory.lba + i)
            pos = 0
            while pos < 2048:
                length = sector[pos]
                if length == 0:
                    break
                record = sector[pos:pos + length]
                pos += length
                name_len = record[32]
                name = record[33:33 + name_len]
                if name in (b"\x00", b"\x01"):
                    continue
                entry = _parse_record(record, prefix)
                if entry is not None:
                    children.append(entry)
        for entry in children:
            found.append(entry)
            if entry.is_dir:
                self._walk(entry, entry.path, found, seen)

    def read_file(self, entry: Entry) -> bytes:
        """The file's Form 1 user data, cut to its recorded size."""
        out = bytearray()
        for i in range(entry.sectors):
            out += self.user_data(entry.lba + i)
        return bytes(out[:entry.size])

    def read_raw_file(self, entry: Entry) -> bytes:
        """The file's sectors as stored in the image (for Form 2 and interleaved files)."""
        return b"".join(self.raw_sector(entry.lba + i) for i in range(entry.sectors))

    def scan_forms(self, entry: Entry) -> int:
        """Count the file's Form 2 sectors (movies and XA audio use them)."""
        count = 0
        for i in range(entry.sectors):
            mode = self.submode(entry.lba + i)
            if mode is not None and mode & SUBMODE_FORM2:
                count += 1
        entry.form2_sectors = count
        return count

    def find(self, path: str) -> Entry:
        wanted = _normalise(path)
        for entry in self.entries():
            if _normalise(entry.path) == wanted:
                return entry
        raise DiscError(f"{path}: not on the disc")


def _normalise(path: str) -> str:
    path = path.replace("\\", "/").upper()
    if path.startswith("CDROM:"):
        path = path[6:]
    if not path.startswith("/"):
        path = "/" + path
    if ";" in path:
        path = path.split(";", 1)[0]
    return path


def _parse_record(record: bytes, prefix: str) -> Entry | None:
    if len(record) < 34:
        return None
    lba = struct.unpack_from("<I", record, 2)[0]
    size = struct.unpack_from("<I", record, 10)[0]
    year, month, day, hour, minute, second = record[18:24]
    flags = record[25]
    name_len = record[32]
    raw_name = record[33:33 + name_len]
    name = raw_name.decode("ascii", errors="replace")
    if ";" in name:
        name = name.split(";", 1)[0]
    is_dir = bool(flags & 2)
    xa = None
    system_use = 33 + name_len + (1 - name_len % 2)
    if len(record) >= system_use + 14 and record[system_use + 6:system_use + 8] == b"XA":
        xa = struct.unpack_from(">H", record, system_use + 4)[0]
    date = f"{1900 + year:04d}-{month:02d}-{day:02d} {hour:02d}:{minute:02d}:{second:02d}"
    return Entry(path=f"{prefix}/{name}" if name else prefix or "/", lba=lba, size=size,
                 is_dir=is_dir, xa_attributes=xa, date=date)


# PS-X EXE ----------------------------------------------------------------------

EXE_FIELDS = ("pc0", "gp0", "t_addr", "t_size", "d_addr", "d_size", "b_addr", "b_size", "s_addr", "s_size")


def parse_exe(data: bytes) -> dict:
    """Read a PS-X EXE header (psx-spx, "CDROM File Formats": PS-X EXE)."""
    if data[:8] != b"PS-X EXE":
        raise DiscError("not a PS-X EXE (no 'PS-X EXE' magic)")
    values = struct.unpack_from("<10I", data, 0x10)
    header = dict(zip(EXE_FIELDS, values))
    marker = data[0x4C:0x800].split(b"\x00", 1)[0]
    header["marker"] = marker.decode("ascii", errors="replace")
    header["file_size"] = len(data)
    header["text_matches_file"] = header["t_size"] == len(data) - 0x800
    return header


def parse_system_cnf(text: str) -> dict:
    values = {}
    for line in text.replace("\r", "").split("\n"):
        if "=" in line:
            key, value = line.split("=", 1)
            values[key.strip().upper()] = value.strip()
    return values


# Hashing --------------------------------------------------------------------------

def file_hashes(path: str, start: int = 0, length: int | None = None) -> dict:
    crc = 0
    md5 = hashlib.md5()
    sha1 = hashlib.sha1()
    sha256 = hashlib.sha256()
    remaining = os.path.getsize(path) - start if length is None else length
    with open(path, "rb") as handle:
        handle.seek(start)
        while remaining > 0:
            chunk = handle.read(min(remaining, 1 << 20))
            if not chunk:
                break
            remaining -= len(chunk)
            crc = zlib.crc32(chunk, crc)
            md5.update(chunk)
            sha1.update(chunk)
            sha256.update(chunk)
    return {"crc32": f"{crc & 0xFFFFFFFF:08x}", "md5": md5.hexdigest(),
            "sha1": sha1.hexdigest(), "sha256": sha256.hexdigest()}


# Commands -------------------------------------------------------------------------

def cmd_identify(args: argparse.Namespace) -> int:
    with Disc(args.image) as disc:
        print(f"image        {args.image}")
        for track in disc.tracks:
            print(f"track {track.number:02d}     {track.mode:<11} {track.sectors} sectors  "
                  f"{os.path.basename(track.path)}")
            if not args.no_hash:
                length = track.sectors * track.sector_size
                hashes = file_hashes(track.path, track.start * track.sector_size, length)
                print(f"             crc32 {hashes['crc32']}  md5 {hashes['md5']}")
                print(f"             sha1 {hashes['sha1']}")
                print(f"             sha256 {hashes['sha256']}")
        pvd = disc.primary_volume_descriptor()
        print(f"system id    {pvd[8:40].decode('ascii', 'replace').strip()}")
        print(f"volume id    {pvd[40:72].decode('ascii', 'replace').strip()}")
        print(f"volume size  {struct.unpack_from('<I', pvd, 80)[0]} blocks")
        print(f"created      {pvd[813:829].decode('ascii', 'replace')}")
        licence = disc.user_data(4)[:80].decode("ascii", "replace")
        print(f"licence text {' '.join(licence.split())}")
        try:
            cnf_entry = disc.find("/SYSTEM.CNF")
        except DiscError:
            print("SYSTEM.CNF   none (the BIOS would boot PSX.EXE)")
            return 0
        cnf = parse_system_cnf(disc.read_file(cnf_entry).decode("ascii", "replace"))
        for key, value in cnf.items():
            print(f"SYSTEM.CNF   {key} = {value}")
        boot = cnf.get("BOOT", "cdrom:\\PSX.EXE;1")
        exe_entry = disc.find(boot)
        exe = disc.read_file(exe_entry)
        header = parse_exe(exe)
        print(f"boot file    {exe_entry.path}  {exe_entry.size} bytes at sector {exe_entry.lba}")
        print(f"             sha256 {hashlib.sha256(exe).hexdigest()}")
        print(f"             text {header['t_addr']:#010x}..{header['t_addr'] + header['t_size']:#010x}  "
              f"pc0 {header['pc0']:#010x}  gp0 {header['gp0']:#010x}")
        print(f"             marker '{header['marker']}'")
    return 0


def cmd_ls(args: argparse.Namespace) -> int:
    with Disc(args.image) as disc:
        rows = []
        for entry in disc.entries():
            if entry.is_dir:
                continue
            form2 = disc.scan_forms(entry) if args.forms or args.hash else 0
            digest = hashlib.sha256(disc.read_file(entry)).hexdigest() if args.hash and not form2 else ""
            rows.append((entry, form2, digest))
        out = open(args.tsv, "w", encoding="utf-8", newline="\n") if args.tsv else None
        try:
            header = "path\tlba\tsectors\tbytes\txa_attributes\tform2_sectors\tdate\tsha256_form1"
            if out:
                out.write(header + "\n")
            for entry, form2, digest in rows:
                xa = f"{entry.xa_attributes:#06x}" if entry.xa_attributes is not None else ""
                line = f"{entry.path}\t{entry.lba}\t{entry.sectors}\t{entry.size}\t{xa}\t{form2}\t{entry.date}\t{digest}"
                if out:
                    out.write(line + "\n")
                else:
                    print(line)
        finally:
            if out:
                out.close()
        if args.tsv:
            print(f"{len(rows)} files written to {args.tsv}")
    return 0


def cmd_extract(args: argparse.Namespace) -> int:
    out_dir = os.path.abspath(args.out)
    if out_dir == os.path.dirname(os.path.abspath(args.image)):
        print("refusing to extract into the image's own directory; choose a fresh one", file=sys.stderr)
        return 2
    with Disc(args.image) as disc:
        entries = [e for e in disc.entries() if not e.is_dir]
        if args.paths:
            wanted = {_normalise(p) for p in args.paths}
            entries = [e for e in entries if _normalise(e.path) in wanted]
            missing = wanted - {_normalise(e.path) for e in entries}
            if missing:
                print(f"not on the disc: {', '.join(sorted(missing))}", file=sys.stderr)
                return 1
        for entry in entries:
            target = os.path.join(out_dir, *entry.path.strip("/").split("/"))
            os.makedirs(os.path.dirname(target), exist_ok=True)
            form2 = disc.scan_forms(entry)
            if form2 and disc.track.sector_size != 2048:
                data = disc.read_raw_file(entry)
                note = f"  ({form2} Form 2 sectors: written as raw {disc.track.sector_size}-byte sectors)"
            else:
                data = disc.read_file(entry)
                note = ""
            with open(target, "xb" if not args.overwrite else "wb") as handle:
                handle.write(data)
            print(f"{entry.path}  {len(data)} bytes{note}")
    return 0


def cmd_exe(args: argparse.Namespace) -> int:
    with open(args.file, "rb") as handle:
        data = handle.read()
    header = parse_exe(data)
    for key in EXE_FIELDS:
        print(f"{key:<8} {header[key]:#010x}")
    print(f"marker   '{header['marker']}'")
    print(f"size     {header['file_size']} bytes; text size {'matches' if header['text_matches_file'] else 'does NOT match'} the file")
    print(f"sha256   {hashlib.sha256(data).hexdigest()}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("identify", help="tracks, hashes, volume, licence text, SYSTEM.CNF and boot file")
    p.add_argument("image")
    p.add_argument("--no-hash", action="store_true", help="skip hashing the track files")
    p.set_defaults(func=cmd_identify)

    p = sub.add_parser("ls", help="list files with first sector and size")
    p.add_argument("image")
    p.add_argument("--tsv", help="write the list to this TSV file instead of printing it")
    p.add_argument("--forms", action="store_true", help="count Form 2 sectors in each file")
    p.add_argument("--hash", action="store_true", help="SHA-256 of each Form 1 file (implies --forms)")
    p.set_defaults(func=cmd_ls)

    p = sub.add_parser("extract", help="copy files out of the image (Form 2 files as raw sectors)")
    p.add_argument("image")
    p.add_argument("out", help="a fresh directory outside any Git checkout")
    p.add_argument("paths", nargs="*", help="disc paths such as /SYSTEM.CNF; all files if omitted")
    p.add_argument("--overwrite", action="store_true")
    p.set_defaults(func=cmd_extract)

    p = sub.add_parser("exe", help="read a PS-X EXE header")
    p.add_argument("file")
    p.set_defaults(func=cmd_exe)

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (DiscError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
