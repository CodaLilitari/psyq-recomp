"""A game's program as these tools see it: its functions, those of its overlays, and how values move through them.

A function is known by a key: its address, plus the number of its overlay in the upper half (0 is the main program).
As text that is 80012345 or level1:80122708.

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import bisect
import collections
import dataclasses
import functools
import hashlib
import json
import os
import pickle
import tempfile
from pathlib import Path

from recomp import psxrecomp
from recomp.mips import analysis, emit, isa

from . import KIT

MASK = 0xFFFFFFFF
HI, LO, DATA, CTRL, COUNT = 32, 33, 34, 66, 98          # registers after the 32: products, the GTE's data and control
GTE_DATA = ("VXY0 VZ0 VXY1 VZ1 VXY2 VZ2 RGBC OTZ IR0 IR1 IR2 IR3 SXY0 SXY1 SXY2 SXYP SZ0 SZ1 SZ2 SZ3 RGB0 RGB1 RGB2 RES1 "
            "MAC0 MAC1 MAC2 MAC3 IRGB ORGB LZCS LZCR").split()                    # names from psx-spx, "GTE Registers"
GTE_CTRL = ("RT11_12 RT13_21 RT22_23 RT31_32 RT33 TRX TRY TRZ L11_12 L13_21 L22_23 L31_32 L33 RBK GBK BBK LR1_2 LR3_G1 "
            "LG2_3 LB1_2 LB3 RFC GFC BFC OFX OFY H DQA DQB ZSF3 ZSF4 FLAG").split()
REGISTER = [*isa.GPR_NAMES, "hi", "lo", *(f"gte.{n}" for n in GTE_DATA), *(f"gte.{n}" for n in GTE_CTRL)]
V0, V1, A0, SP, GP, RA = 2, 3, 4, 29, 28, 31
KEPT = frozenset([*range(16, 24), GP, SP, 30])          # a function gives these back as it found them
LOST = frozenset(range(COUNT)) - KEPT - {0} - frozenset(range(CTRL, CTRL + 31))
STACK = 0x5B7C0000                                      # where a function's stack pointer is taken to be when it begins:
                                                        # no number that a game would have

# What each GTE command reads and writes among its registers (psx-spx, "GTE Coordinate Calculation Commands" and after).
# It is enough to know which results somebody takes; the matrices and vectors of MVMVA depend on its bits.
_D = {n: DATA + i for i, n in enumerate(GTE_DATA)}
_C = {n: CTRL + i for i, n in enumerate(GTE_CTRL)}
_RT, _TR = [_C[n] for n in GTE_CTRL[:5]], [_C[n] for n in GTE_CTRL[5:8]]
_LIGHT, _BK = [_C[n] for n in GTE_CTRL[8:13]], [_C[n] for n in GTE_CTRL[13:16]]
_COLOR, _FC = [_C[n] for n in GTE_CTRL[16:21]], [_C[n] for n in GTE_CTRL[21:24]]
_LENS = [_C[n] for n in ("OFX", "OFY", "H", "DQA", "DQB")]
_IR, _MAC = [_D[n] for n in ("IR1", "IR2", "IR3")], [_D[n] for n in ("MAC1", "MAC2", "MAC3")]
_V = [[_D["VXY0"], _D["VZ0"]], [_D["VXY1"], _D["VZ1"]], [_D["VXY2"], _D["VZ2"]]]
_SXY, _SZ, _RGB = [_D[n] for n in ("SXY0", "SXY1", "SXY2")], [_D[n] for n in ("SZ0", "SZ1", "SZ2", "SZ3")], \
    [_D[n] for n in ("RGB0", "RGB1", "RGB2")]
_FLAG = [_C["FLAG"]]


# The BIOS functions a game's stubs lead to, by psx-spx, "BIOS Function Summary": how many arguments, and the name of those
# that C has as well.
BIOS = {
    0xA0: {0x06: 1, 0x0E: 1, 0x0F: 1, 0x13: 1, 0x14: 2, 0x15: (2, "strcat"), 0x16: (3, "strncat"), 0x17: (2, "strcmp"),
           0x18: (3, "strncmp"), 0x19: (2, "strcpy"), 0x1A: (3, "strncpy"), 0x1B: (1, "strlen"), 0x1E: (2, "strchr"),
           0x1F: (2, "strrchr"), 0x24: (2, "strstr"), 0x25: 1, 0x26: 1, 0x27: 3, 0x28: 2, 0x29: 3, 0x2A: (3, "memcpy"),
           0x2B: (3, "memset"), 0x2C: (3, "memmove"), 0x2D: (3, "memcmp"), 0x2E: (3, "memchr"), 0x2F: 0, 0x30: 1, 0x31: 4,
           0x33: 1, 0x34: 1, 0x37: 2, 0x38: 2, 0x39: 2, 0x3F: (4, "printf"), 0x44: 0, 0xA0: 0},
    0xB0: {0x07: 2, 0x08: 4, 0x09: 1, 0x0A: 1, 0x0B: 1, 0x0C: 1, 0x0D: 1, 0x12: 4, 0x32: 2, 0x33: 3, 0x34: 3, 0x35: 3, 0x36: 1},
    0xC0: {}}


def gte_command(word: int) -> tuple[list[int], list[int]]:
    """(registers read, registers written) by a GTE command"""
    f, out = word & 0x3F, _MAC + _IR + _FLAG
    if f in (0x01, 0x30):                                                               # RTPS, RTPT
        points = _V[0] if f == 1 else _V[0] + _V[1] + _V[2]
        return _RT + _TR + _LENS + points + _SXY + _SZ, _SXY + _SZ + [_D["IR0"], _D["MAC0"]] + out
    if f == 0x06:                                                                       # NCLIP
        return _SXY, [_D["MAC0"]] + _FLAG
    if f in (0x2D, 0x2E):                                                               # AVSZ3, AVSZ4
        return _SZ + [_C["ZSF3"], _C["ZSF4"]], [_D["OTZ"], _D["MAC0"]] + _FLAG
    if f == 0x12:                                                                       # MVMVA
        m, v, t = word >> 17 & 3, word >> 15 & 3, word >> 13 & 3
        return (_RT, _LIGHT, _COLOR, _RT)[m] + (_V + [_IR])[v] + (_TR, _BK, _FC, [])[t], out
    if f == 0x28:                                                                       # SQR
        return _IR, out
    if f == 0x0C:                                                                       # OP
        return [_RT[0], _RT[2], _RT[4]] + _IR, out
    if f in (0x3D, 0x3E):                                                               # GPF, GPL
        return _IR + [_D["IR0"], _D["RGBC"]] + _RGB + (_MAC if f == 0x3E else []), out + _RGB
    color = [_D["RGBC"], _D["IR0"]] + _RGB + _IR + _FC
    lit = _LIGHT + _BK + _COLOR + _V[0] + (_V[1] + _V[2] if f in (0x16, 0x20, 0x3F) else [])
    return color + (lit if f not in (0x10, 0x11, 0x29, 0x2A) else []), out + _RGB


def uses_and_sets(insn: isa.Insn) -> tuple[tuple[int, ...], tuple[int, ...]]:
    """(registers read, registers written) by one instruction, products and the GTE included"""
    k, op = insn.kind, insn.op
    if k == isa.MULDIV:
        return insn.reads, (HI, LO)
    if k == isa.HILO:
        r = HI if op.endswith("hi") else LO
        return ((r,), insn.writes) if op[1] == "f" else (insn.reads, (r,))
    if k == isa.GTE_CMD:
        a, b = gte_command(insn.imm)
        return tuple(a), tuple(b)
    if k == isa.GTE_MOVE:
        r = (CTRL if op[0] == "c" else DATA) + insn.rd
        return ((r,), insn.writes) if op[1] == "f" else (insn.reads, (r,))
    if k == isa.GTE_MEM:
        return (insn.reads, (DATA + insn.rt,)) if op == "lwc2" else (insn.reads + (DATA + insn.rt,), ())
    return insn.reads, insn.writes


def signed(value: int, bits: int = 32) -> int:
    value &= (1 << bits) - 1
    return value - (1 << bits) if value >> (bits - 1) else value


def on_stack(address: int) -> bool:
    return STACK - 0x10000 <= address < STACK + 0x1000


class Program:
    """The main program and its overlays, analysed together as the recompiler does it."""

    def __init__(self, game, edition):
        self.game, self.edition = game, edition
        exe = Path(edition.exe())
        data = exe.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        if digest != edition.exe_sha256:
            raise SystemExit(f"{exe} is not the executable this port is for (SHA-256 {digest})")
        self.config = json.loads((game.root / edition.config).read_text(encoding="utf-8"))
        self.exe, self.overlay_files = exe, edition.overlays()
        self.modules = ["", *(emit.overlay_id(name) for name, _, _ in self.overlay_files)]
        self.programs = self._analysed(data)
        self.functions = {m << 32 | a: f for m, p in enumerate(self.programs) for a, f in p.functions.items()}
        self.parts = {}                                 # {a case of a switch that was taken for a function: whose it is}
        for m, p in enumerate(self.programs):
            for f in p.functions.values():
                for table in f.jump_tables.values():
                    self.parts.update({m << 32 | t: m << 32 | f.entry for t in table.targets if t != f.entry and
                                       m << 32 | t in self.functions})
        for part, whole in self.parts.items():
            self._take_in(whole, self.functions.pop(part))
        self.entries = sorted(self.functions)
        self.libraries = {m for m, (name, _, _) in enumerate(self.overlay_files, 1) if not edition.own_overlays(name)}
        self.own = [k for k in self.entries if (k >> 32 and k >> 32 not in self.libraries) or
                    (not k >> 32 and any(low <= k < high for low, high in edition.code))]
        self.natives = {int(a, 16): name for a, name in self.config.get("overrides", {}).items()}
        for name, table in self.config.get("overlay_overrides", {}).items():
            m = self.modules.index(emit.overlay_id(name))
            self.natives.update({m << 32 | int(a, 16): native for a, native in table.items()})

    @functools.cached_property
    def replaced(self) -> list[int]:
        """The library functions that the game itself calls and nothing native stands for yet. In the end the port has them in
        C too, written from what they do. They are captured and compared like the game's own, but `read` does not show them."""
        own = set(self.own)
        return sorted({to for key in self.own for to in self.calls(key)
                       if to is not None and to not in own and to not in self.natives and not self.bios(to)})

    def _take_in(self, whole: int, part) -> None:
        """make a case of a switch a part of the function it belongs to"""
        f = self.functions[whole]
        self.functions[whole] = dataclasses.replace(
            f, body=sorted({*f.body, *part.body}), labels=f.labels | part.labels | {part.entry},
            jump_tables={**f.jump_tables, **part.jump_tables}, calls=f.calls | part.calls,
            tail_calls=(f.tail_calls | part.tail_calls) - {part.entry}, broken={**f.broken, **part.broken})

    def _analysed(self, data: bytes):
        """the analysis of every module, kept in the work folder"""
        parts = [data, json.dumps(self.config, sort_keys=True).encode()]
        parts += [Path(path).read_bytes() for _, path, _ in self.overlay_files]
        parts += [p.read_bytes() for p in sorted((KIT / "recomp").rglob("*.py"))]
        key = hashlib.sha256(b"\0".join(hashlib.sha256(p).digest() for p in parts)).hexdigest()[:16]
        self.made_from = key
        return self.keep("program", (), lambda: self._analyse())

    def keep(self, what: str, tools: tuple[str, ...], make):
        """what `make` gives, kept in the work folder for as long as the game, the recompiler and these files of the tools
        stay as they are"""
        sources = b"".join(Path(__file__).with_name(name).read_bytes() for name in ("program.py", *tools))
        key = hashlib.sha256(self.made_from.encode() + repr(self.edition.code).encode() + sources).hexdigest()[:16]
        kept = self.game.work / "cache" / f"{what}-{self.edition.name}-{key}.pickle"
        if kept.is_file():
            return pickle.loads(kept.read_bytes())
        made = make()
        kept.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=kept.parent, delete=False) as f:
            f.write(pickle.dumps(made))
        os.replace(f.name, kept)
        return made

    def _analyse(self):
        image = analysis.Image.from_file(str(self.exe))
        address = psxrecomp.parse_address
        named = [table for table in ("overrides", "hooks", "wrappers")]
        starts = {address(a) for name in ("roots", *named) for a in self.config.get(name, ())}
        switches = {address(a): [address(t) for t in to] for a, to in self.config.get("switches", {}).items()}
        overlays = []
        for name, path, base in self.overlay_files:
            blob = Path(path).read_bytes()
            its = {address(a) for table in named for a in self.config.get(f"overlay_{table}", {}).get(name, ())}
            overlays.append(psxrecomp.Overlay(
                name, blob, analysis.Image(base, blob, tables=image),
                its | {address(a) for a in self.config.get("overlay_roots", {}).get(name, ())}, emit.Options(),
                {address(a): [address(t) for t in to]
                 for a, to in self.config.get("overlay_switches", {}).get(name, {}).items()},
                name in self.config.get("overlay_roots", {})))
        main, others = psxrecomp.analyse_together(image, starts, switches, overlays)
        programs = [main, *others]
        for p in programs:                              # decoded again when they are asked for, which is quicker than to load them
            p.image._insns.clear()
        return programs

    # ---- names --------------------------------------------------------------------------------------

    def key(self, text: str) -> int:
        """a function's key from its text"""
        module, _, address = text.rpartition(":")
        if module and module not in self.modules:
            raise SystemExit(f"no overlay {module}: {' '.join(self.modules[1:])}")
        return self.modules.index(module) << 32 | int(address, 16)

    def show(self, key: int) -> str:
        return (f"{self.modules[key >> 32]}:" if key >> 32 else "") + f"{key & MASK:08x}"

    def symbol(self, key: int) -> str:
        """its name in the generated code"""
        return emit.fname(key & MASK, self.modules[key >> 32] + "_" if key >> 32 else "")

    def image(self, key: int) -> analysis.Image:
        return self.programs[key >> 32].image

    def find(self, module: int, address: int) -> int | None:
        """the function at an address as code of a module sees it: its own first, then the main program's"""
        for key in ((module << 32 | address), address):
            if key in self.functions:
                return key
        return None

    def word(self, module: int, address: int) -> int | None:
        for m in (module, 0):
            image = self.programs[m].image
            if image.contains(address & ~3):
                return image.word(address & ~3)
        return None

    @functools.lru_cache(None)
    def string(self, module: int, address: int) -> str:
        """the text at an address, if there is one"""
        for m in (module, 0):
            image = self.programs[m].image
            if image.base <= address < image.end:
                at = address - image.base
                stop = image.code.find(b"\0", at, at + 100)
                raw = image.code[at:stop] if stop > at else b""
                return raw.decode("latin1") if len(raw) >= 4 and all(32 <= c < 127 or c in b"\n\t" for c in raw) else ""
        return ""

    def size(self, key: int) -> int:
        return len(self.functions[key].body)

    @functools.lru_cache(None)
    def bios(self, key: int) -> tuple[int, int] | None:
        """(table, number) of the BIOS function that a stub of three or four instructions leads to"""
        body = self.functions[key].body
        if len(body) > 4:
            return None
        found = {}
        for a in body:
            insn = self.image(key).insn(a)
            if insn and insn.op in ("addiu", "ori") and insn.rs == 0:
                found[insn.rt] = insn.imm
        return (found[10], found.get(9, 0)) if found.get(10) in BIOS else None

    # ---- one function as blocks -----------------------------------------------------------------------

    @functools.lru_cache(None)
    def blocks(self, key: int):
        """{start: (instructions in the order they run, how it ends, where it may go on)}. An end is None (it runs on),
        ("if", insn), ("table", insn, targets), ("return",), ("call", address or None, insn), after which the function is
        left, or ("stop",). Calls in between are instructions of their own. ("x", address) is a place in another function."""
        f, image, m = self.functions[key], self.image(key), key >> 32
        body = set(f.body)
        inside = lambda t: t in body and (t == f.entry or m << 32 | t not in self.functions)   # noqa: E731
        starts = {f.entry} | {a for a in f.labels if a in body}
        for a in f.body:
            insn = image.insn(a)
            if insn.kind == isa.BRANCH and not insn.ends_block and not insn.links and a + 8 in body:
                starts.add(a + 8)
        out = {}
        for start in sorted(starts):
            insns, a, end, nexts = [], start, None, []
            while True:
                if a != start and a in starts:
                    nexts = [a]
                    break
                insn = image.insn(a) if a in body else None
                if insn is None:
                    end = ("call", a, None) if m << 32 | a in self.functions else ("stop",)
                    break
                if not insn.has_delay_slot:
                    insns.append(insn)
                    if insn.kind == isa.BREAK:
                        end = ("stop",)
                        break
                    a += 4
                    continue
                slot = image.insn(a + 4)
                if insn.links:
                    insns += [slot, insn]                           # the call happens after its delay slot
                    a += 8
                    continue
                insns.append(slot)
                if insn.kind == isa.BRANCH and not insn.ends_block:
                    end = ("if", insn)
                    nexts = [n if inside(n) else ("x", n) for n in (insn.target, a + 8)]
                elif insn.kind in (isa.BRANCH, isa.JUMP):
                    if inside(insn.target):
                        nexts = [insn.target]
                    else:
                        end = ("call", insn.target, insn)
                elif insn.rs == RA:
                    end = ("return",)
                elif a in f.jump_tables:
                    targets = f.jump_tables[a].targets
                    end, nexts = ("table", insn, tuple(targets)), sorted(set(targets))
                else:
                    end = ("call", None, insn)
                break
            out[start] = insns, end, nexts
        return out

    # ---- constants ------------------------------------------------------------------------------------

    def step(self, insn: isa.Insn, regs: dict[int, int | str]) -> None:
        """run one instruction on the registers whose value is known"""
        op, rs, rt, rd = insn.op, insn.rs, insn.rt, insn.rd
        x, y = 0 if rs == 0 else regs.get(rs), 0 if rt == 0 else regs.get(rt)
        if op in ("addu", "or", "addiu", "ori") and (isinstance(x, str) or isinstance(y, str)):    # a name only moves
            moved = x if (op in ("addiu", "ori") and insn.imm == 0) or (op in ("addu", "or") and y == 0) else \
                y if op in ("addu", "or") and x == 0 else None
            to = rt if op in ("addiu", "ori") else rd
            regs.pop(to, None)
            if isinstance(moved, str) and to:
                regs[to] = moved
            return
        x, y = None if isinstance(x, str) else x, None if isinstance(y, str) else y
        value, target = None, None
        if insn.kind == isa.ALU:
            target = insn.writes[0] if insn.writes else None
            if op == "lui":
                value = insn.uimm << 16
            elif op in ("addiu", "addi") and x is not None:
                value = x + insn.imm
            elif op in ("ori", "andi", "xori") and x is not None:
                value = {"ori": x | insn.uimm, "andi": x & insn.uimm, "xori": x ^ insn.uimm}[op]
            elif op == "sll" and y is not None:
                value = y << insn.shamt
            elif op in ("srl", "sra") and y is not None:
                value = (y if op == "srl" else signed(y)) >> insn.shamt
            elif op in ("addu", "add", "subu", "sub", "or", "and") and None not in (x, y):
                value = {"a": x + y, "s": x - y, "o": x | y}[op[0]] if op != "and" else x & y
        for r in uses_and_sets(insn)[1]:
            regs.pop(r, None)
        if value is not None and target:
            regs[target] = value & MASK

    @functools.lru_cache(None)
    def call_names(self, key: int) -> dict[int, str]:
        """{address of a call: what its result is called}"""
        found = sorted(insn.address for insns, _, _ in self.blocks(key).values() for insn in insns if insn.links)
        return {a: f"c{i}" for i, a in enumerate(dict.fromkeys(found), 1)}

    @functools.lru_cache(None)
    def constants(self, key: int) -> dict[int, dict[int, int | str]]:
        """{block: the registers whose value is known at its start}. A value is a number, or the name of an argument (a0 to
        a3) or of what a call returned, which the register still holds."""
        blocks, entry, names = self.blocks(key), self.functions[key].entry, self.call_names(key)
        known = {entry: {SP: STACK, GP: self.edition.gp, **{A0 + i: f"a{i}" for i in range(4)}}}
        todo = [entry]
        while todo:
            start = todo.pop()
            regs = dict(known[start])
            insns, _, nexts = blocks[start]
            for insn in insns:
                if insn.links:
                    self.after_call(regs, names[insn.address])
                else:
                    self.step(insn, regs)
            for to in nexts:
                if isinstance(to, tuple):
                    continue
                both = regs if to not in known else {r: v for r, v in known[to].items() if regs.get(r) == v}
                if to not in known or both != known[to]:
                    known[to] = dict(both)
                    todo.append(to)
        return known

    @staticmethod
    def after_call(regs: dict[int, int | str], name: str) -> None:
        for r in [r for r, v in regs.items() if r in LOST or v == name]:
            del regs[r]
        regs[V0] = name

    def target(self, key: int, insn: isa.Insn, regs: dict[int, int]) -> int | None:
        """the key of the function a call leads to, or None"""
        address = insn.target if insn.target is not None else regs.get(insn.rs)
        return self.find(key >> 32, address) if isinstance(address, int) else None

    def calls(self, key: int) -> tuple:
        """where each call of a function goes: a key, or None"""
        return self._links[0][key]

    @functools.cached_property
    def _links(self) -> tuple[dict, dict, set]:
        """(where the calls of each function go, who calls it, which functions a pointer may lead to)"""
        def make():
            calls, callers = {key: self._calls(key) for key in self.entries}, collections.defaultdict(list)
            for key in self.entries:
                for to in set(calls[key]):
                    if to is not None:
                        callers[to].append(key)
            return calls, dict(callers), self._pointed_at()
        return self.keep("links", (), make)

    def _calls(self, key: int) -> tuple:
        found = []
        known = self.constants(key)
        for start, (insns, end, nexts) in self.blocks(key).items():
            regs = dict(known.get(start, {}))
            for insn in insns:
                if insn.links:
                    found.append(self.target(key, insn, regs))
                    self.after_call(regs, self.call_names(key)[insn.address])
                else:
                    self.step(insn, regs)
            if end and end[0] == "call":
                found.append(self.find(key >> 32, end[1]) if end[1] is not None else
                             self.target(key, end[2], regs) if end[2] else None)
            found += [self.find(key >> 32, to[1]) for to in nexts if isinstance(to, tuple)]
        return tuple(found)

    @property
    def callers(self) -> dict[int, list[int]]:
        return self._links[1]

    @property
    def pointed_at(self) -> set[int]:
        return self._links[2]

    def _pointed_at(self) -> set[int]:
        """the functions whose address is kept in data or put into a register, so that a pointer may lead there"""
        found = set()
        for m, p in enumerate(self.programs):
            for word in p.data_words() | analysis.built_addresses(p.image, p.code):
                key = self.find(m, word)
                if key is not None:
                    found.add(key)
        for key in self.entries:                        # and those that a function works out from numbers further apart
            for start, (insns, _, _) in self.blocks(key).items():
                regs = dict(self.constants(key).get(start, {}))
                for insn in insns:
                    if insn.links:
                        self.after_call(regs, self.call_names(key)[insn.address])
                        continue
                    self.step(insn, regs)
                    value = regs.get(insn.writes[0]) if insn.kind == isa.ALU and insn.writes and insn.op != "lui" else None
                    if isinstance(value, int) and value >> 24 == 0x80 and (to := self.find(key >> 32, value)) is not None:
                        found.add(to)
        return found
