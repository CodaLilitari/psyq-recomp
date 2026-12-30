"""What the port's headers say about the game, and the C that ties the port to the recompiled game.

A function of the game has a prototype in one of the port's headers, with its address in front, in one line:

    /* 80016894 */ void process_sleep(int32_t frames);
    /* level1:80122708 */ void crane_swing(struct thing *crane);

It is in C once one of the port's .c files defines it. Until then a call of it goes to the recompiled one, without a change
to whoever calls. Data of the game that has a name:

    DATA(800b4c0c, REF(struct process) g_running)       // the process that has the CPU

A structure is written with SIZE and FIELD (runtime/port.h), one field in a line, and a function for which the C has nothing
left to do, such as one that saves registers, is named with the reason:

    GONE(800166cc, "gives its caller's return address")

and one of a library for which the C calls its own function of that name:

    HOST(8008d5dc, sprintf)

A function that only calls one of the BIOS says which: its table, A0, B0 or C0, and its number there. A build with nothing
recompiled in it has to know that (`whole`):

    /* 8008d59c A0:2F */ int32_t bios_rand(void);

What a comment behind a prototype says about the numbers an argument can be counts for `check`, which tries no others:

    /* 80016894 */ void process_sleep(int32_t frames);     // frames: 0 to 1000

and so it does behind the game's data:

    DATA(800b530e, int16_t g_options_choice)               // 0 to 4
    FIELD(0x10, int16_t state)                              // 0 to 2; the same behind a field of a structure in the usual form

Addresses are those of the game's first edition. port/twins-EDITION.tsv has those of another one beside them.

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import argparse
import dataclasses
import re
from collections.abc import Callable
from pathlib import Path

from .program import MASK, Program, signed

PROTOTYPE = re.compile(r"^/\* ((?:\w+:)?[0-9a-fA-F]{8})\b[^*]*\*/ (.+?)\b(\w+)\((.*)\);[ \t]*(//.*|/\*.*)?$", re.M)
NUMBER = r"-?(?:0x[0-9a-fA-F]+|\d+)"
LIMIT = re.compile(rf"\b(\w+): ({NUMBER}) to ({NUMBER})\b")
BIOS_NOTE = re.compile(r"^/\* \S+ ([ABC]0):([0-9A-Fa-f]{2}) ")
DATA_LINE = re.compile(r"^DATA\(((?:\w+:)?[0-9a-fA-F]{8}), (.+)\)[ \t]*(//.*|/\*.*\*/)?$", re.M)
DATA_LIMIT = re.compile(rf"^// ({NUMBER}) to ({NUMBER})\b")
FIELD_LIMIT = re.compile(rf"\b(\w+)(?:\[\w+\])*\)?;?[ \t]*// ({NUMBER}) to ({NUMBER})\b")
GONE_LINE = re.compile(r"^GONE\(((?:\w+:)?[0-9a-fA-F]{8}), \"(.+)\"\)", re.M)
HOST_LINE = re.compile(r"^HOST\(((?:\w+:)?[0-9a-fA-F]{8}), (\w+)\)", re.M)
STATE_LINE = re.compile(r"^CHECK_(ONLY_)?WITH\((\w+),((?:\s*\"[^\"\n]+\",?)+)\s*\)", re.M)
CAPTURED_LINE = re.compile(r"^CHECK_CAPTURED\((\w+), \"[^\"\n]+\"\)", re.M)
STRUCTURE = re.compile(r"^struct (\w+) \{(?:([^\n]*)\};|(.*?)^\};)", re.M | re.S)
FIELD_LINE = re.compile(r"^\s*FIELD\((0x[0-9a-fA-F]+), (.+)\)[ \t]*(?://.*|/\*.*)?$", re.M)
SIZE_LINE = re.compile(r"^\s*SIZE\((\w+)\)", re.M)
CALLED_AS = re.compile(r"\bCALL_AS\(\s*(\w+)")
DECLARATION = re.compile(r"^(.*?)(\w+)((?:\[[^\]]*\])*)$")
INTEGER = re.compile(r"^(?:const )?(u?int(?:8|16|32)_t|int|unsigned|unsigned int|char|signed char|unsigned char|short|"
                     r"unsigned short|ref|REF\(.*\)|enum \w+)$")


class HeaderError(SystemExit):
    pass


@dataclasses.dataclass
class Parameter:
    type: str                                       # as written, without the name
    name: str
    count: str = ""                                 # of an array, as written

    @property
    def pointer(self) -> bool:
        return self.type.endswith("*") or bool(self.count)

    @property
    def pointee(self) -> str:
        return self.type if self.count else self.type[:-1].strip()

    @property
    def text(self) -> str:
        return f"{self.type}{'' if self.type.endswith('*') else ' '}{self.name}{self.count}"


@dataclasses.dataclass
class Function:
    name: str
    key: int
    returns: str
    parameters: list[Parameter]
    header: str
    limits: dict[str, tuple[int, int]] = dataclasses.field(default_factory=dict)       # {parameter: what it can be}
    bios: tuple[int, int] | None = None             # the table and the number of the BIOS's function that it is

    @property
    def prototype(self) -> str:
        return f"{self.returns}{'' if self.returns.endswith('*') else ' '}{self.name}" \
               f"({', '.join(p.text for p in self.parameters) or 'void'})"


@dataclasses.dataclass
class Datum:
    name: str
    key: int
    type: str
    dimensions: str
    header: str
    limits: tuple[int, int] | None = None           # what it can be, where the header says so


def parse_parameters(text: str, where: str) -> list[Parameter]:
    if text.strip() in ("void", ""):
        return []
    parts, depth, start = [], 0, 0
    for i, ch in enumerate(text + ","):
        depth += (ch in "([") - (ch in ")]")
        if ch == "," and not depth:
            parts.append(text[start:i].strip())
            start = i + 1
    found = []
    for part in parts:
        m = re.match(r"^(.*?[\s*])(\w+)((?:\[[^\]]*\])*)$", part)
        if not m or part == "...":
            raise HeaderError(f"{where}: cannot read the parameter `{part}`")
        type_, name, count = re.sub(r"\s*\*$", " *", m[1].strip()), m[2], m[3]
        if not count and not type_.endswith("*") and not INTEGER.match(type_):
            raise HeaderError(f"{where}: `{part}`: a parameter is a pointer or an integer of up to 32 bits")
        found.append(Parameter(type_, name, count))
    return found


def without_comments(text: str) -> str:
    """the same text with comments and strings blanked, so that places stay where they are"""
    def blank(m):
        return re.sub(r"[^\n]", " ", m[0])
    return re.sub(r"/\*.*?\*/|//[^\n]*|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])+'", blank, text, flags=re.S)


def definitions(text: str) -> dict[str, tuple[int, bool]]:
    """{name of a function that a C file defines: (line, whether it is static)}"""
    plain, found, depth = without_comments(text), {}, 0
    plain = re.sub(r"^[ \t]*#(?:[^\n]*\\\n)*[^\n]*", lambda m: re.sub(r"[^\n]", " ", m[0]), plain, flags=re.M)
    for m in re.finditer(r"[{}]|\b(\w+)\s*\(", plain):
        if m[0] in "{}":
            depth += 1 if m[0] == "{" else -1
        elif depth == 0:
            i, level = m.end(), 1
            while i < len(plain) and level:
                level += (plain[i] == "(") - (plain[i] == ")")
                i += 1
            if re.match(r"\s*\{", plain[i:i + 200]):
                before = re.split(r"[;}]", plain[max(0, m.start() - 200):m.start()])[-1]
                found[m[1]] = plain.count("\n", 0, m.start()) + 1, bool(re.search(r"\bstatic\b", before))
    return found


class Symbols:
    """The names in the port's headers, for one edition. `overlays` are the names of the overlays in their order, if they are
    known: asking the edition for them may need the player's disc."""

    def __init__(self, game, edition, overlays: list[str] | None = None):
        self.game, self.edition, self.overlays = game, edition, overlays
        self.functions: dict[int, Function] = {}
        self.by_name: dict[str, int] = {}
        self.data: dict[int, Datum] = {}
        self.data_by_name: dict[str, Datum] = {}
        self.defined: dict[str, tuple[Path, int]] = {}
        self.gone: dict[int, str] = {}
        self.host: dict[int, str] = {}
        self.structs: dict[str, dict[int, tuple[str, str, str]]] = {}       # {name: {offset: (type, name, dimensions)}}
        self.sizes: dict[str, str] = {}
        self.plain: dict[str, str] = {}                                     # structures written the usual way
        self.field_limits: dict[tuple[str, str], tuple[int, int]] = {}      # {(structure, field): what it can be}
        self.folder = game.root / game.port
        self.modules: list[str] = []
        twins = self._twins()
        first = edition.name == game.editions[0].name
        self.missing: list[str] = []
        for path in sorted(self.folder.glob("*.h")):
            text = path.read_text(encoding="utf-8")
            where = lambda m, path=path, text=text: f"{path.name}:{text.count(chr(10), 0, m.start()) + 1}"    # noqa: E731
            for m in PROTOTYPE.finditer(text):
                key = self._key(m[1])
                f = Function(m[3], key, re.sub(r"\s*\*$", " *", m[2].strip()), parse_parameters(m[4], where(m)), path.name)
                f.limits = {name: (int(low, 0), int(high, 0)) for name, low, high in LIMIT.findall(m[5] or "")}
                bios = BIOS_NOTE.match(m[0])
                f.bios = (int(bios[1], 16), int(bios[2], 16)) if bios else None
                strays = set(f.limits) - {p.name for p in f.parameters}
                if strays:
                    raise HeaderError(f"{where(m)}: {f.name} has no parameter {', '.join(strays)}")
                if f.returns != "void" and not f.returns.endswith("*") and not INTEGER.match(f.returns):
                    raise HeaderError(f"{where(m)}: {f.name} returns `{f.returns}`, which is no integer of up to 32 bits")
                if f.name in self.by_name:
                    raise HeaderError(f"{where(m)}: {f.name} is declared twice")
                if not first:
                    if key not in twins:
                        self.missing.append(f.name)
                        continue
                    f.key = twins[key]
                if f.key in self.functions:
                    raise HeaderError(f"{where(m)}: {f.name} and {self.functions[f.key].name} have the same address")
                self.functions[f.key], self.by_name[f.name] = f, f.key
            for m in GONE_LINE.finditer(text):
                key = self._key(m[1])
                if first or key in twins:
                    self.gone[key if first else twins[key]] = m[2]
            for m in HOST_LINE.finditer(text):
                key = self._key(m[1])
                if first or key in twins:
                    self.host[key if first else twins[key]] = m[2]
            for m in STRUCTURE.finditer(text):
                if m[1] in self.structs:
                    raise HeaderError(f"{where(m)}: struct {m[1]} is there twice")
                body = re.sub(r"\s*(\};?\s*$|(?:FIELD|SIZE)\()", r"\n\1", m[2]) if m[2] else m[3] or ""
                fields = self.structs[m[1]] = {}
                self.field_limits |= {(m[1], name): (int(low, 0), int(high, 0)) for name, low, high in FIELD_LIMIT.findall(body)}
                size = SIZE_LINE.search(body)
                if "FIELD(" not in body and not size:
                    self.plain[m[1]] = body
                    continue
                for f in FIELD_LINE.finditer(body):
                    d = DECLARATION.match(re.sub(r"^.*\}\s*(\w+)", r"struct \1", f[2].strip()))
                    if d:
                        fields.setdefault(int(f[1], 16), (re.sub(r"\s*\*$", " *", d[1].strip()), d[2], d[3]))
                if size:
                    self.sizes[m[1]] = size[1]
            for m in DATA_LINE.finditer(text):
                d = DECLARATION.match(m[2].strip())
                if not d:
                    raise HeaderError(f"{where(m)}: cannot read `{m[2]}`")
                key = self._key(m[1])
                if not first:
                    if key not in twins:
                        self.missing.append(d[2])
                        continue
                    key = twins[key]
                limits = DATA_LIMIT.match(m[3] or "")
                datum = Datum(d[2], key, d[1].strip(), d[3], path.name, limits and (int(limits[1], 0), int(limits[2], 0)))
                if datum.name in self.data_by_name:
                    raise HeaderError(f"{where(m)}: {datum.name} is declared twice")
                self.data[key] = self.data_by_name[datum.name] = datum
        self._lay_out()
        for path in self.sources():
            for name, (line, static) in definitions(path.read_text(encoding="utf-8")).items():
                if static:
                    if name in self.by_name:
                        raise HeaderError(f"{path.name}:{line}: {name} is static, and a function of the game in "
                                          f"{self.functions[self.by_name[name]].header} has the same name")
                    continue
                if name in self.defined and name in self.by_name:
                    other = self.defined[name]
                    raise HeaderError(f"{path.name}:{line}: {name} is in {other[0].name}:{other[1]} already")
                self.defined[name] = path, line
        self.ported = {key for key, f in self.functions.items() if f.name in self.defined}
        self.called_as = {self.by_name[name] for path in self.sources()
                          for name in CALLED_AS.findall(without_comments(path.read_text(encoding="utf-8"))) if name in self.by_name}
        self.states: dict[str, list[tuple[str, ...]]] = {}                  # function: what else the check shall set
        self.only_in_states: set[str] = set()                               # and those that are not checked without
        self.only_captured: set[str] = set()                                # and those that nobody can make up a call of
        for path in self.sources():
            for name in CAPTURED_LINE.findall(path.read_text(encoding="utf-8")):
                if name not in self.by_name:
                    raise HeaderError(f"{path.name}: CHECK_CAPTURED({name}, ...): no prototype has that name")
                self.only_captured.add(name)
            for only, name, what in STATE_LINE.findall(path.read_text(encoding="utf-8")):
                if name not in self.by_name:
                    raise HeaderError(f"{path.name}: CHECK_{only}WITH({name}, ...): no prototype has that name")
                self.states.setdefault(name, []).append(tuple(re.findall(r"\"([^\"]+)\"", what)))
                if only:
                    self.only_in_states.add(name)
        for key in self.gone:
            if key in self.functions:
                raise HeaderError(f"{self.functions[key].header}: {self.functions[key].name} is gone and has a prototype")

    def _lay_out(self) -> None:
        """where the parts of the structures are that are written the usual way, as the compiler puts them"""
        def measure(kind: str) -> tuple[int, int] | None:                   # size, alignment
            inner = re.fullmatch(r"struct (\w+)", kind)
            if not inner:
                n = 4 if kind.startswith("REF(") else 1 if re.search(r"\bchar|int8_t", kind) else \
                    2 if re.search(r"\bshort|int16_t", kind) else 4
                return n, n
            if inner[1] in self.plain:
                place(inner[1])
            text = self.sizes.get(inner[1], "")
            return (int(text, 0), aligned.get(inner[1], 4)) if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", text) else None

        def place(name: str) -> None:
            body, at, widest = without_comments(self.plain.pop(name)), 0, 1
            for statement in body.split(";"):
                parts = statement.strip()
                m = re.match(r"((?:const |unsigned |signed )*(?:struct \w+|REF\([^()]*\)|\w+))\s+(.+)$", parts, re.S)
                if not parts:
                    continue
                size = measure(m[1]) if m else None
                if not size or "{" in parts or "(" in m[2] or ":" in m[2]:
                    self.structs[name].clear()
                    return
                for declared in m[2].split(","):
                    d = re.fullmatch(r"(\w+)((?:\[\w+\])*)", declared.strip())
                    counts = [int(c, 0) for c in re.findall(r"\[(\d\w*)\]", d[2])] if d else []
                    if not d or len(counts) != d[2].count("["):
                        self.structs[name].clear()
                        return
                    at = -(-at // size[1]) * size[1]
                    self.structs[name][at] = m[1], d[1], d[2]
                    for c in counts:
                        size = size[0] * c, size[1]
                    at += size[0]
                    size = measure(m[1])
                    widest = max(widest, size[1])
            aligned[name] = widest
            self.sizes[name] = str(-(-at // widest) * widest)
        aligned: dict[str, int] = {}
        for name in list(self.plain):
            if name in self.plain:
                place(name)

    def pads(self, kind: str, count: str = "") -> int:
        """a bit for each of the first 64 bytes of a type, or of an array of it, that hold nothing: parts whose name begins
        with `pad`, which nobody sets and nobody reads"""
        name = re.fullmatch(r"(?:const )?struct (\w+)", kind.strip())
        try:
            size = int(self.sizes.get(name[1], ""), 0) if name else 0
        except ValueError:
            size = 0
        if not size:
            return 0
        found = 0
        for at, (inner, field, dimensions) in self.structs[name[1]].items():
            many = 1
            for c in re.findall(r"\[(\w+)\]", dimensions):
                many *= int(c, 0) if c.isdigit() else 1
            if field.startswith("pad"):
                width = 1 if re.search(r"\bchar|int8_t", inner) else 2 if re.search(r"\bshort|int16_t", inner) else 4
                found |= (1 << width * many) - 1 << at
            elif inner.startswith("struct "):
                step = int(self.sizes.get(inner.split()[1], "0"), 0) if re.fullmatch(r"\w+", self.sizes.get(inner.split()[1], "")) else 0
                for i in range(many if step else 0):
                    found |= self.pads(inner) << at + i * step
        repeated = 0
        for i in range(int(count, 0) if count.isdigit() else 1):
            repeated |= found << i * size
        return repeated & (1 << 64) - 1

    def bytes_of(self, kind: str) -> int:
        """how many a type takes, 0 if that is not known"""
        kind = re.sub(r"\bconst\b", "", kind).strip()
        if kind.startswith("REF(") or kind == "ref":
            return 4
        name = re.fullmatch(r"struct (\w+)", kind)
        if name:
            size = self.sizes.get(name[1], "")
            return int(size, 0) if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", size) else 0
        return 0 if kind == "void" else 1 if re.search(r"\bchar|int8_t", kind) else 2 if re.search(r"\bshort|int16_t", kind) else 4

    def addresses_in(self, kind: str, most: int = 400) -> dict[int, str]:
        """{offset: what the address there leads to} for a structure and those in it"""
        name, found = re.fullmatch(r"(?:const )?struct (\w+)", kind.strip()), {}
        for at, (inner, _, dimensions) in sorted(self.structs.get(name[1], {}).items()) if name else ():
            many = 1
            for c in re.findall(r"\[(\w+)\]", dimensions):
                many *= int(c, 0) if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", c) else 1
            leads, step = re.fullmatch(r"REF\((.*)\)", inner), self.bytes_of(inner)
            for i in range(many if step else 0):
                if len(found) >= most:
                    break
                if leads:
                    found[at + i * step] = leads[1]
                elif inner.startswith("struct "):
                    for offset, to in self.addresses_in(inner, most - len(found)).items():
                        found[at + i * step + offset] = to
        return found

    def limits_in(self, kind: str, most: int = 400) -> dict[int, tuple[int, int, int]]:
        """{offset: (bytes, least, most)} of what the headers say of the fields of a structure and those in it"""
        name, found = re.fullmatch(r"(?:const )?struct (\w+)", kind.strip()), {}
        for at, (inner, field, dimensions) in sorted(self.structs.get(name[1], {}).items()) if name else ():
            many, step, limits = 1, self.bytes_of(inner), self.field_limits.get((name[1], field))
            for c in re.findall(r"\[(\w+)\]", dimensions):
                many *= int(c, 0) if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", c) else 1
            for i in range(many if step else 0):
                if len(found) >= most:
                    break
                if limits:
                    found[at + i * step] = step, *limits
                elif inner.startswith("struct "):
                    for offset, what in self.limits_in(inner, most - len(found)).items():
                        found[at + i * step + offset] = what
        return found

    def sources(self) -> list[Path]:
        return sorted(self.folder.glob("*.c"))

    def _key(self, text: str) -> int:
        from recomp.mips import emit
        module, _, address = text.rpartition(":")
        if not self.modules:
            names = self.overlays if self.overlays is not None else [name for name, _, _ in self.game.editions[0].overlays()]
            self.modules = ["", *map(emit.overlay_id, names)]
        if module not in self.modules:
            raise HeaderError(f"{text}: no overlay {module}")
        return self.modules.index(module) << 32 | int(address, 16)

    def _twins(self) -> dict[int, int]:
        path = self.folder / f"twins-{self.edition.name}.tsv"
        found = {}
        if path.is_file():
            for line in path.read_text(encoding="utf-8").splitlines():
                if line and not line.startswith("#"):
                    ours, theirs = line.split("\t")[:2]
                    found[self._key(ours)] = int(theirs.rpartition(":")[2], 16)
        return found

    def at(self, address: int, module: int = 0) -> str | None:
        """the name of data at an address"""
        for key in (module << 32 | address, address):
            if key in self.data:
                d = self.data[key]
                return d.name + "[0]" * d.dimensions.count("[")
        return None

    def address_of(self, name: str) -> int | None:
        return self.data_by_name[name].key & MASK if name in self.data_by_name else None


HEAD = "/* Written by tools/port/glue.py from the port's headers: do not edit, and never commit. */\n"


def as_called(f: Function) -> Function:
    """what CALL_AS(name, address, ...) calls: a function like this one, wherever it is"""
    return dataclasses.replace(f, name=f"port_as_{f.name}", parameters=[Parameter("ref", "function"), *f.parameters])


def names_header(symbols: Symbols) -> str:
    """port_names.h: where the game's data and functions are in this edition"""
    lines = [HEAD + "#ifndef PORT_NAMES_H\n#define PORT_NAMES_H\n", *(f"struct {name};\n" for name in sorted(symbols.structs))]
    lines += [f"{as_called(symbols.functions[key]).prototype};\n" for key in sorted(symbols.called_as)]
    for d in sorted(symbols.data.values(), key=lambda d: d.key):
        kind = f"{d.type} (*){d.dimensions}" if d.dimensions else f"{d.type} *"
        lines.append(f"#define {d.name} (*({kind})port_ram(0x{d.key & MASK:08X}u))\n#define ADDRESS_{d.name} 0x{d.key & MASK:08X}u\n")
    for f in sorted(symbols.functions.values(), key=lambda f: f.key):
        lines.append(f"#define FUNCTION_{f.name} 0x{f.key & MASK:08X}u\n")
    return "".join(lines) + "#endif\n"


def bridge(f: Function, symbol: str | None, stub: tuple[int, int] | None = None) -> str:
    """A C function that calls the recompiled one of the game, or, without a symbol, whatever is at an address. A `stub` is only
    there to call a function of the BIOS: its table and number."""
    f = dataclasses.replace(f, parameters=[dataclasses.replace(p, name=f"given_{i}") for i, p in enumerate(f.parameters)])
    prototype = f.prototype if symbol else as_called(f).prototype
    out = [(f"void {symbol}(psx_cpu *c);\n" if symbol and not stub else "") + f"{prototype} {{\n    struct port_frame frame;\n    port_begin(&frame);\n"]
    after = []
    for i, p in enumerate(f.parameters):
        if not p.pointer:
            out.append(f"    port_argument(&frame, {i}, (uint32_t){p.name});\n")
        elif p.pointee == "const char" and not p.count:
            out.append(f"    port_string(&frame, {i}, {p.name});\n")
        elif p.pointee.removeprefix("const ").strip() == "void":
            out.append(f"    port_argument(&frame, {i}, port_address({p.name}));\n")
        else:
            count = p.count[1:p.count.index("]")] if p.count else ""
            size = f"sizeof(*{p.name})" + (f" * ({count})" if count else "")
            out.append(f"    port_pointer(&frame, {i}, {p.name}, {size});\n")
            if not p.pointee.startswith("const "):
                after.append(f"    port_give_back(&frame, {i}, {p.name}, {size});\n")
    out.append(f"    port_go(&frame, {len(f.parameters)});\n    " +
               (f"port_cpu->r[9] = {stub[1]};\n    psx_call(port_cpu, {stub[0]:#x}, 0)" if stub else
                f"{symbol}(port_cpu)" if symbol else "psx_call(port_cpu, function, 0)") + ";\n" + "".join(after))
    if f.returns == "void":
        out.append("    port_end(&frame);\n")
    elif f.returns.endswith("*"):
        out.append(f"    uint32_t result = port_cpu->r[2];\n    port_end(&frame);\n    return ({f.returns})port_at(result);\n")
    else:
        out.append(f"    uint32_t result = port_cpu->r[2];\n    port_end(&frame);\n    return ({f.returns})result;\n")
    return "".join(out) + "}\n"


def entry(f: Function) -> str:
    """what the recompiled game calls when the function is in C"""
    values, save, aliases = [], [], []
    for i, p in enumerate(f.parameters):
        value = f"c->r[{4 + i}]" if i < 4 else f"port_stacked(c, {i})"
        kind = f"{p.pointee} *" if p.count else p.type
        # Many functions return their output argument. Converting the host pointer
        # back to a ref would lose the RAM mirror of the caller's stack. Save the
        # raw argument before the call, which can use the registers itself.
        if p.pointer and kind == f.returns:
            save.append(f"uint32_t address{i} = {value}; ")
            aliases.append(f"result == port_at(address{i}) ? address{i} : ")
            value = f"address{i}"
        values.append(f"({kind})port_at({value})" if p.pointer else f"({p.type.removeprefix('const ')}){value}")
    call = f"{f.name}({', '.join(values)})"
    if f.returns == "void":
        body = f"{call};"
    elif aliases:
        body = f"{''.join(save)}const void *result = {call}; c->r[2] = {''.join(aliases)}port_address(result);"
    elif f.returns.endswith("*"):
        body = f"c->r[2] = port_address({call});"
    else:
        body = f"c->r[2] = (uint32_t)(int32_t){call};" if not f.returns.startswith("u") else f"c->r[2] = {call};"
    return f"void port_{f.name}(psx_cpu *c) {{ (void)c; {body} }}\n"


def glue(symbols: Symbols, symbol: Callable[[int], str | None], stub: Callable[[int], tuple[int, int] | None],
         without: set[int] = frozenset()) -> str:
    """port_glue.c: the entries of what is in C, the bridges to what is not, and a table of both. `symbol` gives the name of a
    recompiled function, or None if there is none, and `stub` which function of the BIOS it calls, if it does nothing else.
    Nobody calls those in `without`."""
    headers = sorted(p.name for p in symbols.folder.glob("*.h"))
    out = [HEAD + "#include \"port.h\"\n" + "".join(f'#include "{h}"\n' for h in headers) + "\n"]
    for name, fields in symbols.structs.items():
        if name in symbols.sizes:
            out += [f'_Static_assert(offsetof(struct {name}, {field}) == {offset:#x}, "{name}.{field}");\n'
                    for offset, (_, field, _) in sorted(fields.items())]
            out.append(f'_Static_assert(sizeof(struct {name}) == {symbols.sizes[name]}, "the size of struct {name}");\n')
    rows, places = [], []
    for key, f in sorted(symbols.functions.items()):
        if key in without:
            continue
        name = symbol(key)
        if not name:
            raise HeaderError(f"{f.header}: nothing begins at {key & MASK:08x}, where {f.name} should be")
        if f.bios and key not in symbols.ported and f.bios != stub(key):
            raise HeaderError(f"{f.header}: {f.name} is not the BIOS's {f.bios[0]:02X}:{f.bios[1]:02X}")
        if key in symbols.ported:
            out.append(entry(f))
            rows.append(f'    {{0x{key & MASK:08X}u, {key >> 32}u, "{f.name}", port_{f.name}}},\n')
            places.append(f'    {{(const void *){f.name}, 0x{key & MASK:08X}u, "{f.name}"}},\n')
        else:
            out.append(bridge(f, name, stub(key)))
        if key in symbols.called_as:
            out.append(bridge(f, None))
    out.append("const port_entry port_entries[] = {\n" + "".join(rows) + "    {0, 0, 0, 0}\n};\n"
               f"const unsigned port_entry_count = {len(rows)};\n")
    if places:                                                      # their names, if the program itself fails (failure.h)
        out.append("#ifndef SPY_REPLAY\n#include \"runtime.h\"\nstatic const psx_code port_code[] = {\n" + "".join(places) + "};\n"
                   f"__attribute__((constructor)) static void port_code_is_known(void) {{ psx_code_known(port_code, {len(places)}); }}\n"
                   "#endif\n")
    return "".join(out)


@dataclasses.dataclass
class Place:
    """An overlay, as far as a program without recompiled code has to know it"""
    name: str
    base: int
    size: int


def not_there_yet(symbols: Symbols, natives: dict[int, str]) -> tuple[set[int], list[Function]]:
    """The functions that are neither in C nor native nor the BIOS's, and those among them that the C calls."""
    nowhere = {key for key, f in symbols.functions.items() if key not in symbols.ported and key not in natives and not f.bios}
    said = {word for path in symbols.sources() for word in re.findall(r"\w+", without_comments(path.read_text(encoding="utf-8")))}
    return nowhere, [symbols.functions[key] for key in sorted(nowhere) if symbols.functions[key].name in said]


def whole(symbols: Symbols, natives: dict[int, str], overlays: list[Place]) -> dict[str, str]:
    """The files for a program that has nothing recompiled in it, since everything it calls is in C, native or in the BIOS.
    `natives` has the functions of ours that stand for some of the game's, and `overlays` those the headers know, in the order of
    their numbers. Nothing of the game itself is needed for that."""
    if both := sorted(symbols.functions[key].name for key in symbols.ported & set(natives)):
        raise HeaderError(f"in C, and in the config as well: {', '.join(both)}")
    stubs = {key: f.bios for key, f in symbols.functions.items() if f.bios and key not in symbols.ported and key not in natives}
    nowhere, called = not_there_yet(symbols, natives)
    if called:
        raise HeaderError(f"neither in C nor native, so the game still has to be recompiled for {len(called)}: "
                          + ", ".join(f"{f.name} ({f.header})" for f in called))
    rows: dict[int, list[tuple[int, str]]] = {module: [] for module in range(len(overlays) + 1)}
    out = [HEAD + '#include "psx.h"\n\n']
    for key, name in sorted([*((key, f"port_{symbols.functions[key].name}") for key in symbols.ported), *natives.items()]):
        rows[key >> 32].append((key & MASK, name))
    out += [f"void {name}(psx_cpu *c);\n" for name in sorted({name for found in rows.values() for _, name in found})]
    for key, (table, number) in sorted(stubs.items()):
        name = f"bios_{table:x}_{number:02x}_at_{key & MASK:08x}"
        out.append(f"static void {name}(psx_cpu *c) {{ c->r[9] = {number:#x}; psx_call(c, {table:#x}, 0); }}\n")
        rows[key >> 32].append((key & MASK, name))
    out.append("\nconst psx_function recomp_functions[] = {\n" + "".join(f"    {{0x{a:08X}u, {name}}},\n" for a, name in sorted(rows[0]))
               + f"}};\nconst unsigned recomp_function_count = {len(rows[0])};\n")
    for module, place in enumerate(overlays, 1):
        out.append(f"static const psx_overlay_function functions_{module}[] = {{\n"
                   + "".join(f"    {{0x{a:08X}u, {name}, 0}},\n" for a, name in sorted(rows[module])) + "    {0}\n};\n"
                   f'static const psx_overlay overlay_{module} = {{"{place.name}", 0x{place.base:08X}u, {place.size}u, '
                   f"functions_{module}, {len(rows[module])}, 0, 0}};\n")
    out.append("const psx_overlay *const recomp_overlays[] = {" + "".join(f"&overlay_{i}, " for i in range(1, len(overlays) + 1)) + "0};\n"
               f"const unsigned recomp_overlay_count = {len(overlays)};\n")
    return {"port_names.h": names_header(symbols), "recomp_table.c": "".join(out),
            "port_glue.c": glue(symbols, lambda key: natives.get(key) or (symbols.functions[key].name), stubs.get, nowhere)}


def shapes(symbols: Symbols, only: set[int] | None = None) -> str:
    """port_shapes.c: what the checker has to know of the prototypes, or of some of them"""
    numbers: dict[str, int] = {}

    def number(kind: str) -> int:
        lent = re.match(r"REF\((.*)\)$", kind)
        inner = lent[1] if lent else kind[:-1] if kind.endswith("*") else ""
        inner = re.sub(r"\bconst\b", "", inner).strip()
        return numbers.setdefault(inner, len(numbers) + 1) if inner else 0
    chosen = [(key, f) for key, f in sorted(symbols.functions.items()) if only is None or key in only]
    headers = sorted({f.header for _, f in chosen} if only is not None else {p.name for p in symbols.folder.glob("*.h")})
    rows = []
    for key, f in chosen:
        types, sizes, pads = [], [], []
        for p in f.parameters:
            pointee = p.pointee if p.pointer else ""
            pads.append(f"0x{symbols.pads(pointee, p.count[1:p.count.index(']')] if p.count else ''):x}u")
            types.append(str(number(f"{pointee}*" if p.pointer else p.type)))
            if not p.pointer or re.sub(r"\bconst\b", "", pointee).strip() == "void":
                sizes.append("0")
                continue
            count = p.count[1:p.count.index("]")] if p.count else ""
            constant = " | PORT_CONSTANT" if pointee.startswith("const ") else ""
            constant += " | PORT_STRING" if pointee == "const char" and not count else ""
            sizes.append(f"sizeof(*({pointee} *)0){f' * ({count})' if count else ''}{constant}")
        limits = [f.limits.get(p.name, (0, 0)) for p in f.parameters] or [(0, 0)]
        rows.append(f"    {{0x{key & MASK:08X}u, {key >> 32}, {len(types)}, {int(f.returns != 'void')}, {number(f.returns)}, "
                    f"{{{', '.join(types) or '0'}}}, "
                    f"{{{', '.join(sizes) or '0'}}}, {{{', '.join(pads) or '0'}}}, {{{', '.join(str(signed(low)) for low, _ in limits)}}}, "
                    f"{{{', '.join(str(signed(high)) for _, high in limits)}}}}},\n")
    text = [HEAD + '#include "spy.h"\n#include "port.h"\n' + "".join(f'#include "{h}"\n' for h in headers),
            "\nconst port_shape port_shapes[] = {\n", *rows, f"    {{0}}\n}};\nconst unsigned port_shape_count = {len(rows)};\n"]
    if only is None:
        text += _types(symbols, numbers, number)
        gone = sorted(key & MASK for key in symbols.gone)
        text.append("const uint32_t port_gone[] = {" + "".join(f"0x{a:08X}u, " for a in gone) + f"0}};\n"
                    f"const unsigned port_gone_count = {len(gone)};\n")
    return "".join(text)


def _types(symbols: Symbols, numbers: dict[str, int], number: Callable[[str], int]) -> list[str]:
    """what the types lead to that have a number, and the game's data"""
    data, ranges = [], []
    for d in sorted(symbols.data.values(), key=lambda d: d.key):
        step, many = symbols.bytes_of(d.type), 1
        for c in re.findall(r"\[(\w+)\]", d.dimensions):
            many *= int(c, 0) if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", c) else 1
        kind, leads = number(f"{d.type}*") if d.type.startswith("struct ") else 0, number(d.type)
        if step and (kind or leads):
            data.append(f"    {{0x{d.key & MASK:08X}u, {d.key >> 32}, {step}, {many}, {kind}, {leads}}},\n")
        if step and d.limits:
            ranges.append(f"    {{0x{d.key & MASK:08X}u, {d.key >> 32}, {step}, {many}, {signed(d.limits[0])}, {signed(d.limits[1])}}},\n")
    fields, types, limits, done = [], ["    {0, 0, 0},\n"], [], 0
    while done < len(numbers):                              # what they lead to gets numbers on the way
        kind = list(numbers)[done]
        done += 1
        found = symbols.addresses_in(kind)
        types.append(f"    {{{symbols.bytes_of(kind)}, {len(fields)}, {len(found)}}},\n")
        fields += [f"    {{{offset}, {number(f'REF({to})')}}},\n" for offset, to in sorted(found.items())]
        limits += [f"    {{{done}, {offset}, {size}, {signed(low)}, {signed(high)}}},\n"
                   for offset, (size, low, high) in sorted(symbols.limits_in(kind).items())]
    return ["const port_field port_fields[] = {\n", *fields, "    {0, 0}\n};\nconst port_type port_types[] = {\n", *types,
            "};\nconst port_datum port_data[] = {\n", *data, f"    {{0}}\n}};\nconst unsigned port_datum_count = {len(data)}, "
            f"port_type_count = {len(types)};\nconst port_range port_ranges[] = {{\n", *ranges, "    {0}\n};\n"
            f"const unsigned port_range_count = {len(ranges)};\nconst port_limit port_limits[] = {{\n", *limits, "    {0}\n};\n"
            f"const unsigned port_limit_count = {len(limits)};\n"]


def write_if_changed(path: Path, text: str) -> bool:
    if path.is_file() and path.read_text(encoding="utf-8") == text:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")
    return True


def write(program: Program, symbols: Symbols, folder: Path) -> None:
    write_if_changed(folder / "port_names.h", names_header(symbols))
    write_if_changed(folder / "port_glue.c", glue(symbols, lambda key: program.symbol(key) if key in program.functions else None,
                                                  program.bios))
    write_if_changed(folder / "port_shapes.c", shapes(symbols))


def main(game, command, argv):
    parser = argparse.ArgumentParser(prog=f"{game.script} {command}")
    parser.add_argument("--edition")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args(argv)
    edition = game.edition(args.edition)
    program, symbols = Program(game, edition), Symbols(game, edition)
    folder = args.out or game.work / "glue" / edition.name
    write(program, symbols, folder)
    print(f"{folder}: {len(symbols.functions)} functions with a prototype, {len(symbols.ported)} of them in C, "
          f"{len(symbols.data)} names of data")
    return 0
