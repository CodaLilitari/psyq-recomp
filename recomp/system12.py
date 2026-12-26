"""Read the boot program of a Namco System 12 port.

The project supplies the layout and identifies its ROMs. The runtime already knows how to
start a MIPS program from a PS-X EXE load record. Keep that record local to the build.
"""
from __future__ import annotations

import hashlib
import json
from dataclasses import dataclass
from pathlib import Path
import struct

from .mips import analysis

RAM_BYTES = 4 * 1024 * 1024
LOAD_FILE = "system12.exe"


def interleave(even: bytes, odd: bytes) -> bytes:
    """Join the even and odd byte lanes of a little-endian ROM region."""
    if not even or len(even) != len(odd):
        raise ValueError("System 12 needs two non-empty program ROMs of equal size")
    data = bytearray(len(even) * 2)
    data[0::2], data[1::2] = even, odd
    return bytes(data)


def _parse_word(value: int | str, name: str) -> int:
    if isinstance(value, str):
        try:
            value = int(value, 0)
        except ValueError:
            raise ValueError(f"system12.{name}: expected an integer or 0x address") from None
    return value


def _ram(address: int, end_ok: bool = False) -> bool:
    return any(0 <= address - base < RAM_BYTES + int(end_ok) for base in (0, 0x80000000, 0xA0000000))


@dataclass(frozen=True)
class Program:
    """One contiguous MIPS program as loaded by a game's board bootstrap."""
    offset: int
    size: int
    load: int
    entry: int
    gp: int
    sp: int

    @classmethod
    def from_config(cls, config: dict) -> "Program":
        fields = ("offset", "size", "load", "entry", "gp", "sp")
        spec = config.get("system12")
        if not isinstance(spec, dict) or set(spec) != set(fields):
            raise ValueError("give --config with a system12 object containing exactly " + ", ".join(fields))
        return cls(*(_parse_word(spec[key], key) for key in fields))

    def __post_init__(self):
        for key, value in vars(self).items():
            if type(value) is not int or not 0 <= value <= 0xFFFFFFFF or value % 4:
                raise ValueError(f"system12.{key}: expected a word-aligned unsigned 32-bit value")
        if not _ram(self.load) or not self.size or self.size > RAM_BYTES - (self.load & 0x1FFFFFFF):
            raise ValueError("System 12 program must fit in 4 MiB of main RAM")
        if not self.load <= self.entry < self.load + self.size:
            raise ValueError("System 12 entry must lie inside the loaded program")
        if not _ram(self.gp) or not self.sp or not _ram(self.sp, end_ok=True):
            raise ValueError("System 12 gp and sp must address main RAM")

    def executable(self, mainrom: bytes) -> bytes:
        if self.offset + self.size > len(mainrom):
            raise ValueError("System 12 program extends past the end of the supplied ROM")
        header = bytearray(0x800)
        header[:8] = b"PS-X EXE"
        struct.pack_into("<10I", header, 0x10, self.entry, self.gp, self.load, self.size,
                         0, 0, 0, 0, self.sp, 0)
        return bytes(header) + mainrom[self.offset:self.offset + self.size]


def add_arguments(parser):
    parser.add_argument("--target", choices=("psx", "system12"),
                        help="input platform (default psx, or system12 with a system12 layout)")
    parser.add_argument("--odd-rom", metavar="FILE", help="System 12 odd byte lane if the binary is the even lane")


def read_config(args) -> dict:
    config = json.loads(Path(args.config).read_text(encoding="utf-8")) if args.config else {}
    if not isinstance(config, dict):
        raise ValueError("expected a JSON object in --config")
    if args.target is None:
        args.target = "system12" if "system12" in config else "psx"
    if args.target == "system12":
        if args.base is not None:
            raise ValueError("use system12.load in --config instead of --base")
    elif args.odd_rom is not None or "system12" in config:
        raise ValueError("a system12 layout or --odd-rom requires --target system12")
    return config


def read_program(args, config: dict) -> tuple[analysis.Image, bytes, str]:
    layout = Program.from_config(config)
    mainrom = Path(args.binary).read_bytes()
    if args.odd_rom is not None:
        mainrom = interleave(mainrom, Path(args.odd_rom).read_bytes())
    exe = layout.executable(mainrom)
    image = analysis.Image.from_bytes(exe)
    image.kind = "Namco System 12"
    image.ram_bytes = RAM_BYTES
    summary = (f"System 12 program ROM: {len(mainrom)} bytes, sha256 {hashlib.sha256(mainrom).hexdigest()}\n"
               f"program offset {layout.offset:#x}, size {layout.size:#x}, gp {layout.gp:#010x}, sp {layout.sp:#010x}\n"
               f"run {LOAD_FILE} with --target system12 (4 MiB RAM, 2 MiB VRAM)\n")
    return image, exe, summary


def protect_inputs(args, outputs) -> None:
    """Reject output aliases, including hard links, before removing old generated units."""
    inputs = [Path(p) for p in (args.binary, args.odd_rom, args.config) if p is not None]
    inputs += [Path(spec.split("=", 1)[1].rsplit("@", 1)[0]) for spec in getattr(args, "overlay", ())]
    for dest in outputs:
        if dest.is_symlink() or dest.exists() and any(dest.samefile(src) for src in inputs):
            raise ValueError(f"output {dest} would replace a link or an input file")
