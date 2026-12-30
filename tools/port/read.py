"""Show functions of a game as short pseudo-code, to understand them before writing them in C.

What this prints is made from the game's code: read it, never commit it.

    a0              an argument as it was given; c2 what the second call returned; S0, V1 ... a register that carries a value
                    from one part of the function to another
    a0[1C]          the word 1Ch bytes into what a0 points to; .h .b are signed halves and bytes, .uh .ub unsigned ones, .un a
                    word that may lie at any address
    a0->state       the same where the port's headers know what a0 points to; with .h and so on if it is not read as declared
    g_800B4C0C      the word at that address, &g_800B4C0C its address; names from the port's headers where there are any
    s_18, a_10      a place on the stack, and an argument after the fourth (sp+10h as the function begins)
    t1              a value kept for later
    gte.IR1         a register of the GTE (names from psx-spx); hi64() is the upper half of a product, a >>u b and a <u b
                    are on unsigned numbers
    x / 10          is worked out from the compiler's multiplication and may round differently for negative x: check

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import argparse
import collections
import json
import functools
import re

from recomp.mips import isa

from . import glue
from .flow import Flow
from .program import (A0, BIOS, CTRL, DATA, GP, HI, KEPT, LO, LOST, MASK, RA, REGISTER, SP, STACK, V0, V1, Program, on_stack,
                      signed)

SIZES = {"lw": "w", "lh": "h", "lhu": "uh", "lb": "b", "lbu": "ub", "sw": "w", "sh": "h", "sb": "b"}
WIDTH = {"w": 4, "un": 4, "h": 2, "uh": 2, "b": 1, "ub": 1}
DECLARED = {"int8_t": "b", "uint8_t": "ub", "char": "ub", "signed char": "b", "unsigned char": "ub", "int16_t": "h",
            "uint16_t": "uh", "short": "h", "unsigned short": "uh"}                       # all others are words
CARRIED = [name.upper() if i < DATA else name for i, name in enumerate(REGISTER)]     # a register from block to block
INVERSE = {"==": "!=", "!=": "==", "<": ">=", ">=": "<", ">": "<=", "<=": ">", "<u": ">=u", ">=u": "<u"}


def const(value):
    return "c", value & MASK


ZERO = const(0)


def is_op(e, *ops):
    return e[0] == "b" and e[1] in ops


def divisor(product):
    """(x, n, unsigned) if an expression is the compiler's way to divide x by the constant n: the upper half of a product
    with a magic number, shifted (and x added to it first if the number has its top bit set)"""
    shift = 0
    if is_op(product, ">>", ">>u") and product[3][0] == "c":
        shift, product = product[3][1], product[2]
    extra = None
    if is_op(product, "+") and product[2][:2] == ("f", "hi64"):
        extra, product = product[3], product[2]
    elif is_op(product, "+") and product[3][:2] == ("f", "hi64"):
        extra, product = product[2], product[3]
    if product[0] != "f" or product[1] not in ("hi64", "hi64u") or product[3][0] != "c":
        return None
    x, magic = product[2], product[3][1]
    if extra is not None and extra != x:
        return None
    unsigned = product[1] == "hi64u"
    if not unsigned and magic >> 31 and extra is None:
        return None
    n = round((1 << 32 + shift) / magic) if magic else 0
    return (x, n, unsigned) if n > 1 and abs(n * magic - (1 << 32 + shift)) <= n << 2 else None


def join(op, a, b):
    """an expression, folded where that makes it shorter"""
    if a[0] == b[0] == "c":
        x, y = a[1], b[1]
        folded = {"+": x + y, "-": x - y, "&": x & y, "|": x | y, "^": x ^ y, "*": x * y, "<<": x << (y & 31),
                  ">>u": x >> (y & 31), ">>": signed(x) >> (y & 31)}.get(op)
        if folded is not None:
            return const(folded)
    if op == "-":
        if a == ZERO:
            return "u", "-", b
        if b[0] == "c":
            return join("+", a, const(-b[1]))
        found = divisor(a)
        if found and not found[2] and b == ("b", ">>", found[0], const(31)):
            return "b", "/", found[0], const(found[1])
        if a == b:
            return ZERO
    if op in ("+", "&", "|", "^", "*") and a[0] == "c":
        a, b = b, a
    if b == ZERO and op in ("+", "|", "^", "<<", ">>", ">>u"):
        return a
    if a == b and op in ("&", "|"):
        return a
    if b[0] == "c" and op in ("+", "<<", ">>", ">>u") and is_op(a, op) and a[3][0] == "c":
        both = a[3][1] + b[1]
        if op == "+" or both < 32:
            return join(op, a[2], const(both))
    if op == "+":
        if is_op(b, "+") and b[3][0] == "c":
            return join("+", join("+", a, b[2]), b[3])
        if is_op(a, "+") and a[3][0] == "c" and b[0] != "c":
            return join("+", join("+", a[2], b), a[3])
        if b[0] == "u" and b[1] == "-":
            return join("-", a, b[2])
        for one, other in ((a, b), (b, a)):                             # (x << 2) + x is x * 5
            if is_op(one, "<<") and one[2] == other and one[3][0] == "c":
                return join("*", other, const((1 << one[3][1]) + 1))
            if is_op(one, "*") and one[2] == other and one[3][0] == "c":
                return join("*", other, const(one[3][1] + 1))
    if op == "-":
        if is_op(a, "<<") and a[2] == b and a[3][0] == "c":
            return join("*", b, const((1 << a[3][1]) - 1))
        if is_op(a, "*") and a[2] == b and a[3][0] == "c":
            return join("*", b, const(a[3][1] - 1))
    if op == "<<" and b[0] == "c":
        if is_op(a, "+") and a[3][0] == "c":
            return join("+", join("<<", a[2], b), const(a[3][1] << b[1]))
        if is_op(a, "*") and a[3][0] == "c":
            return join("*", a[2], const(a[3][1] << b[1]))
    if op == "&" and b[0] == "c" and a[0] == "m" and (a[1], b[1]) in (("uh", 0xFFFF), ("ub", 0xFF)):
        return a
    if op == ">>" and b[0] == "c" and is_op(a, "<<") and a[3] == b and b[1] in (16, 24):
        return "f", f"s{32 - b[1]}", a[2]
    if op == ">>u":
        found = divisor(("b", op, a, b))
        if found and found[2]:
            return "b", "/u", found[0], const(found[1])
    return "b", op, a, b


def compare(op, a, b):
    if op in ("==", "!=") and b == ZERO:
        if a[0] == "b" and a[1] in INVERSE:
            return a if op == "!=" else ("b", INVERSE[a[1]], a[2], a[3])
        if is_op(a, "^"):
            return compare(op, a[2], a[3])
        if is_op(a, "-"):
            return compare(op, a[2], a[3])
        if is_op(a, "+") and a[3][0] == "c":
            return compare(op, a[2], const(-a[3][1]))
    return "b", op, a, b


def negate(e):
    if e[0] == "b" and e[1] in INVERSE:
        return "b", INVERSE[e[1]], e[2], e[3]
    return "u", "!", e


def mentions_memory(e):
    return e[0] == "m" or any(isinstance(x, tuple) and mentions_memory(x) for x in e[1:])


def mentions(e, name):
    return e == ("v", name) or any(isinstance(x, tuple) and mentions(x, name) for x in e[1:])


class Reader:
    def __init__(self, program: Program, flow: Flow, symbols=None):
        self.program, self.flow = program, flow
        self.symbols = symbols or glue.Symbols(program.game, program.edition)
        self.uses: dict = {}                                    # {function: [(address expression, size, is it written)]}
        self.types: dict[str, str | None] = {}                  # {name in the function at hand: the structure it points to}
        self.parameters: dict[str, str] = {}                    # {argument: its name in the prototype}

    def everywhere(self) -> dict:
        """`uses` of all functions. They are the same whatever the headers call things, so they are kept."""
        def make():
            for key in self.program.entries:
                self.lift(key)
            return self.uses
        self.uses = self.program.keep("uses", ("flow.py", "read.py"), make)
        return self.uses

    # ---- as text --------------------------------------------------------------------------------------

    def called(self, key):
        found = self.symbols.functions.get(key)
        if found:
            return found.name
        if key in self.symbols.host:
            return self.symbols.host[key]
        stub = self.program.bios(key)
        known = BIOS[stub[0]].get(stub[1]) if stub else None
        return known[1] if isinstance(known, tuple) else self.program.symbol(key)

    def constant(self, value, module=0, bits=False):
        value &= MASK
        if on_stack(value):
            return "&" + self.stack(value)
        if value >> 24 == 0x80 and value != 0x80000000:
            key = self.program.find(module, value)
            if key is not None:
                return self.called(key)
            known = self.symbols.at(value, module)
            if known:
                return "&" + known
            text = self.program.string(module, value)
            return repr(text) if text else f"&g_{value:08X}"
        if bits or abs(signed(value)) >= 0x10000 or value == 0x80000000:
            return hex(value) if value > 9 else str(value)
        return str(signed(value))

    # ---- what the headers know of a place -----------------------------------------------------------------

    @staticmethod
    def pointee(kind):
        """the structure that a value of a type points to"""
        m = re.fullmatch(r"REF\(struct (\w+)\)|(?:const )?struct (\w+) \*", kind or "")
        return (m[1] or m[2]) if m else None

    def sized(self, kind):
        """how many bytes a type takes, None if that is not known"""
        inner = re.fullmatch(r"struct (\w+)", kind)
        if inner:
            try:
                return int(self.symbols.sizes.get(inner[1], ""), 0)
            except ValueError:
                return None
        return 1 if DECLARED.get(kind, "w")[-1] == "b" else 2 if DECLARED.get(kind, "w")[-1] == "h" else 4

    def inside(self, kind, name, dimensions, offset):
        """(text, type) of what is `offset` bytes into something declared as `kind name dimensions`, or None"""
        counts = re.findall(r"\[([^\]]*)\]", dimensions)
        size = self.sized(kind)
        if counts:
            if not size:
                return None
            steps = []
            for i in range(len(counts)):
                inner = size
                for c in counts[i + 1:]:
                    if not c.isdigit():
                        return None
                    inner *= int(c)
                if i and offset // inner >= int(counts[i]) or not i and counts[0].isdigit() and offset // inner >= int(counts[0]):
                    return None
                steps.append(f"[{offset // inner}]")
                offset %= inner
            name += "".join(steps)
        structure = re.fullmatch(r"struct (\w+)", kind)
        if structure and (offset or structure[1] in self.symbols.structs):
            found = self.field(structure[1], offset)
            return (f"{name}.{found[0]}", found[1]) if found else (name, kind) if not offset else None
        return (name, kind) if not offset else None

    def field(self, structure, offset):
        """(name, type) of the part of a structure at an offset, or None"""
        fields = self.symbols.structs.get(structure, {})
        for at in sorted((o for o in fields if o <= offset), reverse=True):     # one can lie inside of another
            kind, name, dimensions = fields[at]
            found = self.inside(kind, name, dimensions, offset - at)
            if found:
                return found
        return None

    def data_at(self, address, module):
        """(name, type) of a place in the game's data, or None. A word can have a name of its own inside of something that has
        one, so if the nearest name before the address does not reach as far, another one may."""
        near = [d for d in self.symbols.data.values() if d.key >> 32 in (0, module) and 0 <= address - (d.key & MASK) < 0x4000]
        for d in sorted(near, key=lambda d: (d.key & MASK, d.key), reverse=True):
            found = self.inside(d.type, d.name, d.dimensions, address - (d.key & MASK))
            if found:
                return found
        return None

    def points_to(self, e, m):
        """the structure that an expression points to, if the headers say so"""
        if e[0] == "v":
            return self.types.get(e[1])
        if e[0] == "m" and e[1] == "w":
            found = self.place(e[2], m)
            return self.pointee(found[1]) if found else None
        if e[0] == "c" and e[1] >> 24 == 0x80:
            near = [d for d in self.symbols.data.values() if d.key >> 32 in (0, m) and 0 <= e[1] - (d.key & MASK) < 0x4000]
            d = max(near, key=lambda d: (d.key & MASK, d.key)) if near else None
            return self.structure_in(d.type, e[1] - (d.key & MASK), bool(d.dimensions)) if d else None
        if is_op(e, "+") and e[3][0] == "c":
            return self.structure_in(f"struct {self.points_to(e[2], m)}", signed(e[3][1]), True)
        return None

    def structure_in(self, kind, offset, many):
        """the structure that begins `offset` bytes into one of a type, or into an array of them"""
        inner = re.fullmatch(r"struct (\w+)", kind)
        if not inner or inner[1] not in self.symbols.structs:
            return None
        size = self.sized(kind)
        if not offset or (many and size and offset % size == 0):
            return inner[1]
        fields = {o: f for o, f in self.symbols.structs[inner[1]].items() if o <= offset}
        if offset < 0 or not fields or (size and offset >= size):
            return None
        at = max(fields)
        return self.structure_in(fields[at][0], offset - at, bool(fields[at][2]))

    def place(self, at, m):
        """(name, type) of a place in memory by its address, or None"""
        if at[0] == "c":
            return self.data_at(at[1], m) if at[1] >> 24 == 0x80 else None
        base, offset = (at[2], signed(at[3][1])) if is_op(at, "+") and at[3][0] == "c" else (at, 0)
        structure = self.points_to(base, m) if 0 <= offset < 0x100000 else None
        found = self.field(structure, offset) if structure else None
        return (f"{self.show(base, m, False)}->{found[0]}", found[1]) if found else None

    def element(self, address, index, size, m):
        """the text of data[index].field, where the index is in the address as elements times their size"""
        near = [d for d in self.symbols.data.values() if d.key >> 32 in (0, m) and 0 <= address - (d.key & MASK) < 0x400]
        d = max(near, key=lambda d: (d.key & MASK, d.key)) if near else None
        width = self.sized(d.type) if d and d.dimensions.count("[") == 1 else None
        if not width or address - (d.key & MASK) >= width:
            return None
        if width == 1:
            by = self.show(index, m)
        elif is_op(index, "<<") and index[3][0] == "c" and 1 << index[3][1] == width:
            by = self.show(index[2], m)
        elif is_op(index, "*") and index[3] == const(width):
            by = self.show(index[2], m)
        else:
            return None
        found = self.inside(d.type, f"{d.name}[{by}]", "", address - (d.key & MASK))
        if not found or found[1].startswith("struct "):
            return None
        return found[0] + (("" if size == "w" else f".{size}") or ".w" if DECLARED.get(found[1], "w") != size else "")

    def learn(self, name, e, m):
        """a name gets a value: it points to what that points to, unless another value says otherwise"""
        kind = self.points_to(e, m)
        if e == ("v", name) or e == ZERO:
            return
        if name not in self.types:
            self.types[name] = kind
            self.learned |= kind is not None
        elif self.types[name] is not None and kind is not None and self.types[name] != kind:
            self.types[name] = None
            self.torn.add(name)
        elif self.types[name] is None and kind is not None and name not in self.torn:
            self.types[name], self.learned = kind, True

    def stack(self, address):
        text = f"a_{address - STACK:X}" if address >= STACK else f"s_{STACK - address:X}"
        return self.parameters.get(text, text)

    def show(self, e, m=0, outer=True):
        kind = e[0]
        if kind == "c":
            return self.constant(e[1], m)
        if kind == "v":
            return self.parameters.get(e[1], e[1])
        if kind == "m":
            return self.memory(e[1], e[2], m)
        if kind == "u":
            return f"{e[1]}{self.show(e[2], m, False)}"
        if kind == "f":
            return f"{e[1]}({', '.join(self.show(x, m) for x in e[2:])})"
        op = e[1]
        bits = op in ("&", "|", "^")
        a, b = (self.constant(x[1], m, bits) if x[0] == "c" else self.show(x, m, False) for x in e[2:])
        if op == "+" and e[3][0] == "c" and signed(e[3][1]) < 0 and e[3][1] >> 24 != 0x80 and not on_stack(e[3][1]):
            op, b = "-", str(-signed(e[3][1]))
        return f"{a} {op} {b}" if outer else f"({a} {op} {b})"

    def memory(self, size, at, m):
        width = "" if size == "w" else f".{size}"
        found = self.place(at, m) if self.symbols.structs or self.symbols.data else None
        if found and not found[1].startswith("struct "):
            return found[0] + (width or ".w" if DECLARED.get(found[1], "w") != size else "")
        if at[0] == "c":
            address = at[1]
            if on_stack(address):
                return self.stack(address) + width
            if address >> 24 == 0x80:
                return (self.symbols.at(address, m) or f"g_{address:08X}") + width
            return f"[{address:08X}]{width}"
        base, offset = (at[2], signed(at[3][1])) if is_op(at, "+") and at[3][0] == "c" else (at, 0)
        if abs(offset) >= 0x1000000:
            known = self.element(offset & MASK, base, size, m)
            if known:
                return known
            return f"{self.constant(offset, m).removeprefix('&')}[{self.show(base, m)}]{width}"
        return f"{self.show(base, m, False)}[{'-' if offset < 0 else ''}{abs(offset):X}]{width}"

    # ---- one block --------------------------------------------------------------------------------------

    def _known(self, key, start):
        """what the registers hold as a block begins: a constant, an argument, what a call returned, or their own name"""
        regs = {i: ("v", CARRIED[i]) for i in range(CTRL + 32)}
        regs[0] = ZERO
        regs.update({q: ("v", v) if isinstance(v, str) else const(v)
                     for q, v in self.program.constants(key).get(start, {}).items()})
        return regs

    def block(self, key, start, wanted, counter):
        """(the lines of a block, how it ends): None, ("if", condition), ("table", expression), ("return", [values])"""
        p, flow, m = self.program, self.flow, key >> 32
        insns, end, nexts = p.blocks(key)[start]
        entry = p.functions[key].entry
        regs = self._known(key, start)
        names = p.call_names(key)
        saves, lines, uses = flow._saves(key), [], self.uses.setdefault(key, [])
        arguments: dict = {}                                     # stack arguments for the next call, by offset
        touched: set = set()
        emit = lines.append
        text = lambda e, outer=True: self.show(e, m, outer)      # noqa: E731

        def fresh(kind):
            counter[0] += 1
            return f"{kind}{counter[0]}"

        def steady(e, at):
            """does a value read from memory survive a store to `at` (None: a call)?"""
            if e[0] == "m":
                here = e[2][0] == "c" and on_stack(e[2][1])
                if at is None:
                    return False
                there = at[0] == "c" and on_stack(at[1])
                if here != there or e[2][0] == at[0] == "c":
                    return e[2] != at
                return False
            return all(steady(x, at) for x in e[1:] if isinstance(x, tuple))

        def settle(at, only=None):
            """values held in registers that a store or a call would change get a name first"""
            for q in range(1, DATA):
                e = regs[q]
                if mentions_memory(e) and not steady(e, at) and (only is None or q in only):
                    name = fresh("t")
                    for z in range(1, DATA):
                        if regs[z] == e:
                            regs[z] = ("v", name)
                    self.learn(name, e, m)
                    emit(f"{name} = {text(e)}")

        def store(size, at, value):
            uses.append((at, size, True))
            if at[0] == "c" and SP and regs[SP][0] == "c" and 0x10 <= at[1] - regs[SP][1] < 0x40 and size == "w" and \
                    at[1] < STACK and self._passes(key, at[1] - regs[SP][1]):
                arguments[at[1] - regs[SP][1]] = value
                return
            settle(at)
            emit(f"{self.memory(size, at, m)} = {text(value)}")

        def call(to, where, insn):
            if to is not None:
                given = flow.given(to) | flow.passed_on(to) & touched
                takes = [q for q in range(A0, A0 + 4) if q in given]
                if takes:
                    takes = list(range(A0, takes[-1] + 1))
                values = [text(regs[q]) for q in takes]
                values += [text(arguments.pop(at, ("m", "w", join("+", regs[SP], const(at))))) for at in flow.given_on_stack(to)]
                gives = flow.results(to) & {V0, V1}
                name = self.called(to)
            else:
                takes = [q for q in range(A0, A0 + 4) if q in touched or not str(regs[q][1]).startswith("?")]
                values = [text(regs[q]) for q in (range(A0, takes[-1] + 1) if takes else ())]
                values += [text(arguments.pop(at)) for at in sorted(arguments)]
                gives = {V0}
                name = f"(*{text(where)})"
            for at in sorted(arguments):
                emit(f"arg_{at:X} = {text(arguments.pop(at))}")
            settle(None, KEPT)
            result = names[insn.address] if insn is not None and insn.address in names else fresh("t")
            if to is not None and to in self.symbols.functions:
                self.types.setdefault(result, self.pointee(self.symbols.functions[to].returns))
            if any(regs[q] == ("v", result) for q in KEPT):          # from the last time around a loop
                old = fresh("t")
                emit(f"{old} = {result}")
                for q in KEPT:
                    if regs[q] == ("v", result):
                        regs[q] = ("v", old)
            emit((f"{result} = " if gives else "") + f"{name}({', '.join(values)})")
            for q in LOST:
                if q < DATA:
                    regs[q] = ("v", f"?{REGISTER[q]}")
            regs[V0], regs[V1] = ("v", result), ("v", result + ".hi")
            touched.clear()

        for insn in insns:
            op, k, rs, rt, rd = insn.op, insn.kind, insn.rs, insn.rt, insn.rd
            if insn.links:
                where = const(insn.target) if insn.target is not None else regs[rs]
                to = p.find(m, where[1]) if where[0] == "c" else None
                call(to, where, insn)
                continue
            if insn.address in saves or insn.word == 0:
                if insn.op == "lw":
                    regs[rt] = ("v", CARRIED[rt])
                continue
            for q in insn.writes:
                if A0 <= q < A0 + 4:
                    touched.add(q)
            if k == isa.ALU:
                self._alu(insn, regs)
            elif k == isa.LOAD:
                at = join("+", regs[rs], const(insn.imm))
                if op in ("lwl", "lwr"):                        # the two halves of one word, in either order
                    base = join("+", at, const(-3)) if op == "lwl" else at
                    regs[rt] = ("m", "un", base)
                    if op == "lwl":
                        uses.append((base, "un", False))
                else:
                    uses.append((at, SIZES[op], False))
                    regs[rt] = ("m", SIZES[op], at)
            elif k == isa.STORE:
                at = join("+", regs[rs], const(insn.imm))
                if op == "swl":
                    store("un", join("+", at, const(-3)), regs[rt])
                elif op != "swr":
                    store(SIZES[op], at, regs[rt])
            elif k == isa.MULDIV:
                a, b, u = regs[rs], regs[rt], "u" if op[-1] == "u" else ""
                if op[0] == "m":
                    if a[0] == "c":
                        a, b = b, a
                    regs[LO], regs[HI] = join("*", a, b), ("f", "hi64" + u, a, b)
                else:
                    regs[LO], regs[HI] = ("b", "/" + u, a, b), ("b", "%" + u, a, b)
            elif k == isa.HILO:
                r = HI if op.endswith("hi") else LO
                if op[1] == "f":
                    regs[rd] = regs[r]
                else:
                    regs[r] = regs[rs]
            elif k == isa.GTE_MOVE:
                r = (CTRL if op[0] == "c" else DATA) + rd
                if op[1] == "f":
                    name = fresh("t")
                    emit(f"{name} = {REGISTER[r]}")
                    regs[rt] = ("v", name)
                else:
                    emit(f"{REGISTER[r]} = {text(regs[rt])}")
            elif k == isa.GTE_MEM:
                at = join("+", regs[rs], const(insn.imm))
                uses.append((at, "w", op == "swc2"))
                if op == "lwc2":
                    emit(f"{REGISTER[DATA + rt]} = {self.memory('w', at, m)}")
                else:
                    settle(at)
                    emit(f"{self.memory('w', at, m)} = {REGISTER[DATA + rt]}")
            elif k == isa.GTE_CMD:
                emit(self._gte(insn.imm))
            elif k == isa.BREAK:
                emit(f"break {insn.word >> 16 & 0x3FF}")
            else:
                emit(insn.text())
            regs[0] = ZERO

        tail = None
        if end and end[0] == "if":
            insn = end[1]
            a, b = regs[insn.rs], regs[insn.rt] if insn.op in ("beq", "bne") else ZERO
            op = {"beq": "==", "bne": "!=", "blez": "<=", "bgtz": ">", "bltz": "<", "bgez": ">="}[insn.op]
            tail = "if", compare(op, a, b)
            # The delay slot has run already and may have changed what was compared.
            slot = insns[-1] if insns and insns[-1].address == insn.address + 4 else None
            if slot and set(slot.writes) & set(insn.reads):
                tail = "if", compare(op, *self._before(key, start, insn, counter, lines))
        elif end and end[0] == "table":
            tail = "table", regs[end[1].rs], end[2]
            if insns and insns[-1].address == end[1].address + 4 and end[1].rs in insns[-1].writes:
                tail = "table", self._before(key, start, end[1], counter, lines)[0], end[2]
        elif end and end[0] == "return":
            tail = ("return",)
        elif end and end[0] == "call":
            to = p.find(m, end[1]) if end[1] is not None else p.target(key, end[2], {}) if end[2] else None
            where = const(end[1]) if end[1] is not None else regs[end[2].rs]
            call(to if to is not None else p.find(m, where[1]) if where[0] == "c" else None, where, end[2])
            tail = ("return",)
        elif end and end[0] == "stop":
            tail = ("stop",)
        if tail and tail[0] == "return":
            gives = [q for q in (V0, V1) if q in flow.results(key)]
            tail = "return", [regs[q] for q in gives]
            left = regs[V0]
            if not gives and key in p.pointed_at and left != ("v", CARRIED[V0]) and not str(left[1]).startswith("?") and \
                    not mentions(left, CARRIED[V0]):
                emit(f"// v0 is {text(left)} here, for whoever calls it through a pointer")
        for at in sorted(arguments):
            emit(f"arg_{at:X} = {text(arguments.pop(at))}")
        needed = {q for n in nexts if not isinstance(n, tuple) for q in wanted.get(n, ()) if q not in p.constants(key).get(n, ())}
        changed = [(q, regs[q]) for q in sorted(needed) if q < DATA and q not in (0, SP, GP, RA) and
                   regs[q] != ("v", CARRIED[q]) and not str(regs[q][1]).startswith("?")]
        if changed:
            clash = {q for q, _ in changed if any(z != q and mentions(e, CARRIED[q]) for z, e in changed)}
            if tail and tail[0] in ("if", "table") and any(mentions(tail[1], CARRIED[q]) for q, _ in changed):
                name = fresh("t")
                emit(f"{name} = {text(tail[1])}")
                tail = (tail[0], ("v", name), *tail[2:])
            for q in clash:                                      # a value that is overwritten while another still needs it
                name = fresh("t")
                self.learn(name, ("v", CARRIED[q]), m)
                emit(f"{name} = {CARRIED[q]}")
                changed = [(z, self._put(e, CARRIED[q], ("v", name))) for z, e in changed]
            for q, e in changed:
                self.learn(CARRIED[q], e, m)
                emit(f"{CARRIED[q]} = {text(e)}")
        del entry
        return lines, tail

    def _put(self, e, name, value):
        if e == ("v", name):
            return value
        return tuple(self._put(x, name, value) if isinstance(x, tuple) else x for x in e)

    def _before(self, key, start, branch, counter, lines):
        """what a branch compared, if its delay slot changes one of the registers: run the block again without the slot"""
        p = self.program
        insns, _, _ = p.blocks(key)[start]
        regs = self._known(key, start)
        for insn in insns[:-1]:
            if insn.links:
                for q in LOST:
                    regs[q] = ("v", f"?{REGISTER[q]}")
                regs[V0] = ("v", p.call_names(key)[insn.address])
            elif insn.kind == isa.ALU:
                self._alu(insn, regs)
            elif insn.kind == isa.LOAD:
                regs[insn.rt] = ("m", SIZES.get(insn.op, "w"), join("+", regs[insn.rs], const(insn.imm)))
            else:
                for q in insn.writes:
                    regs[q] = ("v", f"(old {REGISTER[q]})")
        return regs[branch.rs], regs[branch.rt] if branch.op in ("beq", "bne") else ZERO

    @functools.lru_cache(None)
    def _most_arguments(self, key):
        """the stack arguments that some call of a function takes"""
        found = set()
        for to in self.program.calls(key):
            found |= set(self.flow.given_on_stack(to)) if to is not None else {0x10}
        return frozenset(found)

    def _passes(self, key, offset):
        return offset in self._most_arguments(key)

    @staticmethod
    def _alu(insn, regs):
        op, a, b, i = insn.op, regs[insn.rs], regs[insn.rt], const(insn.imm)
        u = const(insn.uimm)
        value = None
        if op == "lui":
            value = const(insn.uimm << 16)
        elif op in ("addiu", "addi"):
            value = join("+", a, i)
        elif op in ("andi", "ori", "xori"):
            value = join({"a": "&", "o": "|", "x": "^"}[op[0]], a, u)
        elif op in ("slti", "sltiu"):
            value = ("b", "<" + "u" * (op == "sltiu"), a, i) if not (op == "sltiu" and insn.imm == 1) else compare("==", a, ZERO)
        elif op in ("sll", "srl", "sra"):
            value = join({"sll": "<<", "srl": ">>u", "sra": ">>"}[op], b, const(insn.shamt))
        elif op in ("sllv", "srlv", "srav"):
            value = join({"sllv": "<<", "srlv": ">>u", "srav": ">>"}[op], b, a)
        elif op in ("addu", "add", "subu", "sub", "and", "or", "xor"):
            value = join({"addu": "+", "add": "+", "subu": "-", "sub": "-", "and": "&", "or": "|", "xor": "^"}[op], a, b)
        elif op == "nor":
            value = ("u", "~", join("|", a, b))
        elif op in ("slt", "sltu"):
            value = ("b", "<" + "u" * (op == "sltu"), a, b) if not (op == "sltu" and insn.rs == 0) else compare("!=", b, ZERO)
        if insn.writes:
            regs[insn.writes[0]] = value if value is not None else ("v", f"?? {insn.text()}")

    @staticmethod
    def _gte(word):
        name = isa.GTE_COMMANDS.get(word & 0x3F, hex(word & 0x3F))
        notes = []
        if name == "MVMVA":
            notes = [("RT", "LIGHT", "COLOR", "?")[word >> 17 & 3], ("V0", "V1", "V2", "IR")[word >> 15 & 3],
                     ("TR", "BK", "FC", "0")[word >> 13 & 3]]
        if word >> 19 & 1:
            notes.append(">>12")
        if word >> 10 & 1:
            notes.append("clamp at 0")
        return f"gte {name}" + (f" ({', '.join(notes)})" if notes else "")

    # ---- the whole function -------------------------------------------------------------------------------

    def heading(self, key):
        p, flow = self.program, self.flow
        given = flow.given(key)
        takes = [REGISTER[q] for q in range(A0, A0 + 4) if q in given]
        takes += [f"a_{at:X}" for at in flow.given_on_stack(key)]
        odd = [REGISTER[q] for q in sorted(given) if not A0 <= q < A0 + 4 and q < CTRL]
        gives = [REGISTER[q] for q in sorted(flow.results(key)) if q < CTRL]
        known = self.symbols.functions.get(key)
        takes = [self.parameters.get(name, name) for name in takes]
        text = f"{self.called(key)}({', '.join(takes + odd)})" + (f" gives {', '.join(gives)}" if gives else "")
        notes = [p.show(key), f"{p.size(key)} instructions"]
        callers = p.callers.get(key, [])
        notes.append(f"called by {', '.join(self.called(c) for c in callers[:4])}{' ...' if len(callers) > 4 else ''}"
                     if callers else "no direct caller")
        if key in p.pointed_at:
            notes.append("its address is taken")
        on = [REGISTER[q] for q in sorted(flow.passed_on(key))]
        if on:
            notes.append(f"calls through a pointer, which may take its {', '.join(on)}")
        if known and known.prototype:
            notes.append(f"C: {known.prototype}")
        note = p.config.get("known", {}).get(f"0x{key & MASK:08x}") if not key >> 32 else None
        return f"{text}  // {'; '.join(notes)}" + (f"\n// {note}" if note else "")

    def lift(self, key, marked=()):
        """the pseudo-code of a function, with a word at each block in `marked`"""
        p = self.program
        blocks = p.blocks(key)
        wanted, _ = self.flow.wanted(key, self.flow.results(key), frozenset(range(A0, A0 + 4)))
        self.types, self.torn = {}, set()
        known = self.symbols.functions.get(key)
        self.parameters = {(f"a{i}" if i < 4 else f"a_{4 * i:X}"): given.name for i, given in enumerate(known.parameters if known else ())}
        for i, given in enumerate(known.parameters if known else ()):
            if i < 4:
                self.types[f"a{i}"] = given.pointee.removeprefix("const ").removeprefix("struct ") if given.pointer and \
                    "struct " in given.pointee else self.pointee(given.type)
        for _ in range(6):                                       # until nothing more is known of what points where
            counter, self.learned, self.uses[key] = [0], False, []
            made = {start: self.block(key, start, wanted, counter) for start in sorted(blocks)}
            if not self.learned:
                break
        nexts = {start: [n if not isinstance(n, tuple) else n for n in blocks[start][2]] for start in blocks}
        return self.heading(key) + "\n" + "\n".join(Structure(self, key, made, nexts).lines(marked))


class Structure:
    """Puts blocks into if, else and loop where the way through them allows it, and leaves a goto where not."""

    def __init__(self, reader, key, made, nexts):
        self.reader, self.key, self.m = reader, key, key >> 32
        self.made, self.nexts, self.instead = {}, {}, {}
        self.entry = reader.program.functions[key].entry
        outside = {}
        for b, to in nexts.items():
            here = []
            for n in to:
                if isinstance(n, tuple):                        # a branch that leaves for another function
                    if n not in outside:
                        outside[n] = -len(outside) - 1
                        found = reader.program.find(self.m, n[1])
                        name = reader.called(found) if found is not None else f"f_{n[1]:08X}"
                        self.made[outside[n]] = ([f"return {name}(as it is)"], ("return", []))
                        self.nexts[outside[n]] = []
                    n = outside[n]
                here.append(n)
            self.made[b], self.nexts[b] = made[b], here
        self._tidy()
        self.after = self._postdominators()
        self.loops = self._loops()
        self.printed, self.out, self.labels = set(), [], set()

    def _tidy(self):
        """drop checks that lead to a trap, and blocks in which nothing happens"""
        trap = {b for b, (lines, tail) in self.made.items() if tail == ("stop",) and all(x.startswith("break") for x in lines)}
        for b, (lines, tail) in list(self.made.items()):
            if tail and tail[0] == "if" and any(n in trap for n in self.nexts[b]) and not all(n in trap for n in self.nexts[b]):
                self.nexts[b] = [n for n in self.nexts[b] if n not in trap]
                self.made[b] = lines, None
        again = True
        while again:
            again = False
            for b, (lines, tail) in list(self.made.items()):
                if tail and tail[0] == "if" and len(self.nexts[b]) == 2 and self.nexts[b][0] == self.nexts[b][1]:
                    self.nexts[b], self.made[b], again = self.nexts[b][:1], (lines, None), True
                if not lines and tail is None and len(self.nexts[b]) == 1 and b != self.nexts[b][0] and b != self.entry:
                    to = self.instead[b] = self.nexts[b][0]
                    for a in self.nexts:
                        if b in self.nexts[a]:
                            self.nexts[a], again = [to if n == b else n for n in self.nexts[a]], True
        reached, todo = {self.entry}, [self.entry]
        while todo:
            for n in self.nexts[todo.pop()]:
                if n not in reached:
                    reached.add(n)
                    todo.append(n)
        self.made = {b: v for b, v in self.made.items() if b in reached}
        self.nexts = {b: v for b, v in self.nexts.items() if b in reached}

    def _postdominators(self):
        """{block: the next one that every way from it leads through, or None}"""
        order, seen = [], set()

        def walk(b):
            stack = [(b, iter(self.nexts[b]))]
            seen.add(b)
            while stack:
                node, rest = stack[-1]
                for n in rest:
                    if n not in seen:
                        seen.add(n)
                        stack.append((n, iter(self.nexts[n])))
                        break
                else:
                    order.append(node)
                    stack.pop()
        walk(self.entry)
        every = set(order)
        post = {b: ({b} if not self.nexts[b] else every) for b in order}
        again = True
        while again:
            again = False
            for b in order:
                if self.nexts[b]:
                    now = set.intersection(*(post[n] for n in self.nexts[b])) | {b}
                    if now != post[b]:
                        post[b], again = now, True
        found = {}
        for b in order:
            others = post[b] - {b}
            found[b] = next((n for n in others if post[n] == others), None) if self._ends(b, post) else None
        return found

    def _ends(self, b, post):
        return len(post[b]) < len(self.nexts) + 1

    def _loops(self):
        """{first block of a loop: every block in it}"""
        before = collections.defaultdict(set)
        for b, to in self.nexts.items():
            for n in to:
                before[n].add(b)
        dominators = {b: set(self.nexts) for b in self.nexts}
        dominators[self.entry] = {self.entry}
        again = True
        while again:
            again = False
            for b in self.nexts:
                if b != self.entry:
                    now = {b} | (set.intersection(*(dominators[a] for a in before[b])) if before[b] else set())
                    if now != dominators[b]:
                        dominators[b], again = now, True
        loops = {}
        for b, to in self.nexts.items():
            for n in to:
                if n in dominators[b]:
                    body, todo = {n, b}, [b] if b != n else []
                    while todo:
                        for a in before[todo.pop()]:
                            if a not in body:
                                body.add(a)
                                todo.append(a)
                    loops[n] = loops.get(n, set()) | body
        return loops

    # ---- printing -------------------------------------------------------------------------------------------

    def put(self, depth, text):
        self.out.append("   " * depth + text)

    def go(self, to, then, loop, depth):
        """say how control gets to `to`, if it does not get there by itself"""
        if to == then:
            return
        lines, tail = self.made[to]
        if tail and tail[0] == "return" and len(lines) < 3:     # say it again rather than point to it
            for line in lines:
                self.put(depth, line)
            self.put(depth, f"return {', '.join(self.reader.show(v, self.m) for v in tail[1])}".rstrip())
        elif loop and to == loop[0]:
            self.put(depth, "continue")
        elif loop and to == loop[1]:
            self.put(depth, "break")
        else:
            self.labels.add(to)
            self.put(depth, f"goto L{to & 0xFFFF:04X}")

    def region(self, b, then, loop, depth, stops):
        """print from block b on until `then`, which comes next by itself"""
        show = lambda e: self.reader.show(e, self.m)            # noqa: E731
        while b != then:
            if b in self.printed or b in stops or (loop and b in loop[:2]):
                self.go(b, then, loop, depth)
                return
            if b in self.loops and (not loop or loop[0] != b) and b not in self.printed:
                body = self.loops[b]
                follow = self.after.get(b)
                while follow is not None and follow in body:
                    follow = self.after.get(follow)
                if follow is None:
                    leaving = [n for a in sorted(body) for n in self.nexts[a] if n not in body]
                    follow = next((n for n in leaving if self.nexts[n] or len(leaving) == 1), None)
                self.put(depth, "loop {")
                self.one(b, b, (b, follow), depth + 1, stops | ({then} if then is not None else set()))
                self.put(depth, "}")
                if follow is None:
                    return
                b = follow
                continue
            b = self.one(b, then, loop, depth, stops)
            if b is None:
                return
        del show

    def one(self, b, then, loop, depth, stops):
        """print a block and what depends on how it ends; the block to go on with, or None"""
        show = lambda e: self.reader.show(e, self.m)            # noqa: E731
        lines, tail = self.made[b]
        self.printed.add(b)
        self.out.append(("label", b))
        for line in lines:
            self.put(depth, line)
        to = self.nexts[b]
        in_loop = loop and loop[0] == b                          # printing the first block of a loop from region()
        rest = None
        if tail is None:
            rest = to[0] if to else None
        elif tail[0] == "return":
            values = ", ".join(show(v) for v in tail[1])
            self.put(depth, f"return {values}".rstrip())
        elif tail[0] == "stop":
            pass
        elif tail[0] == "if":
            merge = self.after.get(b)
            if merge in stops and merge != then or loop and merge == loop[1]:
                merge = then if merge == then else None
            yes, no = to
            inner = stops | ({then} if then is not None else set())
            goal = merge if merge is not None else then
            if yes == goal and no != goal:
                self.put(depth, f"if {show(negate(tail[1]))} {{")
                self.region(no, goal, loop, depth + 1, inner)
            else:
                self.put(depth, f"if {show(tail[1])} {{")
                leaves = no != goal and self._left(yes)
                self.region(yes, None if leaves else goal, loop, depth + 1, inner | ({goal} if goal is not None else set()))
                if no != goal:
                    if leaves:
                        self.put(depth, "}")
                        rest = no
                        if not in_loop:
                            return rest
                        self.region(rest, then, loop, depth, stops)
                        return None
                    self.put(depth, "} else {")
                    self.region(no, goal, loop, depth + 1, inner)
            self.put(depth, "}")
            rest = merge
        elif tail[0] == "table":
            merge = self.after.get(b)
            cases = collections.defaultdict(list)
            for i, n in enumerate(tail[2]):
                while n in self.instead and n not in self.made:
                    n = self.instead[n]
                cases[n].append(i)
            by = tail[1]
            if by[0] == "m" and is_op(by[2], "+") and is_op(by[2][2], "<<") and by[2][2][3] == const(2):
                by = by[2][2][2]
            self.put(depth, f"switch {show(by)} {{")
            inner = stops | ({then} if then is not None else set())
            goal = merge if merge is not None else then
            for n, which in cases.items():
                self.put(depth, f"case {', '.join(map(str, which))}:")
                self.region(n, goal, loop, depth + 1, inner | set(cases) - {n})
                if not re.match(r" *(return|goto|break|continue)\b", str(self.out[-1])):
                    self.put(depth + 1, "break")
            self.put(depth, "}")
            rest = merge
        if in_loop and rest is not None:
            self.region(rest, then, loop, depth, stops)
            return None
        return rest

    def _left(self, b):
        """does the way from here end without coming back?"""
        seen, todo = set(), [b]
        while todo:
            a = todo.pop()
            if a in seen or len(seen) > 6:
                return False
            seen.add(a)
            if self.made[a][1] and self.made[a][1][0] in ("return", "stop"):
                continue
            if len(self.nexts[a]) != 1:
                return False
            todo += self.nexts[a]
        return True

    def lines(self, marked=()):
        self.region(self.entry, None, None, 1, set())
        left = [b for b in sorted(self.nexts) if b not in self.printed]
        while left:                                             # what is only reached by a goto
            self.labels.add(left[0])
            self.region(left[0], None, None, 1, set())
            left = [b for b in sorted(self.nexts) if b not in self.printed]
        text = []
        for line in self.out:
            if isinstance(line, tuple):
                if line[1] in self.labels:
                    text.append(f" L{line[1] & 0xFFFF:04X}:")
                if line[1] in marked:
                    text.append(f"?? never compared: {line[1]:08x}")
            else:
                text.append(line)
        return tidy(text)


def tidy(lines):
    """drop the temporaries nobody reads"""
    while True:
        uses = collections.Counter(re.findall(r"\b[tc]\d+\b", "\n".join(lines)))
        keep = [line for line in lines if not ((m := re.match(r"^ *(t\d+) = ", line)) and uses[m.group(1)] == 1)]
        if len(keep) == len(lines):
            break
        lines = keep
    text = "\n".join(lines)
    read = set(re.findall(r"\bc\d+\b(?! = )", text))
    return re.sub(r"\b(c\d+) = ", lambda m: m.group(0) if m.group(1) in read else "", text).split("\n")


def base_and_offset(e):
    return (e[2], signed(e[3][1])) if is_op(e, "+") and e[3][0] == "c" and e[3][1] >> 24 != 0x80 else (e, 0)


def main(game, command, argv):
    parser = argparse.ArgumentParser(prog=f"{game.script} {command}", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--edition", help=f"which build of the game (default: {game.editions[0].name})")
    many = {"read": "functions (name, address or overlay:address), or a stretch as LOW-HIGH", "list": "LOW-HIGH, or an overlay",
            "uses": "addresses or names of data, or a stretch as LOW-HIGH", "fields": "functions, each with :a0, :a1 ... if only "
            "one argument matters, or names of data that hold a pointer"}[command]
    parser.add_argument("what", nargs="*" if command == "list" else "+", help=many)
    if command == "read":
        parser.add_argument("--missing", action="store_true", help="mark the parts that the last `check` went through with no trial")
    args = parser.parse_args(argv)
    program = Program(game, game.edition(args.edition))
    flow = Flow(program)
    reader = Reader(program, flow)
    keys = lambda text: select(program, reader.symbols, text)    # noqa: E731
    if command == "read":
        checked = {}
        if args.missing:
            from .check import folder_of
            note = folder_of(game, game.edition(args.edition)) / "checked.json"
            checked = json.loads(note.read_text(encoding="utf-8")) if note.is_file() else {}
        for text in args.what:
            for key in keys(text):
                if key not in flow._own:
                    print(f"{reader.called(key)}  // {program.show(key)}: a library's. Whatever stands in for it is written from "
                          "what it does, never from its code, so it is not shown.\n")
                    continue
                print(reader.lift(key, checked.get(program.show(key), {}).get("missing", ())), end="\n\n")
    elif command == "list":
        chosen = [k for text in args.what for k in keys(text)] or program.own
        ported = reader.symbols.ported
        for key in chosen:
            to = [k for k in dict.fromkeys(program.calls(key))]
            names = [reader.called(k) if k is not None else "(pointer)" for k in to]
            print(f"{program.show(key):16} {program.size(key):5}  callers {len(program.callers.get(key, [])):3}"
                  f"{'+' if key in program.pointed_at else ' '} {'C ' if key in ported else '  '} {reader.called(key)}"
                  f"  -> {' '.join(names[:10])}{' ...' if len(names) > 10 else ''}")
    elif command == "uses":
        spans = []
        for text in args.what:
            low, _, high = re.sub(r"\b\w+:", "", text).partition("-")          # an overlay's name changes nothing here
            a = reader.symbols.address_of(low)
            a = int(low, 16) if a is None else a
            spans.append((a, int(high, 16) if high else a + 1))
        for key, uses in sorted(reader.everywhere().items()):
            seen = collections.Counter()
            for at, size, writes in uses:
                base, offset = base_and_offset(at)
                for e in (at, base):
                    if e[0] == "c" and any(low <= e[1] < high for low, high in spans):
                        seen[f"{'writes' if writes else 'reads'} {reader.memory(size, at, key >> 32)}"] += 1
            for text, n in seen.items():
                print(f"{program.show(key):16} {reader.called(key):32} {text}{f' x{n}' if n > 1 else ''}")
    elif command == "fields":
        fields = collections.defaultdict(lambda: collections.defaultdict(set))
        for text in args.what:
            name, _, register = text.partition(":a")
            address = reader.symbols.address_of(name)
            chosen = program.entries if address is not None else keys(name)
            every = reader.everywhere()
            for key in chosen:
                for at, size, writes in every[key]:
                    base, offset = base_and_offset(at)
                    if address is not None:
                        if base == ("m", "w", const(address)):
                            fields[name][offset].add((size, writes, reader.called(key)))
                    elif base[0] == "v" and base[1] in ("a0", "a1", "a2", "a3") and (not register or base[1] == "a" + register):
                        fields[f"{reader.called(key)} {base[1]}"][offset].add((size, writes, reader.called(key)))
        for name, offsets in fields.items():
            print(name)
            for offset, how in sorted(offsets.items()):
                sizes = "/".join(sorted({s for s, _, _ in how}))
                who = sorted({w for _, _, w in how})
                print(f"  {offset:4X} {sizes:6} {'r' if any(not w for _, w, _ in how) else '-'}"
                      f"{'w' if any(w for _, w, _ in how) else '-'}  {', '.join(who[:6])}{' ...' if len(who) > 6 else ''}")
    return 0


def select(program, symbols, text):
    """the functions a word on the command line means"""
    if text in symbols.by_name:
        return [symbols.by_name[text]]
    if re.fullmatch(r"[0-9a-fA-F]{8}-[0-9a-fA-F]{8}", text):
        low, high = (int(x, 16) for x in text.split("-"))
        return [k for k in program.own if low <= k < high]
    m = re.fullmatch(r"(\w+):([0-9a-fA-F]{8})-(?:\w+:)?([0-9a-fA-F]{8})", text)
    if m and m[1] in program.modules[1:]:
        module, low, high = program.modules.index(m[1]), int(m[2], 16), int(m[3], 16)
        return [k for k in program.entries if k >> 32 == module and low <= k & MASK < high]
    if text in program.modules[1:]:
        m = program.modules.index(text)
        return [k for k in program.entries if k >> 32 == m]
    m = re.fullmatch(r"(?:f_)?(?:(\w+)[:_])?([0-9a-fA-F]{8})", text)
    if not m:
        raise SystemExit(f"{text}: no function has this name")
    key = program.key((f"{m[1]}:" if m[1] else "") + m[2])
    if key not in program.functions:
        raise SystemExit(f"{text}: no function begins there")
    return [key]
