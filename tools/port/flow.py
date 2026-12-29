"""What a function is given and what is read of what it returns, worked out from the whole program.

The compiler passes the first four arguments in a0 to a3, the others on the stack from sp+10h on, and returns a value in
v0 (a second word in v1). A function that returns nothing still leaves something there, so what counts as a result is what
some caller reads. The same goes for the GTE's registers: a function may leave a point there for whoever called it.

SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
"""
from __future__ import annotations

import functools

from recomp.mips import isa

from .program import (BIOS, CTRL, DATA, GP, KEPT, LOST, RA, SP, STACK, V0, V1, Program, signed, uses_and_sets)

RESULTS = frozenset([V0, V1]) | frozenset(range(DATA, CTRL + 31))
NEVER_GIVEN = KEPT | {RA, 0}


class Flow:
    def __init__(self, program: Program):
        self.program = program
        self._asking: set[int] = set()
        self.read, self.by_pointer = program.keep("flow", ("flow.py",), self._solve)

    @functools.lru_cache(None)
    def _saves(self, key: int) -> frozenset:
        """The addresses of the instructions that only put a register away at the start, or take it back at the end: of all
        stores to a place on the stack, each has to put the same register there, which has not been changed on any way to it."""
        p, changed, slots = self.program, self._changed(key), {}
        known = p.constants(key)
        for start, (insns, _, _) in p.blocks(key).items():
            regs = dict(known.get(start, {}))
            for insn in insns:
                if insn.kind in (isa.STORE, isa.LOAD, isa.GTE_MEM) and insn.rs == SP and isinstance(regs.get(SP), int):
                    writes = insn.kind == isa.STORE or insn.op == "swc2"
                    saves = insn.op == "sw" and insn.rt in KEPT | {RA} and insn.rt not in changed[insn.address]
                    slots.setdefault(regs[SP] + (insn.imm & ~3), []).append((writes, saves, insn))
                if insn.links:
                    p.after_call(regs, p.call_names(key)[insn.address])
                else:
                    p.step(insn, regs)
        found = set()
        for at, uses in slots.items():
            stores = [(saves, insn) for writes, saves, insn in uses if writes]
            if at < STACK and stores and all(saves for saves, _ in stores) and len({insn.rt for _, insn in stores}) == 1:
                found |= {insn.address for writes, _, insn in uses if writes or insn.op == "lw" and insn.rt == stores[0][1].rt}
        return frozenset(found)

    def _changed(self, key: int) -> dict[int, frozenset]:
        """{address of an instruction: the registers that a function has to leave as they were, and that something on the way
        there may have changed}"""
        blocks, entry, every = self.program.blocks(key), self.program.functions[key].entry, KEPT | {RA}
        before, todo, found = {entry: frozenset()}, [entry], {}
        while todo:
            at = todo.pop()
            now = before[at]
            for insn in blocks[at][0]:
                found[insn.address] = now
                now |= {RA} if insn.links else frozenset(uses_and_sets(insn)[1]) & every
            for n in blocks[at][2]:
                if not isinstance(n, tuple) and (n not in before or not now <= before[n]):
                    before[n] = before.get(n, frozenset()) | now
                    todo.append(n)
        return {insn.address: found.get(insn.address, every) for insns, _, _ in blocks.values() for insn in insns}

    @functools.lru_cache(None)
    def _items(self, key: int):
        """{block: ([(registers read, written) or ("call", key or None)], blocks after it, is the function left there)}"""
        p = self.program
        saves, known, out = self._saves(key), p.constants(key), {}
        for start, (insns, end, nexts) in p.blocks(key).items():
            regs, items = dict(known.get(start, {})), []
            for insn in insns:
                if insn.links:
                    to = p.target(key, insn, regs)
                    if insn.target is None:
                        items.append((frozenset([insn.rs]), frozenset()))
                    items.append(("call", to))
                    p.after_call(regs, p.call_names(key)[insn.address])
                    continue
                uses, sets = uses_and_sets(insn)
                if insn.address in saves:
                    uses = () if insn.op == "sw" else (SP,)
                if insn.op in ("subu", "xor", "sltu", "slt") and insn.rs == insn.rt:
                    uses = ()
                items.append((frozenset(uses), frozenset(sets)))
                p.step(insn, regs)
            inside = [n for n in nexts if not isinstance(n, tuple)]
            leaves = end is None and not nexts or (end is not None and end[0] in ("return", "call"))
            if end and end[0] in ("if", "table"):               # it looks at its registers before the delay slot runs
                slot = bool(insns) and insns[-1].address == end[1].address + 4
                items.insert(len(items) - slot, (frozenset(end[1].reads), frozenset()))
            if end and end[0] == "call":
                items.append(("call", p.find(key >> 32, end[1]) if end[1] is not None else
                              p.target(key, end[2], regs) if end[2] else None))
            for n in nexts:
                if isinstance(n, tuple):
                    items.append(("maybe", p.find(key >> 32, n[1])))
                    leaves = True
            out[start] = items, inside, leaves
        return out

    @functools.lru_cache(None)
    def given(self, key: int | None) -> frozenset:
        """the registers a function reads before it writes them, without the ones it only puts away"""
        if key is None or key not in self.program.functions or key in self._asking:
            return frozenset()
        stub = self.program.bios(key)
        if stub:
            known = BIOS[stub[0]].get(stub[1], 0)
            return frozenset(range(4, 4 + (known if isinstance(known, int) else known[0])))
        self._asking.add(key)
        try:
            return self.wanted(key, frozenset())[0][self.program.functions[key].entry] - NEVER_GIVEN
        finally:
            self._asking.discard(key)

    @functools.lru_cache(None)
    def given_on_stack(self, key: int) -> tuple:
        """the arguments after the fourth: how far behind the stack pointer at the start each lies"""
        p, found = self.program, set()
        for start, (insns, end, _) in p.blocks(key).items():
            regs = dict(p.constants(key).get(start, {}))
            for insn in insns:
                if insn.op[0] == "l" and insn.op != "lui" and isinstance(regs.get(insn.rs), int):
                    at = regs[insn.rs] + insn.imm - STACK
                    if 0x10 <= at < 0x60:
                        found.add(at & ~3)
                if insn.links:
                    p.after_call(regs, p.call_names(key)[insn.address])
                else:
                    p.step(insn, regs)
        return tuple(sorted(found))

    @functools.lru_cache(None)
    def forgotten(self, key: int) -> tuple:
        """the words of its own part of the stack that it may read before it has written anything there: how far each lies below
        the stack pointer at the start. What a function that it calls may have put there is not known, so those count as well."""
        p, blocks, entry, found = self.program, self.program.blocks(key), self.program.functions[key].entry, set()
        saves, known = self._saves(key), p.constants(key)
        before, todo = {entry: frozenset()}, [entry]
        while todo:
            start = todo.pop()
            regs, written = dict(known.get(start, {})), set(before[start])
            for insn in blocks[start][0]:
                if insn.kind in (isa.STORE, isa.LOAD, isa.GTE_MEM) and isinstance(regs.get(insn.rs), int):
                    below = STACK - regs[insn.rs] - insn.imm
                    size = {"b": 1, "h": 2}.get(insn.op.rstrip("u")[-1], 4)
                    if 0 < below < 0x8000:
                        mine = range(below, below - size, -1)
                        if insn.kind == isa.STORE or insn.op == "swc2":
                            written.update(mine)
                        elif insn.address not in saves and not written.issuperset(mine):
                            found.add(below + 3 & ~3)
                if insn.links:
                    p.after_call(regs, p.call_names(key)[insn.address])
                else:
                    p.step(insn, regs)
            for n in blocks[start][2]:
                if not isinstance(n, tuple) and (n not in before or not before[n] <= written):
                    before[n] = frozenset(written) & before.get(n, frozenset(written))
                    todo.append(n)
        return tuple(sorted(found))

    def wanted(self, key: int, at_the_end: frozenset, by_pointers: frozenset = frozenset()):
        """({block: what is read from its start on before it is written}, [(where a call goes, what is read of what it
        leaves)]), if the caller reads the registers at_the_end afterwards, and those who are called through a pointer take
        by_pointers"""
        blocks = self._items(key)
        need, again = {b: frozenset() for b in blocks}, True

        def through(start, calls=None):
            items, after, leaves = blocks[start]
            live = frozenset(at_the_end if leaves else ()).union(*(need[b] for b in after if b in need))
            for first, second in reversed(items):
                if first == "call":
                    if calls is not None:
                        calls.append((second, live & RESULTS))
                    live = live - LOST | (by_pointers if second is None else self.given(second))
                elif first == "maybe":                          # a branch that leaves for another function
                    if calls is not None:
                        calls.append((second, at_the_end & RESULTS))
                    live = live | self.given(second)
                else:
                    live = live - second | first
            return live

        while again:
            again = False
            for b in sorted(blocks, reverse=True):
                now = through(b)
                if now != need[b]:
                    need[b], again = now, True
        calls: list = []
        for b in blocks:
            through(b, calls)
        return need, calls

    def _solve(self):
        """({function: which of its results something reads}, what is read after calls through a pointer)"""
        program = self.program
        read, by_pointer, todo = {k: frozenset() for k in program.entries}, frozenset(), set(program.entries)
        while todo:
            changed = set()
            for k in sorted(todo):
                for to, what in self.wanted(k, read[k])[1]:
                    if to is None:
                        by_pointer |= what & {V0, V1}
                    elif not what <= read[to]:
                        read[to] |= what
                        changed.add(to)
            todo = changed
        return read, by_pointer

    @functools.cached_property
    def _written(self) -> dict[int, frozenset]:
        """{function: which of the GTE's registers it or what it calls may change}"""
        return self.program.keep("written", ("flow.py",), self._write)

    def _write(self) -> dict[int, frozenset]:
        p, found = self.program, {}
        gte = frozenset(range(DATA, CTRL + 32))
        for key in p.entries:
            found[key] = frozenset(r for insns, _, _ in p.blocks(key).values() for insn in insns
                                   for r in uses_and_sets(insn)[1]) & gte
        again = True
        while again:
            again = False
            for key in p.entries:
                now = found[key].union(*(found[to] for to in p.calls(key) if to is not None))
                if now != found[key]:
                    found[key], again = now, True
        return found

    # ---- which values are addresses ------------------------------------------------------------------------

    @functools.cached_property
    def addresses(self):
        return self.program.keep("addresses", ("flow.py",), self._addresses)

    def _addresses(self):
        """({functions whose result is used as an address}, {function: a bit for each argument it uses as one},
        {(module, address) of the loads whose value is used as one}). Something is an address if memory is read or written
        there, or if it goes to a function that does that."""
        p, results, arguments, loads = self.program, set(), {k: 0 for k in self.program.entries}, set()
        todo, callers = set(p.entries), p.callers
        while todo:
            again = set()
            for key in sorted(todo):
                marked = self._used_as_address(key, arguments, key in results)
                mask = sum(1 << i for i in range(12) if ("argument", i) in marked)
                if mask & ~arguments[key]:
                    arguments[key] |= mask
                    again |= set(callers.get(key, ()))
                for kind, what in marked:
                    if kind == "load":
                        loads.add((key >> 32, what))
                    elif kind == "result" and what not in results:
                        results.add(what)
                        again.add(what)
            todo = again
        return results, arguments, loads

    def _used_as_address(self, key, arguments, gives_address):
        """where the values come from that a function uses as addresses: ("load", pc), ("argument", i), ("result", function)"""
        p, marked, none = self.program, set(), frozenset()
        blocks, entry, constants = p.blocks(key), p.functions[key].entry, p.constants(key)
        start_state = {4 + i: frozenset([("argument", i)]) for i in range(4)}
        states, todo = {entry: start_state}, [entry]

        def join(to, state):
            old = states.get(to)
            new = dict(state) if old is None else {r: old.get(r, none) | state.get(r, none) for r in old.keys() | state.keys()}
            if new != old:
                states[to] = new
                todo.append(to)
        while todo:
            at = todo.pop()
            state, known = dict(states[at]), dict(constants.get(at, {}))
            insns, end, nexts = blocks[at]

            def call(to):
                if to is not None:
                    mask = arguments[to]
                    for i in range(12):
                        if mask >> i & 1:
                            where = 4 + i if i < 4 else ("s", known.get(SP, 0) + 4 * i)
                            marked.update(state.get(where, none))
                for r in [r for r in state if not isinstance(r, tuple) and r in LOST]:
                    del state[r]
                if to is not None:
                    state[V0] = frozenset([("result", to)])
            for insn in insns:
                if insn.links:
                    call(p.target(key, insn, known))
                    p.after_call(known, p.call_names(key)[insn.address])
                    continue
                op, value = insn.op, none
                stack = known.get(SP) if insn.rs == SP else None
                if op[0] in "ls" and op not in ("lui", "sll", "srl", "sra", "slt", "slti", "sltu", "sltiu", "sub", "subu", "sllv",
                                                "srlv", "srav", "syscall"):
                    if insn.rs != SP:
                        marked.update(state.get(insn.rs, none))
                    elif isinstance(stack, int) and op == "sw":
                        state["s", stack + insn.imm] = state.get(insn.rt, none)
                    if op == "lw":
                        offset = stack + insn.imm - STACK if isinstance(stack, int) else None
                        value = state.get(("s", stack + insn.imm), none) if isinstance(stack, int) else \
                            frozenset([("load", insn.address)])
                        if offset is not None and 0x10 <= offset < 0x30:
                            value |= frozenset([("argument", offset // 4)])
                elif op == "addiu" or op == "ori":
                    value = state.get(insn.rs, none)
                elif op in ("addu", "or", "add"):
                    value = state.get(insn.rs, none) | state.get(insn.rt, none)
                elif op in ("subu", "sub"):
                    value = state.get(insn.rs, none)
                p.step(insn, known)
                for r in uses_and_sets(insn)[1]:
                    state.pop(r, None)
                    if value and r < 32:
                        state[r] = value
            if end and end[0] == "return" and gives_address:
                marked.update(state.get(V0, none))
            if end and end[0] == "call":
                to = p.find(key >> 32, end[1]) if end[1] is not None else p.target(key, end[2], known) if end[2] else None
                call(to)
                if gives_address:
                    marked.update(state.get(V0, none))
            for to in nexts:
                if not isinstance(to, tuple):
                    join(to, state)
        return marked

    def results(self, key: int) -> frozenset:
        """What counts as a function's result. A second word in v1 is one only of a library's function: where the game's own
        code seems to read one, that is what some call before it has left there."""
        found = self.by_pointer if self.only_pointed_at(key) else self.read.get(key, frozenset())
        return found & (self._written[key] | ({V0} if key in self._own else {V0, V1}))

    @functools.cached_property
    def readers(self) -> dict[int, list[int]]:
        """{function: those who call it and go on with what it leaves in v0}"""
        def work_out():
            found: dict[int, list[int]] = {}
            for k in self.program.entries:
                for to, what in self.wanted(k, self.read[k])[1]:
                    if to is not None and V0 in what and k not in found.setdefault(to, []):
                        found[to].append(k)
            return found
        return self.program.keep("readers", ("flow.py",), work_out)

    def only_pointed_at(self, key: int) -> bool:
        return key in self.program.pointed_at and not self.program.callers.get(key)

    def passed_on(self, key: int) -> frozenset:
        """the registers from a0 to a3 that a function may only hand on to somebody it calls through a pointer"""
        entry = self.program.functions[key].entry
        return self.wanted(key, frozenset(), frozenset(range(4, 8)))[0][entry] & frozenset(range(4, 8)) - self.given(key)

    @functools.cached_property
    def _own(self) -> frozenset:
        return frozenset(self.program.own)


__all__ = ["Flow", "GP", "signed"]
