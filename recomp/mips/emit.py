"""Turn the functions found by `analysis` into C11, one C function per guest function.

The generated code works on a `psx_cpu` (runtime/psx.h). Per instruction:

- a branch's condition is evaluated before its delay slot runs, then the delay
  slot, then the jump; `goto` inside the function, a call and `return` when the
  target is another function's start (a tail call);
- `jal` sets ra, runs the delay slot and calls the target's C function; a call
  that leaves the image, `jalr` and `jr` to a register go through `psx_call`,
  which finds the function at run time (overlays, callbacks, BIOS vectors);
- `jr ra` returns; `jr` through a switch table becomes a C `switch`;
- a load whose next instruction reads the loaded register (the R3000A's load
  delay slot) is emitted so that instruction sees the old value;
- r0 is never written; `add`, `addi` and `sub` check for overflow;
- DIV/DIVU, LWL/LWR/SWL/SWR, COP0 and GTE moves call the runtime's helpers.

Each generated line carries the address and disassembly of its instruction.
"""
from __future__ import annotations

import io
from dataclasses import dataclass, field

from . import isa
from .analysis import Function, Program, _constant

HEADER = '#include "psx.h"\n'


def fname(address: int, prefix: str = "") -> str:
    """The C name of the guest function at `address`; overlays put their name in `prefix`, since
    several of them can have code at the same address."""
    return f"f_{prefix}{address:08X}"


def label(address: int) -> str:
    return f"L_{address:08X}"


def reg(n: int, override: dict[int, str] | None = None) -> str:
    if n == 0:
        return "0u"
    if override and n in override:
        return override[n]
    return f"c->r[{n}]"


# Virtual time, in CPU cycles (psx-spx, "CPU Specifications" and "Memory Map"): instructions come from
# the instruction cache at one a cycle; a load from main RAM costs about five, a store goes through the
# write queue; MULT is 6 to 13 cycles, DIV 36; GTE commands 8 to 39 (psx-spx, "GTE Command Summary").
# Scratchpad accesses are counted as RAM ones: the base register is not known when the code is emitted.
def insn_cycles(insn: isa.Insn) -> int:
    if insn.kind in (isa.LOAD, isa.GTE_MEM) and insn.op != "swc2":
        return 5
    if insn.kind == isa.STORE or insn.op == "swc2":
        return 2
    if insn.kind == isa.MULDIV:
        return 9 if insn.op in ("mult", "multu") else 36
    if insn.kind == isa.GTE_CMD:
        return {0x01: 15, 0x30: 23, 0x12: 8, 0x06: 8, 0x2D: 5, 0x2E: 6, 0x13: 19, 0x16: 44, 0x1B: 17, 0x3F: 39,
                0x1E: 14, 0x20: 30, 0x28: 5, 0x0C: 6, 0x3D: 5, 0x3E: 5, 0x10: 8, 0x2A: 17, 0x11: 8, 0x14: 13,
                0x1C: 11, 0x29: 8}.get(insn.imm & 0x3F, 10)
    return 1


def imm32(value: int) -> str:
    return f"0x{value & 0xFFFFFFFF:08X}u"


@dataclass
class Options:
    overrides: dict[int, str] = field(default_factory=dict)   # guest address -> native C function name
    comments: bool = True
    prefix: str = ""                                          # C name prefix, for an overlay's functions


