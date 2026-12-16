#!/usr/bin/env python3
"""Survey a PlayStation (MIPS R3000A) binary: code, functions, BIOS calls, hardware, GTE.

The first pass toward the library boundary. It reads a PS-X EXE, or a raw
overlay given its load address, and reports:

- code: found by following control flow from the entry point, every `jal`
  target, `addiu sp, sp, -n` prologues that follow a `jr ra`, and code
  addresses stored as data (callbacks); what is never reached stays data;
- BIOS call stubs: `li t2, 0xA0/0xB0/0xC0` + `jr t2` + `li t1, n` (the A, B and
  C function tables of psx-spx, "BIOS Function Summary");
- hardware access, two ways: loads and stores through a `lui 0x1F80/0x9F80/0xBF80`
  base, and loads of data words that hold an I/O address (the PSY-Q libraries
  keep most register addresses in variables); grouped by the I/O map of psx-spx;
- GTE use: COP2 operations and LWC2/SWC2 transfers, per function;
- calls that leave the binary (into overlays, or back into the program that
  loaded an overlay).

Read-only; standard library only; Python 3.10 or newer.

    python -B tools/psxscan.py ../psx-work/extracted/SLUS_000.00 --tsv ../psx-work/functions.tsv
    python -B tools/psxscan.py ../psx-work/ovl/level1.ovr --base 0x80122600 --tsv ../psx-work/level1.tsv

Every result is a candidate: a heuristic finds it, a person or a test confirms it.
"""
from __future__ import annotations

import argparse
import bisect
import collections
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from recomp.mips import analysis, isa  # noqa: E402

# I/O map (psx-spx, "Memory Map" and "I/O Map"). Start, end (exclusive), group.
IO_GROUPS = [
    (0x1F800000, 0x1F800400, "scratchpad"),
    (0x1F801000, 0x1F801024, "memctrl"),
    (0x1F801040, 0x1F801050, "sio0-pad-card"),
    (0x1F801050, 0x1F801060, "sio1-serial"),
    (0x1F801060, 0x1F801064, "ram-size"),
    (0x1F801070, 0x1F801078, "irq"),
    (0x1F801080, 0x1F801100, "dma"),
    (0x1F801100, 0x1F801130, "timers"),
    (0x1F801800, 0x1F801804, "cdrom"),
    (0x1F801810, 0x1F801818, "gpu"),
    (0x1F801820, 0x1F801828, "mdec"),
    (0x1F801C00, 0x1F802000, "spu"),
    (0x1F802000, 0x1F803000, "expansion2"),
]

LOADS = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x32}
STORES = {0x28, 0x29, 0x2A, 0x2B, 0x2E, 0x3A}

