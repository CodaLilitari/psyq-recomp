"""Find the code in a PlayStation binary and divide it into functions.

Two passes. `discover_code` follows control flow from a set of roots and finds
every reachable instruction and every function start (the entry point, `jal`
targets, BIOS call stubs, `addiu sp, sp, -n` prologues right after a `jr ra`,
and code addresses kept in data). `build_functions` then walks each function on
its own: branches and jumps stay inside it unless they land on another
function's start, which makes them tail calls; `jal` only records a call.
Functions may share code: each gets its own copy, which is what a recompiler
that emits one C function per guest function needs.

Everything here is a heuristic over machine code; the results are candidates
that the recompiler states in its report, and a person or a test confirms.
"""
from __future__ import annotations

import bisect
import collections
import struct
from dataclasses import dataclass, field

from . import isa

JR_RA = 0x03E00008
JR_T2 = 0x01400008


class Image:
    """Code and data loaded at a known address: a PS-X EXE's text, or a raw overlay."""

    def __init__(self, base: int, data: bytes, entry: int | None = None, kind: str = "raw", header: dict | None = None):
        data = data[:len(data) & ~3]
        self.base, self.code, self.entry, self.kind = base, data, entry, kind
        self.header = header or {}
        self.words = struct.unpack_from(f"<{len(data) // 4}I", data)
        self.end = base + len(data)
        self._insns: dict[int, isa.Insn] = {}

    @classmethod
    def from_bytes(cls, data: bytes, base: int | None = None) -> "Image":
        if data[:8] == b"PS-X EXE":
            names = ("pc0", "gp0", "t_addr", "t_size", "d_addr", "d_size", "b_addr", "b_size", "s_addr", "s_size")
            header = dict(zip(names, struct.unpack_from("<10I", data, 0x10)))
            text = data[0x800:0x800 + header["t_size"]]
            return cls(header["t_addr"], text, header["pc0"], "PS-X EXE", header)
        if base is None:
            raise ValueError("not a PS-X EXE: the load address is needed")
        return cls(base, data)

    @classmethod
    def from_file(cls, path: str, base: int | None = None) -> "Image":
        with open(path, "rb") as handle:
            data = handle.read()
        try:
            return cls.from_bytes(data, base)
        except ValueError:
            raise SystemExit(f"{path}: not a PS-X EXE; give its load address with --base") from None

    def contains(self, address: int) -> bool:
        return self.base <= address < self.end and not address & 3

    def word(self, address: int) -> int:
        return self.words[(address - self.base) >> 2]

    def insn(self, address: int) -> isa.Insn | None:
        """The decoded instruction at `address`, or None if it is outside the image or not an instruction."""
        found = self._insns.get(address)
        if found is None:
            if not self.contains(address):
                return None
            found = isa.decode(self.word(address), address)
            self._insns[address] = found
        return None if found.kind == isa.INVALID else found


def find_bios_stubs(image: Image) -> dict[int, tuple[str, int]]:
    """`li t2, 0xA0/0xB0/0xC0 ; jr t2 ; li t1, n`: the BIOS function tables of psx-spx."""
    stubs = {}
    words = image.words
    for i in range(len(words) - 2):
        first, second, third = words[i], words[i + 1], words[i + 2]
        if second == JR_T2 and (first & 0xFFFFFF0F) == 0x240A0000 and (first & 0xFF) in (0xA0, 0xB0, 0xC0) \
                and (third >> 16) == 0x2409:
            stubs[image.base + 4 * i] = ({0xA0: "A", 0xB0: "B", 0xC0: "C"}[first & 0xFF], third & 0xFFFF)
    return stubs


def _constant(image: Image, address: int, register: int, depth: int = 0) -> int | None:
    """The value `register` holds just before `address`, if a short run of lui/addiu/ori before it sets it."""
    if register == 0:
        return 0
    if depth > 4:
        return None
    for back in range(1, 16):
        at = address - 4 * back
        insn = image.insn(at)
        if insn is None or insn.ends_block:
            return None
        if register not in insn.writes:
            continue
        if insn.op == "lui":
            return insn.uimm << 16
        if insn.op in ("addiu", "addi", "ori"):
            base = _constant(image, at, insn.rs, depth + 1)
            if base is None:
                return None
            return (base + insn.imm) & 0xFFFFFFFF if insn.op != "ori" else base | insn.uimm
        return None
    return None