class FunctionEmitter:
    def __init__(self, program: Program, func: Function, options: Options):
        self.program, self.func, self.options = program, func, options
        self.image = program.image
        self.entries = set(program.entries)
        self.out = io.StringIO()
        self.body = set(func.body)
        self.labels = set(func.labels)
        self.notes: list[str] = []

    # ---- helpers -------------------------------------------------------------------------------
    def fname(self, address: int) -> str:
        return fname(address, self.options.prefix)

    def line(self, text: str, indent: int = 1) -> None:
        self.out.write("    " * indent + text + "\n")

    def comment(self, insn: isa.Insn) -> str:
        return f"/* {insn.address:08x}: {insn.text()} */" if self.options.comments else ""

    def call_target(self, target: int, pc: int) -> str:
        """C statement that calls the guest function at `target`."""
        if target in self.entries:
            return f"{self.fname(target)}(c);"
        return f"psx_call(c, {imm32(target)}, {imm32(pc)});"

    def goto_or_tail(self, target: int, pc: int, backward_check: bool = True) -> str:
        if target != self.func.entry and target in self.entries:
            return f"{{ {self.fname(target)}(c); return; }}"
        if target in self.body:
            loop = f"PSX_LOOP(c, {imm32(pc)}); " if backward_check and target <= pc else ""
            return f"{{ {loop}goto {label(target)}; }}"
        return f"psx_bad_jump(c, {imm32(pc)}, {imm32(target)});"

    # ---- straight-line instructions ----------------------------------------------------------
    def simple(self, insn: isa.Insn, override: dict[int, str] | None = None) -> list[str]:
        """C statements for an instruction with no delay slot. `override` maps registers to the C
        expressions to read them from (the old value in a load delay slot)."""
        R = lambda n: reg(n, override)  # noqa: E731
        op, rs, rt, rd = insn.op, insn.rs, insn.rt, insn.rd
        pc = imm32(insn.address)
        k = insn.kind

        def dest(n: int, expr: str) -> list[str]:
            return [] if n == 0 else [f"c->r[{n}] = {expr};"]

        if k == isa.ALU:
            if op == "sll":
                return dest(rd, f"{R(rt)} << {insn.shamt}") if insn.word else []
            if op == "srl":
                return dest(rd, f"{R(rt)} >> {insn.shamt}")
            if op == "sra":
                return dest(rd, f"(uint32_t)((int32_t){R(rt)} >> {insn.shamt})")
            if op == "sllv":
                return dest(rd, f"{R(rt)} << ({R(rs)} & 31)")
            if op == "srlv":
                return dest(rd, f"{R(rt)} >> ({R(rs)} & 31)")
            if op == "srav":
                return dest(rd, f"(uint32_t)((int32_t){R(rt)} >> ({R(rs)} & 31))")
            if op in ("add", "addi", "sub"):
                b = R(rt) if op != "addi" else imm32(insn.imm)
                target = rd if op != "addi" else rt
                if op == "sub":
                    check = "((a ^ b) & (a ^ s)) >> 31"
                    calc = "a - b"
                else:
                    check = "((a ^ s) & (b ^ s)) >> 31"
                    calc = "a + b"
                store = f" c->r[{target}] = s;" if target else ""
                return [f"{{ uint32_t a = {R(rs)}, b = {b}, s = {calc}; "
                        f"if ({check}) psx_overflow(c, {pc});{store} }}"]
            if op == "addu":
                return dest(rd, f"{R(rs)} + {R(rt)}")
            if op == "subu":
                return dest(rd, f"{R(rs)} - {R(rt)}")
            if op == "and":
                return dest(rd, f"{R(rs)} & {R(rt)}")
            if op == "or":
                return dest(rd, f"{R(rs)} | {R(rt)}")
            if op == "xor":
                return dest(rd, f"{R(rs)} ^ {R(rt)}")
            if op == "nor":
                return dest(rd, f"~({R(rs)} | {R(rt)})")
            if op == "slt":
                return dest(rd, f"(int32_t){R(rs)} < (int32_t){R(rt)}")
            if op == "sltu":
                return dest(rd, f"{R(rs)} < {R(rt)}")
            if op == "addiu":
                return dest(rt, f"{R(rs)} + {imm32(insn.imm)}" if rs else imm32(insn.imm))
            if op == "slti":
                return dest(rt, f"(int32_t){R(rs)} < {insn.imm}")
            if op == "sltiu":
                return dest(rt, f"{R(rs)} < {imm32(insn.imm)}")
            if op == "andi":
                return dest(rt, f"{R(rs)} & 0x{insn.uimm:04X}u")
            if op == "ori":
                return dest(rt, f"{R(rs)} | 0x{insn.uimm:04X}u" if rs else f"0x{insn.uimm:04X}u")
            if op == "xori":
                return dest(rt, f"{R(rs)} ^ 0x{insn.uimm:04X}u")
            if op == "lui":
                return dest(rt, imm32(insn.uimm << 16))
        if k == isa.MULDIV:
            if op == "mult":
                return [f"{{ int64_t p = (int64_t)(int32_t){R(rs)} * (int32_t){R(rt)}; "
                        f"c->lo = (uint32_t)p; c->hi = (uint32_t)((uint64_t)p >> 32); }}"]
            if op == "multu":
                return [f"{{ uint64_t p = (uint64_t){R(rs)} * {R(rt)}; c->lo = (uint32_t)p; c->hi = (uint32_t)(p >> 32); }}"]
            if op == "div":
                return [f"psx_div(c, {R(rs)}, {R(rt)});"]
            if op == "divu":
                return [f"psx_divu(c, {R(rs)}, {R(rt)});"]
        if k == isa.HILO:
            return {"mfhi": dest(rd, "c->hi"), "mflo": dest(rd, "c->lo"),
                    "mthi": [f"c->hi = {R(rs)};"], "mtlo": [f"c->lo = {R(rs)};"]}[op]
        if k == isa.LOAD:
            return dest(rt, self.load_expr(insn, override))
        if k == isa.STORE:
            address = f"{R(rs)} + {imm32(insn.imm)}"
            return [f"psx_{op}(c, {address}, {R(rt)}, {pc});"]
        if k == isa.SYSCALL:
            return [f"psx_syscall(c, {pc});"]
        if k == isa.BREAK:
            return [f"psx_break(c, {pc}, 0x{(insn.word >> 6) & 0xFFFFF:X}u);"]
        if k == isa.COP0:
            if op == "mfc0":
                return dest(rt, f"psx_mfc0(c, {rd}, {pc})")
            if op == "mtc0":
                return [f"psx_mtc0(c, {rd}, {R(rt)}, {pc});"]
            return [f"psx_rfe(c, {pc});"]
        if k == isa.GTE_MOVE:
            if op == "mfc2":
                return dest(rt, f"gte_read_data(c, {rd})")
            if op == "cfc2":
                return dest(rt, f"gte_read_ctrl(c, {rd})")
            if op == "mtc2":
                return [f"gte_write_data(c, {rd}, {R(rt)});"]
            return [f"gte_write_ctrl(c, {rd}, {R(rt)});"]
        if k == isa.GTE_MEM:
            address = f"{R(rs)} + {imm32(insn.imm)}"
            if op == "lwc2":
                return [f"gte_write_data(c, {rt}, psx_lw(c, {address}, {pc}));"]
            return [f"psx_sw(c, {address}, gte_read_data(c, {rt}), {pc});"]
        if k == isa.GTE_CMD:
            return [f"gte_command(c, 0x{insn.imm:07X}u, {pc});"]
        raise ValueError(f"{insn.address:#010x}: no C for {insn.text()}")

    def load_expr(self, insn: isa.Insn, override: dict[int, str] | None = None) -> str:
        R = lambda n: reg(n, override)  # noqa: E731
        address = f"{R(insn.rs)} + {imm32(insn.imm)}"
        pc = imm32(insn.address)
        if insn.op in ("lwl", "lwr"):
            return f"psx_{insn.op}(c, {address}, {R(insn.rt)}, {pc})"
        return f"psx_{insn.op}(c, {address}, {pc})"

    def delayed_value(self, insn: isa.Insn) -> str:
        """The value a delayed load (or coprocessor read) produces, as a C expression."""
        if insn.kind == isa.LOAD:
            return self.load_expr(insn)
        if insn.op == "mfc0":
            return f"psx_mfc0(c, {insn.rd}, {imm32(insn.address)})"
        if insn.op == "mfc2":
            return f"gte_read_data(c, {insn.rd})"
        return f"gte_read_ctrl(c, {insn.rd})"

    # ---- control transfers -------------------------------------------------------------------
    def control(self, insn: isa.Insn, slot: isa.Insn, pending: tuple[int, str] | None = None) -> list[str]:
        """C for a branch or jump at `insn` with its delay slot `slot`. `pending`: a delayed load from
        the instruction before (register, temp) that lands after this instruction reads its operands."""
        pc = insn.address
        override = {pending[0]: f"c->r[{pending[0]}]"} if pending else None
        R = lambda n: reg(n, override)  # noqa: E731
        commit = [f"c->r[{pending[0]}] = {pending[1]};"] if pending and pending[0] not in insn.writes else []
        slot_c = self.simple(slot)
        out: list[str] = []
        k, op = insn.kind, insn.op
        if k == isa.BRANCH:
            cond = {
                "beq": f"{R(insn.rs)} == {R(insn.rt)}", "bne": f"{R(insn.rs)} != {R(insn.rt)}",
                "blez": f"(int32_t){R(insn.rs)} <= 0", "bgtz": f"(int32_t){R(insn.rs)} > 0",
                "bltz": f"(int32_t){R(insn.rs)} < 0", "bgez": f"(int32_t){R(insn.rs)} >= 0",
                "bltzal": f"(int32_t){R(insn.rs)} < 0", "bgezal": f"(int32_t){R(insn.rs)} >= 0",
            }[op]
            always = op in ("beq", "bgez", "bgezal") and insn.rs == 0 and (op != "beq" or insn.rt == 0)
            if insn.links:
                out.append(f"{{ int t = {cond};" if not always else "{")
                out += commit
                out.append(f"c->r[31] = {imm32(pc + 8)};")
                out += slot_c
                call = self.call_target(insn.target, pc)
                out.append(call if always else f"if (t) {call}")
                out.append("}")
                return out
            if always:
                out += commit + slot_c
                out.append(self.goto_or_tail(insn.target, pc))
                return out
            out.append(f"{{ int t = {cond};")
            out += commit + slot_c
            out.append(f"if (t) {self.goto_or_tail(insn.target, pc)} }}")
            return out
        if k == isa.JUMP:
            return commit + slot_c + [self.goto_or_tail(insn.target, pc)]
        if k == isa.CALL:
            return commit + [f"c->r[31] = {imm32(pc + 8)};"] + slot_c + [self.call_target(insn.target, pc)]
        if k == isa.JALR:
            out.append(f"{{ uint32_t t = {R(insn.rs)};")
            out += commit
            if insn.rd:
                out.append(f"c->r[{insn.rd}] = {imm32(pc + 8)};")
            out += slot_c
            out.append(f"psx_call(c, t, {imm32(pc)}); }}")
            return out
        if k == isa.JR:
            if insn.rs == isa.RA:
                return commit + slot_c + ["return;"]
            table = self.func.jump_tables.get(pc)
            out.append(f"{{ uint32_t t = {R(insn.rs)};")
            out += commit + slot_c
            if table:
                out.append("switch (t) {")
                for target in dict.fromkeys(table.targets):
                    if target != self.func.entry and target in self.entries:
                        out.append(f"case {imm32(target)}: {self.fname(target)}(c); return;")
                    else:
                        out.append(f"case {imm32(target)}: goto {label(target)};")
                out.append(f"default: psx_bad_jump(c, {imm32(pc)}, t);")
                out.append("} }")
            else:
                out.append(f"psx_call(c, t, {imm32(pc)}); return; }}")
                known = _constant(self.image, pc, insn.rs)
                if known not in (0xA0, 0xB0, 0xC0):     # BIOS stubs jump to a vector: nothing to report
                    self.notes.append(f"{pc:#010x}: jr {isa.GPR_NAMES[insn.rs]} without a table: indirect tail call")
            return out
        raise ValueError(f"{pc:#010x}: not a control transfer")

    # ---- the function ------------------------------------------------------------------------
    def continuation(self, succ: int, need: set[int]) -> str:
        """Where execution goes after a unit whose successor is not the next unit emitted."""
        if succ in self.body:
            need.add(succ)
            return f"goto {label(succ)};"
        if succ in self.entries:
            return f"{self.fname(succ)}(c); return;"
        why = self.func.broken.get(succ, "runs off the end of the code")
        return f'psx_invalid(c, {imm32(succ)}, "{why}");'

    def emit(self) -> str:
        func, image = self.func, self.image
        entry = func.entry
        header = f"void {self.fname(entry)}(psx_cpu *c) {{\n"
        if entry in self.options.overrides:
            return header + f"    {self.options.overrides[entry]}(c);\n}}\n\n"
        body = func.body
        branch_at = {a for a in body if image.insn(a).has_delay_slot}
        slot_of = {a + 4: a for a in branch_at}
        need: set[int] = set(self.labels)
        # Units: (address, C lines, successor or None, cycles, ends a block). Delay slots go with their
        # branch; a delay slot that is also a branch target gets a unit of its own as well.
        units: list[tuple[int, list[str], int | None, int, bool]] = []
        consumed: set[int] = set()
        i = 0
        while i < len(body):
            a = body[i]
            insn = image.insn(a)
            if a in slot_of:
                if a in self.labels:
                    lines = ([self.comment(insn) + " /* delay slot, entered directly */"] if self.options.comments else [])
                    units.append((a, lines + self.simple(insn), a + 4, insn_cycles(insn), False))
                else:
                    consumed.add(a)
                i += 1
                continue
            lines = []
            if insn.has_delay_slot:
                slot = image.insn(a + 4)
                if slot is None:
                    why = func.broken.get(a + 4, "delay slot is not an instruction")
                    if self.options.comments:
                        lines.append(self.comment(insn))
                    lines.append(f'psx_invalid(c, {imm32(a + 4)}, "{why}");')
                    units.append((a, lines, None, insn_cycles(insn), True))
                    i += 1
                    continue
                if self.options.comments:
                    lines += [self.comment(insn), self.comment(slot) + " /* delay slot */"]
                lines += self.control(insn, slot)
                falls = not (insn.ends_block or insn.kind == isa.JR)
                units.append((a, lines, a + 8 if falls else None, insn_cycles(insn) + insn_cycles(slot), True))
                i += 1
                continue
            hazard = func.load_hazards.get(a)
            if self.options.comments:
                lines.append(self.comment(insn))
            if hazard == "next instruction":
                register = insn.writes[0]
                nxt = image.insn(a + 4)
                temp = f"ld_{a:08X}"
                lines.append(f"uint32_t {temp} = {self.delayed_value(insn)}; /* load delay slot: the next instruction reads the old value */")
                direct_target = (a + 4) in self.labels
                if nxt.has_delay_slot:
                    slot = image.insn(a + 8)
                    if slot is None:
                        why = func.broken.get(a + 8, "delay slot is not an instruction")
                        if self.options.comments:
                            lines.append(self.comment(nxt))
                        lines.append(f"c->r[{register}] = {temp};")
                        lines.append(f'psx_invalid(c, {imm32(a + 8)}, "{why}");')
                        if not direct_target:
                            consumed.add(a + 4)
                        units.append((a, lines, None, insn_cycles(insn) + insn_cycles(nxt), True))
                        i += 1
                        continue
                    if self.options.comments:
                        lines += [self.comment(nxt), self.comment(slot) + " /* delay slot */"]
                    lines += self.control(nxt, slot, (register, temp))
                    falls = not (nxt.ends_block or nxt.kind == isa.JR)
                    if not direct_target:
                        consumed.add(a + 4)
                    units.append((a, lines, a + 12 if falls else None,
                                  insn_cycles(insn) + insn_cycles(nxt) + insn_cycles(slot), True))
                    i += 1 if direct_target else 2
                    continue
                if self.options.comments:
                    lines.append(self.comment(nxt))
                lines += self.simple(nxt)
                if register not in nxt.writes:
                    lines.append(f"c->r[{register}] = {temp};")
                if direct_target:
                    if func.load_hazards.get(a + 4) == "next instruction":
                        self.labels.add(a + 8)
                else:
                    consumed.add(a + 4)
                stops = nxt.kind == isa.BREAK
                units.append((a, lines, None if stops else a + 8, insn_cycles(insn) + insn_cycles(nxt), stops))
                i += 1 if direct_target else 2
                continue
            if hazard:
                self.notes.append(f"{a:#010x}: load delay slot across a branch ({hazard}); emitted in program order")
            lines += self.simple(insn)
            stops = insn.kind == isa.BREAK
            units.append((a, lines, None if stops else a + 4, insn_cycles(insn), stops))
            i += 1
        # Successors that are not the next unit need an explicit jump; work them out, then print.
        for n, (a, lines, succ, _, _) in enumerate(units):
            following = units[n + 1][0] if n + 1 < len(units) else None
            if succ is not None and succ != following:
                if succ in consumed:
                    raise ValueError(f"{a:#010x}: falls into {succ:#010x}, which was emitted with another instruction")
                lines.append(self.continuation(succ, need))
        if units and units[0][0] != entry:
            need.add(entry)
        unit_starts = {a for a, *_ in units}
        for target in need:
            if target not in unit_starts:
                raise ValueError(f"{entry:#010x}: label {target:#010x} has no unit")
        # Virtual time: each basic block adds its cycles as it starts.
        block_start = [n == 0 or units[n][0] in need or units[n - 1][4] for n in range(len(units))]
        for n in range(len(units)):
            if not block_start[n]:
                continue
            count = units[n][3]
            m = n + 1
            while m < len(units) and not block_start[m]:
                count += units[m][3]
                m += 1
            units[n][1].insert(0, f"c->cycles += {count};")
        out = io.StringIO()
        out.write(header)
        if units and units[0][0] != entry:
            out.write(f"    goto {label(entry)};\n")
        for a, lines, *_ in units:
            if a in need:
                out.write(f"{label(a)}:;\n")
            for text in lines:
                out.write("    " + text + "\n")
        out.write("}\n\n")
        for a, why in sorted(func.broken.items()):
            self.notes.append(f"{a:#010x}: {why}")
        return out.getvalue()


