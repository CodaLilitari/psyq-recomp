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

    def test_bios_stub(self):
        a = Asm(BASE)
        a.label("f"); a.jal("printf"); a.nop(); a.jr(RA); a.nop()
        a.label("printf"); a.addiu(10, ZERO, 0xA0); a.jr(10); a.addiu(9, ZERO, 0x3F)
        program = analysis.analyse(analysis.Image.from_bytes(a.exe("f")))
        self.assertEqual(program.bios_stubs, {a.labels["printf"]: ("A", 0x3F)})
        self.assertEqual(program.functions[a.labels["printf"]].indirect_jumps, [a.labels["printf"] + 4])

    def test_owner(self):
        L = self.L
        self.assertEqual(self.program.owner(L["case1"]), L["switch"])


if __name__ == "__main__":
    unittest.main()