# Names for BIOS functions that PSY-Q's libapi/libc wrap, from psx-spx "BIOS Function Summary".
# Only well-known entries are named; others print as A(nn), B(nn), C(nn). Check psx-spx before relying on one.
BIOS_NAMES = {
    ("A", 0x00): "FileOpen", ("A", 0x02): "FileRead", ("A", 0x04): "FileClose",
    ("A", 0x13): "SaveState", ("A", 0x14): "RestoreState", ("A", 0x15): "strcat",
    ("A", 0x17): "strcmp", ("A", 0x18): "strncmp", ("A", 0x19): "strcpy", ("A", 0x1A): "strncpy",
    ("A", 0x1B): "strlen", ("A", 0x25): "toupper", ("A", 0x26): "tolower",
    ("A", 0x28): "bzero", ("A", 0x2A): "memcpy", ("A", 0x2B): "memset", ("A", 0x2F): "rand",
    ("A", 0x30): "srand", ("A", 0x33): "malloc", ("A", 0x34): "free", ("A", 0x39): "InitHeap",
    ("A", 0x3F): "printf", ("A", 0x44): "FlushCache", ("A", 0x49): "GPU_cw",
    ("A", 0x72): "CdRemove", ("A", 0xA0): "WarmBoot",
    ("B", 0x07): "DeliverEvent", ("B", 0x08): "OpenEvent", ("B", 0x09): "CloseEvent",
    ("B", 0x0A): "WaitEvent", ("B", 0x0B): "TestEvent", ("B", 0x0C): "EnableEvent",
    ("B", 0x0D): "DisableEvent", ("B", 0x12): "InitPad", ("B", 0x13): "StartPad",
    ("B", 0x14): "StopPad", ("B", 0x17): "ReturnFromException",
    ("B", 0x18): "SetDefaultExitFromException", ("B", 0x19): "SetCustomExitFromException",
    ("B", 0x20): "UnDeliverEvent", ("B", 0x32): "FileOpen", ("B", 0x33): "FileSeek",
    ("B", 0x34): "FileRead", ("B", 0x35): "FileWrite", ("B", 0x36): "FileClose",
    ("B", 0x42): "firstfile", ("B", 0x43): "nextfile", ("B", 0x44): "FileRename",
    ("B", 0x45): "FileDelete", ("B", 0x4A): "InitCard", ("B", 0x4B): "StartCard",
    ("B", 0x4C): "StopCard", ("B", 0x4E): "write_card_sector", ("B", 0x4F): "read_card_sector",
    ("B", 0x50): "allow_new_card", ("B", 0x54): "GetLastError", ("B", 0x56): "GetC0Table",
    ("B", 0x57): "GetB0Table", ("B", 0x5B): "ChangeClearPad",
    ("C", 0x02): "SysEnqIntRP", ("C", 0x03): "SysDeqIntRP", ("C", 0x0A): "ChangeClearRCnt",
}

GTE_COMMAND_NAMES = {
    0x01: "RTPS", 0x06: "NCLIP", 0x0C: "OP", 0x10: "DPCS", 0x11: "INTPL", 0x12: "MVMVA", 0x13: "NCDS",
    0x14: "CDP", 0x16: "NCDT", 0x1B: "NCCS", 0x1C: "CC", 0x1E: "NCS", 0x20: "NCT", 0x28: "SQR",
    0x29: "DCPL", 0x2A: "DPCT", 0x2D: "AVSZ3", 0x2E: "AVSZ4", 0x30: "RTPT", 0x3D: "GPF", 0x3E: "GPL",
    0x3F: "NCCT",
}


def io_group(address: int) -> str | None:
    physical = address & 0x1FFFFFFF
    for start, end, name in IO_GROUPS:
        if start <= physical < end:
            return name
    if 0x1F800000 <= physical < 0x1F803000:
        return "io-other"
    return None


def simm16(word: int) -> int:
    imm = word & 0xFFFF
    return imm - 0x10000 if imm & 0x8000 else imm


def valid(word: int) -> bool:
    return isa.decode(word, 0).kind != isa.INVALID


def Binary(path: str, base: int | None) -> analysis.Image:
    """A PS-X EXE's text, or a raw overlay loaded at `base`."""
    return analysis.Image.from_file(path, base)


find_bios_stubs = analysis.find_bios_stubs


def jump_table(binary: analysis.Image, jr_address: int, register: int) -> list[int]:
    table = analysis.jump_table(binary, jr_address, register)
    return table.targets if table else []


def discover(binary: analysis.Image, extra_roots: set[int]):
    """Follow control flow. Returns code addresses, function starts, jal counts, calls leaving the binary."""
    return analysis.discover_code(binary, extra_roots)


