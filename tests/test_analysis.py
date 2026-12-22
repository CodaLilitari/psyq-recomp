"""Function discovery tests on code assembled here: switches, callbacks, tail calls, load hazards."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from asm import A0, A1, AT, RA, S0, SP, T0, T1, V0, V1, ZERO, Asm  # noqa: E402
from recomp.mips import analysis  # noqa: E402

BASE = 0x80010000


def program():
    a = Asm(BASE)
    a.label("main")
    a.addiu(SP, SP, -24); a.sw(RA, 20, SP)
    a.jal("leaf"); a.nop()
    a.jal("switch"); a.addiu(A0, ZERO, 1)
    a.la(T0, "callbacks"); a.lw(T1, 0, T0); a.nop(); a.jalr(T1); a.nop()
    a.lw(RA, 20, SP); a.nop()
    a.j("tail"); a.addiu(SP, SP, 24)

    a.label("leaf"); a.jr(RA); a.nop()
    a.label("callback"); a.addiu(V0, ZERO, 7); a.jr(RA); a.nop()   # leaf with no frame, only in data

    a.label("switch")
    a.sltiu(V0, A0, 3); a.beq(V0, ZERO, "default"); a.sll(V0, A0, 2)
    a.lui(AT, 0); a.addu(AT, AT, V0); a.word(lambda: 0)            # patched below: lw v0, lo(table)(at)
    lw_index = len(a.items) - 1
    a.nop(); a.jr(V0); a.nop()
    a.label("case0"); a.b("default"); a.addiu(V1, ZERO, 10)
    a.label("case1"); a.b("default"); a.addiu(V1, ZERO, 11)
    a.label("case2"); a.addiu(V1, ZERO, 12)
    a.label("default"); a.jr(RA); a.move(V0, V1)

    a.label("tail"); a.addiu(SP, SP, -8)                               # reached by `j` only
    a.lw(T0, 0, A0); a.addu(V0, T0, A1)                                # load-delay hazard
    a.lwr(T1, 0, A0); a.lwl(T1, 3, A0)                                 # merge pair: not a hazard
    a.jr(RA); a.addiu(SP, SP, 8)

    a.label("table"); a.data("case0", "case1", "case2")
    a.label("callbacks"); a.data("callback")
    a.label("end")
    # Fix the table loads now that the labels exist.
    table = a.labels["table"]
    a.items[lw_index - 2] = (0x0F << 26) | (AT << 16) | (((table + 0x8000) >> 16) & 0xFFFF)
    a.items[lw_index] = (0x23 << 26) | (AT << 21) | (V0 << 16) | (table & 0xFFFF)
    return a


class Discovery(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.asm = program()
        cls.image = analysis.Image.from_bytes(cls.asm.exe("main"))
        cls.program = analysis.analyse(cls.image)
        cls.L = cls.asm.labels

    def test_entries(self):
        L, entries = self.L, set(self.program.entries)
        for name in ("main", "leaf", "switch", "callback"):
            self.assertIn(L[name], entries, name)
        self.assertNotIn(L["case1"], entries)
        self.assertEqual(self.program.roots_from_pointers, {L["callback"]})

    def test_switch_table(self):
        L = self.L
        func = self.program.functions[L["switch"]]
        (table,) = func.jump_tables.values()
        self.assertTrue(table.bounded)
        self.assertEqual(table.targets, [L["case0"], L["case1"], L["case2"]])
        self.assertTrue({L["case0"], L["case1"], L["case2"], L["default"]} <= func.labels)
        self.assertNotIn(L["table"], set(func.body))

    def test_calls_and_tail_calls(self):
        L = self.L
        main = self.program.functions[L["main"]]
        self.assertEqual(main.calls, {L["leaf"], L["switch"]})
        # `tail` starts with a frame right after a `jr ra`, so it is a function and `j tail` a tail call.
        self.assertIn(L["tail"], self.program.entries)
        self.assertEqual(main.tail_calls, {L["tail"]})
        self.assertNotIn(L["tail"], main.body)

    def test_load_hazards(self):
        L = self.L
        tail = self.program.functions[L["tail"]]
        self.assertEqual(set(tail.load_hazards), {L["tail"] + 4})
        self.assertEqual(self.program.functions[L["main"]].load_hazards, {})

    def test_jump_inside_function(self):
        a = Asm(BASE)
        a.label("f"); a.beq(A0, ZERO, "skip"); a.nop()
        a.j("inside"); a.nop()
        a.label("skip"); a.addiu(V0, ZERO, 1)
        a.label("inside"); a.jr(RA); a.nop()
        program = analysis.analyse(analysis.Image.from_bytes(a.exe("f")))
        f = program.functions[a.labels["f"]]
        self.assertEqual(f.tail_calls, set())
        self.assertEqual(f.labels, {a.labels["skip"], a.labels["inside"]})

    def test_tail_call_to_entry(self):
        a = Asm(BASE)
        a.label("f"); a.jal("g"); a.nop(); a.j("g"); a.nop()
        a.label("g"); a.jr(RA); a.nop()
        program = analysis.analyse(analysis.Image.from_bytes(a.exe("f")))
        f = program.functions[a.labels["f"]]
        self.assertEqual(f.tail_calls, {a.labels["g"]})
        self.assertNotIn(a.labels["g"], f.body)

    def test_falls_into_next_function(self):
        a = Asm(BASE)
        a.label("f"); a.addiu(SP, SP, -8); a.jal("g"); a.nop()      # ends without returning
        a.label("g"); a.jr(RA); a.nop()
        program = analysis.analyse(analysis.Image.from_bytes(a.exe("f")))
        f = program.functions[a.labels["f"]]
        self.assertEqual(f.falls_into, {a.labels["g"] - 4: a.labels["g"]})

    def test_saved_register_table_base(self):
        a = Asm(BASE)
        a.label("f")
        a.lui(V0, 0); a.word(0)                                        # lui v0, hi ; addiu s0, v0, lo
        patch = len(a.items) - 2
        a.label("loop")
        a.sltiu(V0, A0, 2); a.beq(V0, ZERO, "out"); a.sll(V0, A0, 2)
        a.addu(V0, V0, S0); a.lw(V0, 0, V0); a.nop(); a.jr(V0); a.nop()
        a.label("c0"); a.b("loop"); a.addiu(A0, A0, 1)
        a.label("c1"); a.b("loop"); a.addiu(A0, A0, 1)
        a.label("out"); a.jr(RA); a.nop()
        a.label("table"); a.data("c0", "c1")
        table = a.labels["table"]
        a.items[patch] = (0x0F << 26) | (V0 << 16) | (((table + 0x8000) >> 16) & 0xFFFF)
        a.items[patch + 1] = (0x09 << 26) | (V0 << 21) | (S0 << 16) | (table & 0xFFFF)
        program = analysis.analyse(analysis.Image.from_bytes(a.exe("f")))
        (table_found,) = program.functions[a.labels["f"]].jump_tables.values()
        self.assertEqual(table_found.targets, [a.labels["c0"], a.labels["c1"]])

    def test_overlay_switch_table_in_the_main_program(self):
        """A linker can keep an overlay's read-only data in the main program: its switch tables are read there."""
        ov = Asm(0x80180000)
        ov.label("f")
        ov.sltiu(V0, A0, 2); ov.beq(V0, ZERO, "out"); ov.sll(V0, A0, 2)
        ov.lui(AT, BASE >> 16); ov.addu(AT, AT, V0); ov.lw(V0, (BASE & 0xFFFF) + 8, AT); ov.nop(); ov.jr(V0); ov.nop()
        ov.label("c0"); ov.b("out"); ov.addiu(V1, ZERO, 1)
        ov.label("c1"); ov.addiu(V1, ZERO, 2)
        ov.label("out"); ov.jr(RA); ov.nop()
        code, targets = ov.assemble(), [ov.labels["c0"], ov.labels["c1"]]
        def tables(words):
            a = Asm(BASE)
            a.label("main"); a.jr(RA); a.nop()
            for word in words:
                a.word(word)
            image = analysis.Image(0x80180000, code, tables=analysis.Image(BASE, a.assemble()))
            return [t.targets for t in analysis.analyse(image, {ov.labels["f"]}).functions[ov.labels["f"]].jump_tables.values()]
        self.assertEqual(tables(targets), [targets])
        self.assertEqual(tables([targets[0], BASE]), [])               # an entry outside the overlay: not its table
        alone = analysis.analyse(analysis.Image(0x80180000, code), {ov.labels["f"]})
        self.assertEqual(alone.functions[ov.labels["f"]].jump_tables, {})

    def test_bios_stub(self):
        a = Asm(BASE)
        a.label("f"); a.jal("printf"); a.nop(); a.jr(RA); a.nop()
        a.label("printf"); a.addiu(10, ZERO, 0xA0); a.jr(10); a.addiu(9, ZERO, 0x3F)
        program = analysis.analyse(analysis.Image.from_bytes(a.exe("f")))
        self.assertEqual(program.bios_stubs, {a.labels["printf"]: ("A", 0x3F)})
        self.assertEqual(program.functions[a.labels["printf"]].indirect_jumps, [a.labels["printf"] + 4])

    def test_empty_function_first(self):
        """Four of the first game's level overlays begin with data and then a function that only returns. A word
        of the level's data names it, and no code comes before it."""
        a = Asm(BASE)
        a.word(0x54495845); a.word(0x56454C20); a.word(0x00004C45)               # "EXIT LEVEL"
        a.label("nothing"); a.jr(RA); a.nop()
        a.label("next"); a.addiu(SP, SP, -24); a.la(A0, "set_by_code"); a.jr(RA); a.addiu(SP, SP, 24)
        a.word(0x0000002A)
        a.label("set_by_code"); a.jr(RA); a.nop()
        a.label("hooks"); a.data("nothing", "next")
        found = analysis.analyse(analysis.Image(BASE, a.assemble()))
        self.assertEqual(set(found.entries), {a.labels[name] for name in ("nothing", "next", "set_by_code")})

    def test_address_split_by_a_jump(self):
        """`la v0, handler` with the low half in the delay slot of the jump to the common store: how the first
        game picks a fighter's hit handler. The handler has no prologue to give it away."""
        a = Asm(BASE)
        a.label("pick"); a.beq(A0, ZERO, "second"); a.nop()
        a.lui(V0, 0x8001); a.j("store"); handler = len(a.items); a.word(0)
        a.label("second"); a.addu(V0, ZERO, ZERO)
        a.label("store"); a.jr(RA); a.sw(V0, 0, A1)
        a.word(0x0000002A)                                                       # keeps the sweep from starting here
        a.label("before"); a.jr(RA); a.nop()
        a.label("handler"); a.lw(V0, 0, A0); a.jr(RA); a.nop()
        a.items[handler] = (0x09 << 26) | (V0 << 21) | (V0 << 16) | (a.labels["handler"] & 0xFFFF)
        found = analysis.analyse(analysis.Image(BASE, a.assemble()), {BASE})
        self.assertEqual(found.roots_from_pointers, {a.labels["handler"]})

    def test_functions_nothing_refers_to(self):
        """What lies between the known functions is recompiled too if it holds together: the reference may be in
        an overlay or a data file. Data, stamps and the unreachable parts of a function are left alone."""
        a = Asm(BASE)
        a.label("main"); a.addiu(SP, SP, -24); a.sw(RA, 20, SP); a.jal("known"); a.nop()
        a.label("forever"); a.jal("known"); a.nop(); a.j("forever"); a.nop()
        a.label("after_loop"); a.lw(V0, 0, A0); a.nop(); a.jr(RA); a.addiu(V0, V0, 1)
        a.nop(); a.nop()                                                         # padding
        a.label("calls_hidden"); a.addiu(SP, SP, -24); a.jal("hidden"); a.sw(RA, 20, SP)
        a.lw(RA, 20, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 24)
        a.label("hidden"); a.jr(RA); a.addiu(V0, ZERO, 3)
        a.label("stamp"); a.addiu(T1, T0, 0x7350); a.word(0x0043001B)            # "Ps" and a version: falls into known
        a.label("known"); a.beq(A0, ZERO, "last"); a.nop(); a.j("last"); a.nop()
        a.label("piece"); a.addiu(V1, V1, 4); a.b("last"); a.nop()               # nothing jumps here
        a.label("last"); a.jr(RA); a.nop()
        a.label("numbers"); a.word(0x00000010); a.word(0x00000008); a.word(0)    # small numbers decode as code
        a.label("pointers"); a.data("numbers", "last"); a.word(0x03E00008); a.word(0)
        a.label("tail"); a.lw(A0, 4, A0); a.j("known"); a.nop()
        a.label("more_data"); a.word(0xFFFFFFFF); a.word(0x00000001)
        found = analysis.analyse(analysis.Image.from_bytes(a.exe("main")))
        self.assertEqual(found.unreferenced, {a.labels[n] for n in ("after_loop", "calls_hidden", "tail")})
        self.assertEqual(set(found.entries), found.unreferenced | {a.labels[n] for n in ("main", "known", "hidden")})

    def test_start_missed_by_its_own_switch(self):
        """A case that follows an early return looks like a function when only the switch table names it. The
        real start before it is still found, and reads its table."""
        a = Asm(BASE)
        a.label("main"); a.jr(RA); a.nop()
        a.label("handler")
        a.sltiu(V0, A0, 3); a.beq(V0, ZERO, "done"); a.sll(V0, A0, 2)
        a.la(AT, "table"); a.addu(AT, AT, V0); a.lw(V0, 0, AT); a.nop(); a.jr(V0); a.nop()
        a.label("case0"); a.jr(RA); a.addiu(V0, ZERO, 1)
        a.label("case1"); a.addiu(V1, ZERO, 2)
        a.label("case2"); a.addiu(V1, V1, 5)
        a.label("done"); a.jr(RA); a.move(V0, V1)
        a.label("table"); a.data("case0", "case1", "case2")
        found = analysis.analyse(analysis.Image.from_bytes(a.exe("main")))
        self.assertIn(a.labels["handler"], found.unreferenced)
        self.assertEqual([t.targets for t in found.functions[a.labels["handler"]].jump_tables.values()],
                         [[a.labels[n] for n in ("case0", "case1", "case2")]])
        self.assertIn(a.labels["done"], found.functions[a.labels["handler"]].body)

    def test_start_after_a_call_that_never_returns(self):
        """A function whose last call never returns runs into the next one. The caller of that next one is a
        function all the same, and the next one is a function of its own."""
        a = Asm(BASE)
        a.label("main"); a.addiu(SP, SP, -24); a.jal("fatal"); a.sw(RA, 20, SP)
        a.label("forever"); a.j("forever"); a.nop()
        a.label("hidden"); a.lw(V0, 0, A0); a.addiu(SP, SP, -24); a.jal("after"); a.sw(RA, 20, SP)
        a.lw(RA, 20, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 24)
        a.label("fatal"); a.addiu(SP, SP, -24); a.jal("halt"); a.sw(RA, 20, SP)
        a.label("after"); a.addiu(SP, SP, -8); a.jr(RA); a.addiu(SP, SP, 8)
        a.label("halt"); a.b("halt"); a.nop()
        found = analysis.analyse(analysis.Image.from_bytes(a.exe("main")))
        self.assertEqual(set(found.entries), {a.labels[n] for n in ("main", "hidden", "fatal", "after", "halt")})
        self.assertEqual(set(found.functions[a.labels["fatal"]].falls_into.values()), {a.labels["after"]})

    def test_owner(self):
        L = self.L
        self.assertEqual(self.program.owner(L["case1"]), L["switch"])


if __name__ == "__main__":
    unittest.main()