def _constant_in_function(image: Image, address: int, register: int, limit: int = 1024) -> int | None:
    """Like `_constant`, but looking back across branches to the last write of `register`, stopping at
    the `jr ra` that ends the previous function. For a base kept in a saved register."""
    if register == 0:
        return 0
    at = address
    for _ in range(limit):
        at -= 4
        insn = image.insn(at)
        if insn is None or (insn.register_jump and insn.rs == isa.RA):
            return None
        if register not in insn.writes:
            continue
        if insn.op == "lui":
            return insn.uimm << 16
        if insn.op in ("addiu", "ori"):
            base = _constant_in_function(image, at, insn.rs, limit)
            if base is None:
                return None
            return (base + insn.imm) & 0xFFFFFFFF if insn.op == "addiu" else base | insn.uimm
        return None
    return None


@dataclass
class JumpTable:
    jr: int
    table: int
    targets: list[int]
    bounded: bool          # size taken from the `sltiu` bounds check, not guessed


def jump_table(image: Image, jr_address: int, register: int) -> JumpTable | None:
    """A `lui ; addu ; lw r, lo(base) ; jr r` switch: the table address, and its size from `sltiu`."""
    load_at = None
    for back in range(1, 8):
        at = jr_address - 4 * back
        insn = image.insn(at)
        if insn is None:
            return None
        if register in insn.writes:
            if insn.op == "lw":
                load_at = insn
            break
    if load_at is None:
        return None
    base = _constant(image, load_at.address, load_at.rs)
    if base is None:
        # lw r, lo(x) with x = addu(lui'd register, index): look through the addu.
        for back in range(1, 8):
            at = load_at.address - 4 * back
            insn = image.insn(at)
            if insn is None:
                break
            if load_at.rs in insn.writes:
                if insn.op == "addu":
                    for side in (insn.rs, insn.rt):
                        base = _constant(image, at, side)
                        if base is not None:
                            break
                break
    if base is None:
        # The base is often set once at the top of the function and kept in a saved register.
        base_register = load_at.rs
        for back in range(1, 8):
            at = load_at.address - 4 * back
            insn = image.insn(at)
            if insn is None:
                break
            if base_register in insn.writes:
                if insn.op == "addu":
                    for side in (insn.rs, insn.rt):
                        base = _constant_in_function(image, at, side)
                        if base is not None:
                            break
                break
        else:
            base = _constant_in_function(image, load_at.address, base_register)
    if base is None:
        return None
    table = (base + load_at.imm) & 0xFFFFFFFF

    # The bounds check: `sltiu t, index, n` followed by a branch on t.
    count = None
    for back in range(1, 20):
        at = jr_address - 4 * back
        insn = image.insn(at)
        if insn is None or insn.register_jump or insn.kind in (isa.JUMP, isa.CALL):
            break
        if insn.op == "sltiu" and insn.rt:
            between = [image.insn(a) for a in range(at + 4, jr_address, 4)]
            if any(b is not None and b.kind == isa.BRANCH and insn.rt in b.reads for b in between):
                count = insn.uimm
                break
    targets = []
    cursor = table
    limit = count if count is not None else 512
    while image.contains(cursor) and len(targets) < limit:
        target = image.word(cursor)
        if not image.contains(target) or image.insn(target) is None or abs(target - jr_address) > 0x10000:
            if count is not None:
                return None
            break
        targets.append(target)
        cursor += 4
    if not targets:
        return None
    return JumpTable(jr_address, table, targets, count is not None)


def _switch_table(image: Image, pc: int, reg: int,
                  extra_switches: dict[int, list[int]] | None) -> JumpTable | None:
    if extra_switches and pc in extra_switches:
        return JumpTable(pc, 0, list(extra_switches[pc]), True)
    return jump_table(image, pc, reg)