def scan(binary: analysis.Image, extra_roots: set[int] | None = None) -> dict:
    words = binary.words
    base = binary.base
    stubs = find_bios_stubs(binary)

    program = analysis.analyse(binary, extra_roots)
    code, jal_counts, external = program.code, program.jal_counts, program.external
    pointer_roots = program.roots_from_pointers
    ordered = program.entries

    def owner(address: int) -> int | None:
        index = bisect.bisect_right(ordered, address) - 1
        return ordered[index] if index >= 0 else None

    # Data words holding I/O addresses: the variables PSY-Q reads register addresses from.
    io_variables: dict[int, str] = {}
    for i, word in enumerate(words):
        address = base + 4 * i
        if address in code:
            continue
        if (word >> 16) in (0x1F80, 0x9F80, 0xBF80):
            group = io_group(word)
            if group and group != "scratchpad":
                io_variables[address] = group

    hardware: dict[int, collections.Counter[str]] = collections.defaultdict(collections.Counter)
    sites = []
    for i, word in enumerate(words):
        pc = base + 4 * i
        if pc not in code or word >> 26 != 0x0F:
            continue
        register = (word >> 16) & 31
        upper = (word & 0xFFFF) << 16
        value = upper
        for j in range(i + 1, min(i + 24, len(words))):
            site = base + 4 * j
            if site not in code:
                break
            w = words[j]
            op = w >> 26
            rs, rt = (w >> 21) & 31, (w >> 16) & 31
            if rs == register and (op in LOADS or op in STORES):
                address = (value + simm16(w)) & 0xFFFFFFFF
                group = io_group(address)
                how = "direct"
                if group is None and address in io_variables and op == 0x23:
                    group, how = io_variables[address], "via variable"
                if group:
                    function = owner(site)
                    hardware[function][group] += 1
                    sites.append((site, function, address, group, "w" if op in STORES else "r", how))
                if op in LOADS and rt == register:
                    break
                continue
            if op in (0x09, 0x0D) and rs == register and rt == register:  # addiu / ori into itself
                value = (value + simm16(w)) & 0xFFFFFFFF if op == 0x09 else value | (w & 0xFFFF)
                continue
            writes = None
            if op == 0 and (w & 0x3F) not in (0x08, 0x0C, 0x0D, 0x11, 0x13, 0x18, 0x19, 0x1A, 0x1B):
                writes = (w >> 11) & 31
            elif op in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F) or op in LOADS:
                writes = rt
            elif op == 0x03:
                writes = 31
            if writes == register:
                break
            if op == 0x02 or (op == 0 and (w & 0x3F) == 0x08):  # the block ends (delay slot not followed)
                break

    gte: collections.Counter[int] = collections.Counter()
    gte_commands: collections.Counter[int] = collections.Counter()
    for i, word in enumerate(words):
        pc = base + 4 * i
        if pc not in code:
            continue
        op = word >> 26
        if op == 0x12 or op in (0x32, 0x3A):
            gte[owner(pc)] += 1
            if op == 0x12 and (word >> 25) & 1:
                gte_commands[word & 0x3F] += 1

    callers: dict[int, set[int]] = collections.defaultdict(set)
    for pc in code:
        word = binary.word(pc)
        if word >> 26 == 0x03:
            target = ((pc + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)
            if binary.contains(target):
                callers[target].add(owner(pc))

    return {
        "code": code, "functions": ordered, "callers": callers, "jal": jal_counts, "external": external, "bios": stubs,
        "hardware": hardware, "sites": sites, "io_variables": io_variables, "gte": gte,
        "gte_commands": gte_commands, "pointer_roots": pointer_roots,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("binary", help="a PS-X EXE, or a raw overlay with --base")
    parser.add_argument("--base", type=lambda s: int(s, 0), help="load address of a raw overlay")
    parser.add_argument("--tsv", help="write one row per function to this file")
    parser.add_argument("--sites", help="write one row per hardware access to this file")
    parser.add_argument("--roots", help="extra function starts: comma-separated addresses, e.g. the "
                                        "addresses the main program calls in an overlay")
    parser.add_argument("--lib-start", type=lambda s: int(s, 0),
                        help="first address of the linked libraries; adds a boundary summary and "
                             "library/called_from_game columns to --tsv")
    args = parser.parse_args(argv)

    binary = Binary(args.binary, args.base)
    roots = {int(x, 0) for x in args.roots.split(",") if x.strip()} if args.roots else None
    r = scan(binary, roots)
    functions, bios, hardware, gte = r["functions"], r["bios"], r["hardware"], r["gte"]

    print(f"{args.binary}: {binary.kind}, {len(binary.code)} bytes at {binary.base:#010x}..{binary.end:#010x}"
          + (f", entry {binary.entry:#010x}" if binary.entry is not None else ""))
    print(f"code                 {4 * len(r['code'])} bytes reached ({100 * 4 * len(r['code']) / len(binary.code):.1f}%)")
    print(f"function starts      {len(functions)} ({len(r['jal'])} called with jal, "
          f"{len(r['pointer_roots'])} found through code pointers in data)")
    by_table = collections.Counter(t for t, _ in bios.values())
    print(f"BIOS call stubs      {len(bios)}  " + "  ".join(f"{t}: {n}" for t, n in sorted(by_table.items())))
    groups = collections.Counter()
    for counter in hardware.values():
        groups.update(counter)
    io_functions = [f for f, c in hardware.items() if any(g != "scratchpad" for g in c)]
    print(f"I/O functions        {len(io_functions)} touch I/O registers; {len(r['sites'])} access sites; "
          f"{len(r['io_variables'])} data words hold an I/O address")
    for group, count in groups.most_common():
        print(f"    {group:<14} {count:5d} accesses in {sum(1 for c in hardware.values() if group in c)} functions")
    if io_functions:
        print(f"    I/O functions span {min(io_functions):#010x}..{max(io_functions):#010x}")
    print(f"GTE                  {sum(gte.values())} COP2/LWC2/SWC2 instructions in {len(gte)} functions")
    if r["gte_commands"]:
        print("    commands " + "  ".join(f"{GTE_COMMAND_NAMES.get(c, hex(c))}: {n}"
                                         for c, n in r["gte_commands"].most_common()))
    external = r["external"]
    if external:
        print(f"calls leaving binary {sum(external.values())} to {len(external)} targets, "
              f"{min(external):#010x}..{max(external):#010x}")

    lib_start = args.lib_start
    boundary: set[int] = set()
    if lib_start is not None:
        library = [f for f in functions if f >= lib_start]
        game = [f for f in functions if f < lib_start]
        boundary = {f for f in library if any(c is not None and c < lib_start for c in r["callers"].get(f, ()))}
        stray = [f for f in game if any(g != "scratchpad" for g in hardware.get(f, {}))]
        print(f"library boundary     {len(game)} game functions below {lib_start:#010x}, {len(library)} library "
              f"functions, {len(boundary)} of them called from game code")
        print(f"    game functions touching I/O registers: {len(stray)}"
              + (" (" + ", ".join(f"{f:#010x}" for f in stray[:8]) + ")" if stray else ""))
        print(f"    GTE in game code: {sum(n for f, n in gte.items() if f is not None and f < lib_start)} instructions "
              f"in {sum(1 for f in gte if f is not None and f < lib_start)} functions")

    if args.tsv:
        with open(args.tsv, "w", encoding="utf-8", newline="\n") as out:
            columns = "address\tbytes\tjal_callers\tbios\thardware\tgte_ops"
            if lib_start is not None:
                columns += "\tlibrary\tcalled_from_game"
            out.write(columns + "\n")
            for index, start in enumerate(functions):
                end = functions[index + 1] if index + 1 < len(functions) else binary.end
                stub = bios.get(start)
                stub_text = ""
                if stub:
                    stub_text = f"{stub[0]}({stub[1]:02X})"
                    if stub in BIOS_NAMES:
                        stub_text += f" {BIOS_NAMES[stub]}"
                hw = ",".join(f"{g}:{n}" for g, n in sorted(hardware.get(start, {}).items()))
                row = f"{start:#010x}\t{end - start}\t{r['jal'].get(start, 0)}\t{stub_text}\t{hw}\t{gte.get(start, 0)}"
                if lib_start is not None:
                    row += f"\t{'yes' if start >= lib_start else ''}\t{'yes' if start in boundary else ''}"
                out.write(row + "\n")
        print(f"wrote {len(functions)} functions to {args.tsv}")
    if args.sites:
        with open(args.sites, "w", encoding="utf-8", newline="\n") as out:
            out.write("site\tfunction\taddress\tgroup\taccess\thow\n")
            for site, function, address, group, kind, how in sorted(r["sites"]):
                func = f"{function:#010x}" if function is not None else ""
                out.write(f"{site:#010x}\t{func}\t{address:#010x}\t{group}\t{kind}\t{how}\n")
        print(f"wrote {len(r['sites'])} hardware access sites to {args.sites}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
