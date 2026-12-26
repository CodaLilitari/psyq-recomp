#!/usr/bin/env python3
"""Survey a PlayStation or System 12 MIPS binary: code, functions, BIOS calls, hardware, GTE.

The first pass toward the library boundary. Reads a PS-X EXE, a raw overlay given its load
address, or a System 12 program ROM with a board layout, and reports:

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
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from recomp import system12  # noqa: E402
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
    callees: dict[int, set[int]] = collections.defaultdict(set)
    bios_calls: dict[int, collections.Counter[str]] = collections.defaultdict(collections.Counter)
    for pc in code:
        word = binary.word(pc)
        if word >> 26 == 0x03:
            target = ((pc + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)
            if binary.contains(target):
                callers[target].add(owner(pc))
                if owner(pc) is not None:
                    callees[owner(pc)].add(target)
                stub = stubs.get(target)
                if stub is not None and owner(pc) is not None:
                    bios_calls[owner(pc)][BIOS_NAMES.get(stub, f"{stub[0]}({stub[1]:02X})")] += 1

    def string_at(address: int) -> str | None:
        if not binary.contains(address) or address in code:
            return None
        out = []
        for at in range(address, min(address + 64, binary.end)):
            byte = binary.code[at - base]
            if byte == 0:
                return "".join(out) if len(out) >= 4 else None
            if byte not in (9, 10, 13) and not 0x20 <= byte < 0x7F:
                return None
            out.append(chr(byte))
        return None

    strings: dict[int, list[str]] = collections.defaultdict(list)
    for i, word in enumerate(words):
        pc = base + 4 * i
        if pc not in code or word >> 26 != 0x0F:
            continue
        register = (word >> 16) & 31
        value = (word & 0xFFFF) << 16
        for j in range(i + 1, min(i + 9, len(words))):
            w = words[j]
            op = w >> 26
            rs, rt = (w >> 21) & 31, (w >> 16) & 31
            if op in (0x09, 0x0D) and rs == register and rt == register:
                value = (value + simm16(w)) & 0xFFFFFFFF if op == 0x09 else value | (w & 0xFFFF)
                text = string_at(value)
                if text is not None and owner(pc) is not None and text not in strings[owner(pc)]:
                    strings[owner(pc)].append(text)
                break

    return {
        "code": code, "functions": ordered, "callers": callers, "callees": callees, "jal": jal_counts,
        "external": external, "bios": stubs, "bios_calls": bios_calls, "strings": strings,
        "hardware": hardware, "sites": sites, "io_variables": io_variables, "gte": gte,
        "gte_commands": gte_commands, "pointer_roots": pointer_roots, "unreferenced": program.unreferenced,
    }


# Behaviour hints from strings a function prints or formats. Library error
# messages carry the library's own names; these are the PSY-Q conventions seen
# across games ("CdRewind:", "MDEC", "Spu", ...). Weak evidence: a direct
# hardware touch outranks it, locality is weaker still.
STRING_HINTS = [
    ("libcd", ("Cd", "CD", "cdrom", "Cdl")),
    ("libgpu", ("GPU", "gpu", "DrawSync", "VSync")),
    ("libgte", ("GTE", "gte")),
    ("libsnd", ("Spu", "SPU", "Ss", "snd", "VAB", "SEQ")),
    ("libpress", ("MDEC", "DecDCT", "STR")),
    ("libpad", ("Pad", "pad")),
    ("libcard", ("Card", "bu00", "bu10", "MemCard")),
]


def identify(result: dict, lib_start: int) -> dict[int, tuple[str, str]]:
    """Guess a library per function from behaviour: registers touched, GTE use,
    BIOS calls made, strings printed, then locality (libraries link
    contiguously, so an unknown between two functions of one library inherits
    it). Returns {function: (library, evidence)}. Every label is a hypothesis
    to confirm, exactly like the rest of this tool."""
    functions = result["functions"]
    hardware, gte, bios = result["hardware"], result["gte"], result["bios"]
    labels: dict[int, tuple[str, str]] = {}
    for function in functions:
        if function < lib_start:
            labels[function] = ("game", "below library start")
            continue
        groups = hardware.get(function, {})
        if function in bios:
            stub = bios[function]
            labels[function] = ("bios", f"BIOS stub {BIOS_NAMES.get(stub, stub)}")
        elif groups.get("cdrom"):
            labels[function] = ("libcd", "touches CD registers")
        elif groups.get("spu"):
            labels[function] = ("libspu", "touches SPU registers")
        elif groups.get("gpu"):
            labels[function] = ("libgpu", "touches GPU registers")
        elif groups.get("sio0-pad-card"):
            labels[function] = ("libpad", "touches SIO0 (pad/card) registers")
        elif gte.get(function, 0):
            labels[function] = ("libgte", f"{gte[function]} GTE instructions")
        elif groups.get("mdec"):
            labels[function] = ("libpress", "touches MDEC registers")
        else:
            for library, hints in STRING_HINTS:
                hit = next((s for s in result["strings"].get(function, ()) if any(h in s for h in hints)), None)
                if hit is not None:
                    labels[function] = (library, f"prints \"{hit[:40]}\"")
                    break
            else:
                labels[function] = ("unknown", "")
    # Callee propagation, one round from direct labels: a wrapper belongs to
    # the library whose labelled functions it calls. Calling libspu without
    # touching SPU registers is libsnd's shape, so it gets its own label.
    direct = dict(labels)
    for function in functions:
        if direct[function][0] != "unknown":
            continue
        votes = collections.Counter(
            direct[target][0] for target in result["callees"].get(function, ())
            if target in direct and direct[target][0] not in ("unknown", "game", "bios"))
        if votes:
            library, n = votes.most_common(1)[0]
            if library == "libspu":
                labels[function] = ("libsnd", f"calls {n} libspu functions, touches no SPU register")
            else:
                labels[function] = (library, f"calls {n} {library} functions")
            continue
        calls = result["bios_calls"].get(function, {})
        if sum(calls.values()) >= 2:
            top = ", ".join(name for name, _ in calls.most_common(3))
            labels[function] = ("libapi", f"BIOS calls: {top}")
    # Locality: an unknown run between two functions of the same library
    # inherits it. Separate passes so a freshly filled run does not stretch
    # across a different library in the same pass.
    changed = True
    while changed:
        changed = False
        for index, function in enumerate(functions):
            if labels[function][0] != "unknown":
                continue
            left = next((labels[functions[k]][0] for k in range(index - 1, -1, -1)
                         if labels[functions[k]][0] != "unknown"), None)
            right = next((labels[functions[k]][0] for k in range(index + 1, len(functions))
                          if labels[functions[k]][0] != "unknown"), None)
            if left is not None and left == right and left not in ("game", "bios"):
                labels[function] = (left, f"between {left} functions")
                changed = True
    return labels


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("binary", help="a PS-X EXE, raw overlay with --base or System 12 program ROM")
    system12.add_arguments(parser)
    parser.add_argument("--config", help="recompiler JSON with system12 layout and/or extra roots")
    parser.add_argument("--base", type=lambda s: int(s, 0), help="load address of a raw overlay")
    parser.add_argument("--tsv", help="write one row per function to this file")
    parser.add_argument("--sites", help="write one row per hardware access to this file")
    parser.add_argument("--roots", help="extra function starts: comma-separated addresses, e.g. the "
                                        "addresses the main program calls in an overlay")
    parser.add_argument("--lib-start", type=lambda s: int(s, 0),
                        help="first address of the linked libraries; adds a boundary summary and "
                             "library/called_from_game columns to --tsv")
    parser.add_argument("--identify", action="store_true",
                        help="with --lib-start, guess each function's library by behaviour and add "
                             "library_guess/evidence columns to --tsv")
    parser.add_argument("--boundary", help="with --lib-start, write the library functions game code calls to this TSV")
    parser.add_argument("--libraries", help="with --identify, write the ranges of each library to this TSV: first and "
                                            "last function, how many, and how many by their own registers, GTE use or "
                                            "calls into libspu rather than by their neighbours")
    args = parser.parse_args(argv)
    if args.boundary and args.lib_start is None or args.libraries and not (args.identify and args.lib_start is not None):
        parser.error("--boundary needs --lib-start; --libraries needs --lib-start and --identify")

    try:
        config = system12.read_config(args)
        if args.target == "system12":
            system12.protect_inputs(args, [Path(p) for p in (args.tsv, args.sites, args.boundary, args.libraries) if p])
            binary, _, _ = system12.read_program(args, config)
        else:
            binary = Binary(args.binary, args.base)
        roots = {int(x, 0) if isinstance(x, str) else x for x in config.get("roots", [])}
        if args.roots:
            roots.update(int(x, 0) for x in args.roots.split(",") if x.strip())
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    r = scan(binary, roots or None)
    functions, bios, hardware, gte = r["functions"], r["bios"], r["hardware"], r["gte"]

    print(f"{args.binary}: {binary.kind}, {len(binary.code)} bytes at {binary.base:#010x}..{binary.end:#010x}"
          + (f", entry {binary.entry:#010x}" if binary.entry is not None else ""))
    print(f"code                 {4 * len(r['code'])} bytes reached ({100 * 4 * len(r['code']) / len(binary.code):.1f}%)")
    print(f"function starts      {len(functions)} ({len(r['jal'])} called with jal, "
          f"{len(r['pointer_roots'])} found through code pointers in data; nothing here refers to "
          f"{len(r['unreferenced'])})")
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

    labels: dict[int, tuple[str, str]] = {}
    if args.identify and lib_start is not None:
        labels = identify(r, lib_start)
        ranges: list[tuple[str, list[int]]] = []
        for function in functions:
            library = labels[function][0]
            if ranges and ranges[-1][0] == library:
                ranges[-1][1].append(function)
            else:
                ranges.append((library, [function]))
        print("library identification (by behaviour; every label a hypothesis):")
        counts = collections.Counter(labels[f][0] for f in functions)
        print("    " + "  ".join(f"{name}: {n}" for name, n in counts.most_common()))
        ranges = [(library, run) for library, run in ranges if library != "game" and len(run) > 1]
        for library, run in ranges:
            if library != "bios":
                print(f"    {library:<10} {run[0]:#010x}..{run[-1]:#010x}")
        if args.libraries:
            own = re.compile(r"touches |\d+ |calls .* touches no SPU")
            with open(args.libraries, "w", encoding="utf-8", newline="\n") as out:
                out.write("library\tstart\tlast_function\tfunctions\tdirect_evidence\n")
                for library, run in ranges:
                    direct = sum(bool(own.match(labels[f][1])) for f in run)
                    out.write(f"{library}\t{run[0]:#010x}\t{run[-1]:#010x}\t{len(run)}\t{direct}\n")
            print(f"wrote {len(ranges)} library ranges to {args.libraries}")

    def basics(index: int) -> str:
        start = functions[index]
        end = functions[index + 1] if index + 1 < len(functions) else binary.end
        stub_text = ""
        if stub := bios.get(start):
            stub_text = f"{stub[0]}({stub[1]:02X})" + (f" {BIOS_NAMES[stub]}" if stub in BIOS_NAMES else "")
        hw = ",".join(f"{g}:{n}" for g, n in sorted(hardware.get(start, {}).items()))
        return f"{start:#010x}\t{end - start}\t{r['jal'].get(start, 0)}\t{stub_text}\t{hw}\t{gte.get(start, 0)}"

    columns = "address\tbytes\tjal_callers\tbios\thardware\tgte_ops"
    if args.boundary:
        with open(args.boundary, "w", encoding="utf-8", newline="\n") as out:
            out.write(columns + "\n")
            out.writelines(basics(i) + "\n" for i, start in enumerate(functions) if start in boundary)
        print(f"wrote {len(boundary)} library functions called from game code to {args.boundary}")
    if args.tsv:
        with open(args.tsv, "w", encoding="utf-8", newline="\n") as out:
            out.write(columns + ("\tlibrary\tcalled_from_game" if lib_start is not None else "")
                      + ("\tlibrary_guess\tevidence" if labels else "") + "\n")
            for index, start in enumerate(functions):
                row = basics(index)
                if lib_start is not None:
                    row += f"\t{'yes' if start >= lib_start else ''}\t{'yes' if start in boundary else ''}"
                if labels:
                    evidence = labels[start][1].replace("\t", " ").replace("\r", "").replace("\n", "\\n")
                    row += f"\t{labels[start][0]}\t{evidence}"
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