def discover_code(image: Image, roots: set[int], tables: dict[int, JumpTable] | None = None,
                  extra_switches: dict[int, list[int]] | None = None
                  ) -> tuple[set[int], set[int], collections.Counter, collections.Counter]:
    """Follow control flow from `roots`. Returns code addresses, function starts, jal counts, calls leaving the
    image; switch tables found on the way go into `tables`."""
    code: set[int] = set()
    slots: set[int] = set()
    functions: set[int] = {r for r in roots if image.contains(r)}
    jal_counts: collections.Counter[int] = collections.Counter()
    external: collections.Counter[int] = collections.Counter()
    work = sorted(functions)
    queued = set(work)

    def push(address: int, is_function: bool = False) -> None:
        if not image.contains(address):
            return
        if is_function:
            functions.add(address)
        if address not in queued:
            queued.add(address)
            work.append(address)

    def take_delay(address: int) -> None:
        if image.insn(address) is not None:
            # The slot runs before the transfer, but its fallthrough has not been
            # walked yet. Another branch can target the slot as ordinary code.
            slots.add(address)

    while work:
        pc = work.pop()
        while pc not in code:
            insn = image.insn(pc)
            if insn is None:
                break
            code.add(pc)
            kind = insn.kind
            if kind == isa.CALL or (kind == isa.BRANCH and insn.links):
                if image.contains(insn.target):
                    jal_counts[insn.target] += 1
                    push(insn.target, True)
                else:
                    external[insn.target] += 1
                pc += 4
                continue
            if kind == isa.JUMP:
                take_delay(pc + 4)
                push(insn.target)
                break
            if kind == isa.BRANCH:
                push(insn.target)
                if insn.ends_block:
                    take_delay(pc + 4)
                    break
                pc += 4
                continue
            if insn.register_jump:
                take_delay(pc + 4)
                if insn.rs != isa.RA:
                    table = _switch_table(image, pc, insn.rs, extra_switches)
                    if table:
                        if tables is not None:
                            tables[pc] = table
                        for target in table.targets:
                            push(target)
                break
            if kind == isa.BREAK:
                break
            pc += 4
    code.update(slots)
    return code, functions, jal_counts, external


def prologue_roots(image: Image) -> set[int]:
    """`addiu sp, sp, -n` two words after a `jr ra`: a function that follows another."""
    roots = set()
    words = image.words
    for i, word in enumerate(words[:-2]):
        follow = words[i + 2]
        if word == JR_RA and (follow >> 16) == 0x27BD and follow & 0x8000:
            roots.add(image.base + 4 * (i + 2))
    return roots


def starts_like_function(image: Image, address: int) -> bool:
    """A prologue, or an instruction right after a `jr ra` and its delay slot."""
    if image.insn(address) is None:
        return False
    word = image.word(address)
    prologue = (word >> 16) == 0x27BD and bool(word & 0x8000)
    return prologue or (image.contains(address - 8) and image.word(address - 8) == JR_RA)


def pointer_roots(image: Image, code: set[int], skip: set[int] | None = None,
                  target: Image | None = None, target_code: set[int] | None = None) -> set[int]:
    """Code addresses kept in data words (callbacks, handler tables) that look like function starts. `skip`:
    data words already explained, such as switch tables. `target`, `target_code`: the image the addresses
    point into and its known code, when that is not `image` itself."""
    target = target or image
    target_code = code if target_code is None else target_code
    roots = set()
    for i, word in enumerate(image.words):
        address = image.base + 4 * i
        if address in code or (skip and address in skip) or not target.contains(word) or word in target_code:
            continue
        if starts_like_function(target, word):
            roots.add(word)
    return roots


def address_roots(image: Image, code: set[int], known: set[int], target: Image | None = None) -> set[int]:
    """Function addresses built in code with `lui` + `addiu`/`ori` (a callback being installed), where the
    address starts like a function in `target` (default: `image` itself) and is not `known`."""
    target = target or image
    roots = set()
    for pc in sorted(code):
        insn = image.insn(pc)
        if insn is None or insn.op != "lui" or not insn.rt:
            continue
        for at in range(pc + 4, pc + 36, 4):
            follow = image.insn(at)
            if follow is None or at not in code or follow.register_jump or follow.kind == isa.JUMP:
                break
            if follow.op in ("addiu", "ori") and follow.rs == insn.rt:
                low = follow.imm if follow.op == "addiu" else follow.uimm
                address = ((insn.uimm << 16) + low) & 0xFFFFFFFF
                if address not in known and starts_like_function(target, address):
                    roots.add(address)
                break
            if insn.rt in follow.writes:
                break
    return roots