def overlay_id(name: str) -> str:
    """A C identifier for an overlay file name: `level10b.ovr` gives `level10b`."""
    stem = name.rsplit("/", 1)[-1].rsplit(".", 1)[0]
    ident = "".join(ch if ch.isalnum() else "_" for ch in stem).lower()
    return ident if ident and not ident[0].isdigit() else "o" + ident


def emit_program(program: Program, options: Options | None = None, per_file: int = 150,
                 overlay: str | None = None, samples: int = 32) -> dict[str, str]:
    """C sources for every function, `per_file` functions to a file, plus the function table.

    For an overlay (`overlay` is its file name), the names get the overlay's prefix, the files are
    `ovl_<id>_*`, and the table is a `psx_overlay` named `recomp_overlay_<id>`: its functions with the
    first word of each, and `samples` code words spread over it, by which the runtime tells which
    overlay is in its region at the moment."""
    options = options or Options()
    ident = overlay_id(overlay) if overlay else ""
    if overlay:
        options = Options(overrides=options.overrides, comments=options.comments, prefix=ident + "_")
    stem = f"ovl_{ident}" if overlay else "recomp"
    name = lambda address: fname(address, options.prefix)  # noqa: E731
    files: dict[str, str] = {}
    entries = program.entries
    guard = f"{stem.upper()}_FUNCS_H"
    decls = io.StringIO()
    decls.write(f"/* Generated by psyq-recomp; do not edit. */\n#ifndef {guard}\n#define {guard}\n")
    decls.write(HEADER)
    for e in entries:
        decls.write(f"void {name(e)}(psx_cpu *c);\n")
    for native in sorted(set(options.overrides.values())):
        decls.write(f"void {native}(psx_cpu *c);\n")
    decls.write("#endif\n")
    files[f"{stem}_funcs.h"] = decls.getvalue()
    notes: list[str] = []
    for n in range(0, len(entries), per_file):
        chunk = entries[n:n + per_file]
        out = io.StringIO()
        out.write(f"/* Generated by psyq-recomp; do not edit. */\n#include \"{stem}_funcs.h\"\n\n")
        for e in chunk:
            emitter = FunctionEmitter(program, program.functions[e], options)
            out.write(emitter.emit())
            notes += [f"{name(e)}: {note}" for note in emitter.notes]
        files[f"{stem}_{n // per_file:03d}.c"] = out.getvalue()
    table = io.StringIO()
    table.write(f"/* Generated by psyq-recomp; do not edit. */\n#include \"{stem}_funcs.h\"\n\n")
    if not overlay:
        table.write("const psx_function recomp_functions[] = {\n")
        for e in entries:
            table.write(f"    {{ 0x{e:08X}u, {name(e)} }},\n")
        table.write("};\nconst unsigned recomp_function_count = sizeof recomp_functions / sizeof recomp_functions[0];\n")
    else:
        image = program.image
        table.write("static const psx_overlay_function functions[] = {\n")
        for e in entries:
            table.write(f"    {{ 0x{e:08X}u, {name(e)}, 0x{image.word(e):08X}u }},\n")
        table.write("};\n")
        code = sorted(program.code)
        picked = sorted({code[i * len(code) // samples] for i in range(samples)}) if code else []
        table.write("static const uint32_t samples[] = {\n")
        for a in picked:
            table.write(f"    0x{a:08X}u, 0x{image.word(a):08X}u,\n")
        if not picked:
            table.write("    0u, 0u,\n")
        table.write("};\n")
        table.write(f"const psx_overlay recomp_overlay_{ident} = {{ \"{overlay}\", 0x{image.base:08X}u, "
                    f"{image.end - image.base}u, functions, sizeof functions / sizeof functions[0], samples, "
                    f"{len(picked)}u }};\n")
    files[f"{stem}_table.c"] = table.getvalue()
    files["recomp_notes.txt" if not overlay else f"{stem}_notes.txt"] = "\n".join(notes) + ("\n" if notes else "")
    return files


def emit_overlay_list(overlays: list[str]) -> str:
    """`recomp_overlays.c`: the overlays a program has, for psx_register_overlays (none is fine)."""
    out = io.StringIO()
    out.write("/* Generated by psyq-recomp; do not edit. */\n#include \"psx.h\"\n\n")
    idents = [overlay_id(o) for o in overlays]
    for ident in idents:
        out.write(f"extern const psx_overlay recomp_overlay_{ident};\n")
    out.write("const psx_overlay *const recomp_overlays[] = {")
    out.write(", ".join(f"&recomp_overlay_{ident}" for ident in idents) or "0")
    out.write("};\n")
    out.write(f"const unsigned recomp_overlay_count = {len(idents)}u;\n")
    return out.getvalue()