@dataclass
class Function:
    entry: int
    body: list[int] = field(default_factory=list)       # instruction addresses, sorted; delay slots included
    labels: set[int] = field(default_factory=set)        # targets of branches and jumps inside the function
    jump_tables: dict[int, JumpTable] = field(default_factory=dict)
    calls: set[int] = field(default_factory=set)         # jal/bal targets inside the image
    external_calls: set[int] = field(default_factory=set)
    tail_calls: set[int] = field(default_factory=set)    # branches and jumps to another function's start
    falls_into: dict[int, int] = field(default_factory=dict)  # last address of a run -> function it runs into
    indirect_jumps: list[int] = field(default_factory=list)   # jr reg (not ra) with no table found
    broken: dict[int, str] = field(default_factory=dict)      # address -> why the path stops there
    load_hazards: dict[int, str] = field(default_factory=dict)  # load address -> where its delay slot reads it
    delay_inputs: dict[int, set[int]] = field(default_factory=dict)  # successor -> possible old register reads


@dataclass
class Program:
    image: Image
    entries: list[int]
    functions: dict[int, Function]
    code: set[int]
    bios_stubs: dict[int, tuple[str, int]]
    jal_counts: collections.Counter
    external: collections.Counter
    roots_from_pointers: set[int]
    tables: dict[int, JumpTable]

    def owner(self, address: int) -> int | None:
        index = bisect.bisect_right(self.entries, address) - 1
        return self.entries[index] if index >= 0 else None


def _walk_function(image: Image, entry: int, entries: set[int],
                   extra_switches: dict[int, list[int]] | None = None) -> Function:
    func = Function(entry)
    body: set[int] = set()
    walked: set[int] = set()
    work = [entry]

    def other_function(address: int) -> bool:
        return address != entry and address in entries

    def goto(address: int) -> None:
        if other_function(address):
            func.tail_calls.add(address)
        elif not image.contains(address) or image.insn(address) is None:
            func.broken.setdefault(address, "branch target is not code")
        else:
            func.labels.add(address)
            work.append(address)

    while work:
        pc = work.pop()
        while pc not in walked:
            if other_function(pc):
                # Ran into the next function without a jump: the C function calls it and returns.
                func.falls_into[pc - 4] = pc
                break
            insn = image.insn(pc)
            if insn is None:
                func.broken[pc] = "not an instruction" if image.contains(pc) else "outside the image"
                break
            walked.add(pc)
            body.add(pc)
            if insn.has_delay_slot:
                slot = image.insn(pc + 4)
                if slot is None:
                    func.broken[pc + 4] = "delay slot is not an instruction"
                    break
                if slot.has_delay_slot:
                    func.broken[pc + 4] = "branch in a delay slot"
                body.add(pc + 4)
                kind = insn.kind
                if kind == isa.CALL or (kind == isa.BRANCH and insn.links):
                    if image.contains(insn.target):
                        func.calls.add(insn.target)
                    else:
                        func.external_calls.add(insn.target)
                    pc += 8
                    continue
                if kind == isa.JALR and insn.links:
                    pc += 8
                    continue
                if kind == isa.BRANCH:
                    goto(insn.target)
                    if insn.ends_block:
                        break
                    pc += 8
                    continue
                if kind == isa.JUMP:
                    goto(insn.target)
                    break
                if insn.register_jump:
                    if insn.rs != isa.RA:
                        table = _switch_table(image, pc, insn.rs, extra_switches)
                        if table:
                            func.jump_tables[pc] = table
                            for target in table.targets:
                                goto(target)
                        else:
                            func.indirect_jumps.append(pc)
                    break
            if insn.kind == isa.BREAK:
                break
            pc += 4
    func.body = sorted(body)
    _find_load_hazards(image, func, body)
    return func


# Loads whose result arrives one instruction late (psx-spx, "CPU Load Delay"); the coprocessor reads too.
_DELAYED = {"lb", "lbu", "lh", "lhu", "lw", "lwl", "lwr", "mfc0", "mfc2", "cfc2"}


def _find_load_hazards(image: Image, func: Function, body: set[int]) -> None:
    for pc in func.body:
        load = image.insn(pc)
        if load is None or load.op not in _DELAYED or not load.writes:
            continue
        register = load.writes[0]
        previous = image.insn(pc - 4)
        in_delay_slot = previous is not None and previous.has_delay_slot and pc - 4 in body
        successors = set()
        if not in_delay_slot or pc in func.labels:
            # A branch delay slot can also be reached as an ordinary instruction.
            successors.add(pc + 4)
        if in_delay_slot:
            # The next executed instruction may be nowhere near the load. A call's return
            # address is not the next instruction, except for a conditional link not taken.
            if previous.kind in (isa.BRANCH, isa.JUMP) and not previous.links:
                successors.add(previous.target)
            if previous.kind == isa.BRANCH and not previous.ends_block:
                successors.add(pc + 4)
            if previous.address in func.jump_tables:
                successors.update(func.jump_tables[previous.address].targets)

        successors.intersection_update(body)
        readers = set()
        for succ in successors:
            s = image.insn(succ)
            # LWL/LWR forward a pending merge value, but their address still uses the old base.
            if register in s.reads and (s.op not in ("lwl", "lwr") or s.rs == register):
                readers.add(succ)
        if not readers:
            continue
        func.load_hazards[pc] = ("read after the branch at " + ", ".join(f"{s:#010x}" for s in sorted(readers))
                                 if in_delay_slot else "next instruction")
        # Even a successor that doesn't read this register must end its delay.
        for succ in successors:
            inputs = func.delay_inputs.setdefault(succ, set())
            if succ in readers:
                inputs.add(register)


def analyse(image: Image, extra_roots: set[int] | None = None, use_pointers: bool = True,
            extra_switches: dict[int, list[int]] | None = None) -> Program:
    stubs = find_bios_stubs(image)
    roots = set(stubs) | prologue_roots(image) | {a for a in (extra_roots or ()) if image.contains(a)}
    if image.entry is not None:
        roots.add(image.entry)
    tables: dict[int, JumpTable] = {}
    code, functions, jal_counts, external = discover_code(image, roots, tables, extra_switches)
    from_pointers: set[int] = set()
    if use_pointers:
        slots = {t.table + 4 * i for t in tables.values() if t.table for i in range(len(t.targets))}
        from_pointers = pointer_roots(image, code, slots)
        if from_pointers:
            more_code, more_functions, more_jal, more_external = discover_code(image, from_pointers, tables, extra_switches)
            code |= more_code
            functions |= more_functions
            jal_counts.update(more_jal)
            external.update(more_external)
    # Callbacks installed by code (`la reg, handler`), until no new ones turn up.
    for _ in range(4):
        more = address_roots(image, code, functions)
        if not more:
            break
        more_code, more_functions, more_jal, more_external = discover_code(image, more, tables, extra_switches)
        code |= more_code
        functions |= more_functions | more
        jal_counts.update(more_jal)
        external.update(more_external)
        from_pointers |= more
    # Where setjmp returns a second time is a function start too: the BIOS's exception exit (A(13h)
    # SaveState with B(19h) SetCustomExitFromException) and longjmp come back there with v0 = 1.
    setjmp_stubs = {a for a, call in stubs.items() if call == ("A", 0x13)}
    for pc in sorted(code):
        insn = image.insn(pc)
        if insn is not None and insn.kind == isa.CALL and insn.target in setjmp_stubs and image.insn(pc + 8):
            functions.add(pc + 8)
    entries = sorted(functions)
    entry_set = set(entries)
    built = {entry: _walk_function(image, entry, entry_set, extra_switches) for entry in entries}
    return Program(image, entries, built, code, stubs, jal_counts, external, from_pointers, tables)


def roots_into(program: Program, other: Program) -> set[int]:
    """Functions of `other`, loaded beside `program`, that `program` uses and `other`'s own analysis did not
    find: the ones it calls, and the ones whose address it builds in code or keeps in data. An overlay is
    often the only user of a function in the main program."""
    known = set(other.functions)
    called = {t for f in program.functions.values() for t in f.external_calls if other.image.contains(t)}
    return ((called - known) | address_roots(program.image, program.code, known, other.image)
            | pointer_roots(program.image, program.code, None, other.image, other.code))
