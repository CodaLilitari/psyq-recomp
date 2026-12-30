"""The tools for a port (tools/port, docs/port.md) on a small game made up here: its functions as pseudo-code, calls of them
captured while it plays, C compared with the original on those, and whole runs side by side."""
import contextlib
import dataclasses
import hashlib
import io
import json
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT), str(ROOT / "tools"), str(Path(__file__).resolve().parent)]

import port  # noqa: E402
from asm import A0, A1, A2, A3, GP, RA, S0, S1, SP, T0, T1, T2, V0, V1, ZERO, Asm  # noqa: E402
from cc import CC  # noqa: E402

BASE = 0x80010000
RUNTIME = ["cpu.c", "memory.c", "bios.c", "gte.c", "time.c", "irq.c", "timers.c", "gpu.c", "dma.c", "cdrom.c", "spu.c",
           "audio_pack.c", "sio0.c", "mdec.c", "fiber.c", "card.c", "net.c", "libetc.c", "libapi.c", "libcd_direct.c",
           "libgpu_direct.c", "libpad.c", "libmcrd.c", "libpress.c", "libspu.c", "psyq_api.c", "psyq_gpu.c", "psyq_gte.c",
           "psyq_press.c", "psyq_spu.c", "port.c", "headless.c"]


def program() -> Asm:
    a = Asm(BASE)
    a.label("main")
    a.addiu(SP, SP, -40)
    a.li(S0, 0)
    a.label("frame")
    a.la(A0, "items"); a.jal("items_total"); a.nop()
    a.move(A0, V0); a.li(A1, 5); a.jal("clamp"); a.li(A2, 90)
    a.la(T0, "count"); a.sw(V0, 4, T0)
    a.la(A0, "name"); a.la(A1, "copy"); a.jal("name_copy"); a.addiu(A0, A0, 1)
    a.la(A0, "place"); a.jal("place_note"); a.move(A1, S0)
    a.la(A0, "items"); a.jal("item_grows"); a.nop()
    a.li(T0, 7); a.sw(T0, 16, SP)
    a.move(A0, S0); a.li(A1, 2); a.li(A2, 3); a.jal("mix"); a.li(A3, 4)
    a.la(T0, "count"); a.sw(V0, 8, T0)
    a.jal("frame_wait"); a.move(A0, S0)
    a.b("frame"); a.addiu(S0, S0, 1)

    # int clamp(int value, int low, int high)
    a.label("clamp")
    a.slt(V0, A0, A1); a.beq(V0, ZERO, "not low"); a.move(V0, A1); a.jr(RA); a.nop()
    a.label("not low")
    a.slt(V0, A2, A0); a.beq(V0, ZERO, "not high"); a.move(V0, A0); a.jr(RA); a.move(V0, A2)
    a.label("not high"); a.jr(RA); a.nop()

    # int items_total(const struct item *first): how much they are all together; counts how often it was asked
    a.label("items_total")
    a.la(T1, "count"); a.lw(T2, 0, T1); a.nop(); a.addiu(T2, T2, 1); a.sw(T2, 0, T1)
    a.beq(A0, ZERO, "no more"); a.move(V0, ZERO)
    a.label("another")
    a.lh(V1, 4, A0); a.lw(A0, 0, A0); a.nop(); a.bne(A0, ZERO, "another"); a.addu(V0, V0, V1)
    a.label("no more"); a.jr(RA); a.nop()

    # void name_copy(const char *from, char to[8]): eight bytes from anywhere
    a.label("name_copy")
    a.lwl(T0, 3, A0); a.lwr(T0, 0, A0); a.lwl(T1, 7, A0); a.lwr(T1, 4, A0); a.nop()
    a.sw(T0, 0, A1); a.jr(RA); a.sw(T1, 4, A1)

    # void place_note(struct place *to, int x): the fourth word is whatever lay on the stack
    a.label("place_note")
    a.addiu(SP, SP, -16)
    a.sw(A1, 0, SP); a.sll(T0, A1, 1); a.sw(T0, 4, SP); a.addu(T0, T0, A1); a.sw(T0, 8, SP)
    for at in range(0, 16, 4):
        a.lw(T1, at, SP); a.nop(); a.sw(T1, at, A0)
    a.jr(RA); a.addiu(SP, SP, 16)

    # void item_grows(struct item *item): asks the function that the item has
    a.label("item_grows")
    a.addiu(SP, SP, -32); a.sw(S0, 24, SP); a.sw(RA, 28, SP); a.move(S0, A0)
    a.lh(T0, 4, A0); a.nop(); a.sw(T0, 16, SP)
    a.lw(V0, 8, A0); a.nop(); a.jalr(V0); a.addiu(A1, SP, 16)
    a.lw(T0, 16, SP); a.nop(); a.sh(T0, 4, S0)
    a.lw(S0, 24, SP); a.lw(RA, 28, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 32)

    # void item_by_two(struct item *item, int *amount)
    a.label("item_by_two")
    a.lw(T0, 0, A1); a.nop(); a.addiu(T0, T0, 2); a.andi(T0, T0, 63); a.jr(RA); a.sw(T0, 0, A1)

    # int mix(int a, int b, int c, int d, int e): keeps a sum on the stack in a register that has to be saved
    a.label("mix")
    a.addiu(SP, SP, -32); a.sw(S0, 20, SP); a.sw(S1, 24, SP)
    a.addu(S0, A0, A1); a.sw(S0, 16, SP)
    a.lw(S1, 48, SP); a.addu(V0, A2, A3); a.mult(V0, S1); a.lw(T0, 16, SP); a.mflo(V0); a.nop(); a.addu(V0, V0, T0)
    a.lw(S0, 20, SP); a.lw(S1, 24, SP); a.jr(RA); a.addiu(SP, SP, 32)

    # void nobody(int x): nothing calls it
    a.label("nobody")
    a.la(T0, "count"); a.jr(RA); a.sw(A0, 12, T0)

    # int beyond(void): what count[3] leads to. Nothing calls it, and in the runs that is no address.
    a.label("beyond")
    a.la(T0, "count"); a.lw(T1, 12, T0); a.nop(); a.lw(V0, 0, T1); a.jr(RA); a.nop()

    # void the_end(int frame): in the game it would not come back from frame_wait, and what it does then makes no sense
    a.label("the_end")
    a.addiu(SP, SP, -24); a.sw(RA, 16, SP); a.jal("frame_wait"); a.nop()
    a.li(T1, 99); a.la(T0, "count"); a.sw(T1, 8, T0); a.lw(RA, 16, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 24)

    # void last_words(int frame)
    a.label("last_words")
    a.addiu(SP, SP, -24); a.sw(RA, 16, SP); a.la(T0, "count"); a.sw(A0, 12, T0); a.jal("the_end"); a.nop()
    a.lw(RA, 16, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 24)

    # void asks_first(int frame): gives up if nobody is awake; else it waits, and notes something behind that. Nothing calls it,
    # and in the memory of the runs nobody is awake.
    a.label("asks_first")
    a.addiu(SP, SP, -24); a.sw(RA, 16, SP); a.sw(S0, 20, SP); a.move(S0, A0)
    a.la(T0, "awake"); a.lw(T1, 0, T0); a.nop(); a.bne(T1, ZERO, "is awake"); a.nop(); a.jal("reboot"); a.nop()
    a.label("is awake")
    a.jal("frame_wait"); a.move(A0, S0); a.la(T0, "count"); a.addu(T1, S0, S0); a.sw(T1, 12, T0)
    a.lw(S0, 20, SP); a.lw(RA, 16, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 24)

    # int row_now(void): what the chosen row holds, and -1 if there is no such row
    a.label("row_now")
    a.la(T0, "row"); a.lw(T1, 0, T0); a.nop(); a.sltiu(T2, T1, 4); a.bne(T2, ZERO, "is there"); a.sll(T1, T1, 2)
    a.jr(RA); a.addiu(V0, ZERO, -1)
    a.label("is there")
    a.la(T0, "rows"); a.addu(T0, T0, T1); a.lw(V0, 0, T0); a.jr(RA); a.nop()

    # int *give(int bytes): new memory, always the same; void room_note(void): notes what is in it before anybody has set that
    a.label("give")
    a.la(V0, "room"); a.jr(RA); a.nop()
    a.label("room_note")
    a.addiu(SP, SP, -24); a.sw(RA, 16, SP); a.jal("give"); a.addiu(A0, ZERO, 16)
    a.lw(T1, 4, V0); a.la(T0, "count"); a.sw(T1, 12, T0); a.lw(RA, 16, SP); a.nop(); a.jr(RA); a.addiu(SP, SP, 24)

    a.label("frame_wait"); a.jr(RA); a.nop()                        # native
    a.label("reboot"); a.addiu(T2, ZERO, 0xA0); a.jr(T2); a.addiu(T1, ZERO, 0xA0)
    a.label("awake"); a.data(0)
    a.label("row"); a.data(1)
    a.label("rows"); a.data(10, 20, 30, 40)
    a.label("room"); a.data(5, 6, 7, 8)
    a.label("items"); a.data("item 2", 3, "item_by_two")
    a.label("item 2"); a.data(0, 40, "item_by_two")
    a.label("name"); a.data(0x64636261, 0x68676665, 0x00006A69)
    a.label("copy"); a.data(0, 0)
    a.label("place"); a.data(0, 0, 0, 0)
    a.label("count"); a.data(0, 0, 0, 0)
    a.label("end")
    return a


HEADER = '''#include "port.h"
#include "port_names.h"

struct item {{
    union {{
        SIZE(12)
        FIELD(0x00, REF(struct item) next)
        FIELD(0x04, int16_t amount)
        FIELD(0x08, ref grows)              /* a function: item_by_two */
    }};
}};
struct place {{ int32_t x, y, z, pad; }};

/* {clamp:08x} */ int32_t clamp(int32_t value, int32_t low, int32_t high);
/* {items_total:08x} */ int32_t items_total(const struct item *first);
/* {name_copy:08x} */ void name_copy(const char *from, char to[8]);
/* {place_note:08x} */ void place_note(struct place *to, int32_t x);
/* {item_grows:08x} */ void item_grows(struct item *item);
/* {item_by_two:08x} */ void item_by_two(struct item *item, int32_t *amount);
/* {mix:08x} */ int32_t mix(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e);
/* {nobody:08x} */ void nobody(int32_t x);          // x: 0 to 9
/* {beyond:08x} */ int32_t beyond(void);
/* {the_end:08x} */ void the_end(int32_t frame);
/* {last_words:08x} */ void last_words(int32_t frame);
/* {asks_first:08x} */ void asks_first(int32_t frame);
/* {row_now:08x} */ int32_t row_now(void);
/* {give:08x} */ int32_t *give(int32_t bytes);
/* {room_note:08x} */ void room_note(void);
/* {frame_wait:08x} */ void frame_wait(int32_t frame);
/* {reboot:08x} A0:A0 */ void reboot(void);
DATA({count:08x}, int32_t g_count[4])
DATA({awake:08x}, int32_t g_awake)
DATA({row:08x}, int32_t g_row)              // 0 to 3
DATA({rows:08x}, int32_t g_rows[4])
DATA({room:08x}, int32_t g_room[4])
'''
SOURCE = '''#include "items.h"

int32_t clamp(int32_t value, int32_t low, int32_t high) { return value < low ? low : value > high ? high : value; }

int32_t items_total(const struct item *first) {
    int32_t total = 0;
    g_count[0]++;
    for (const struct item *i = first; i; i = AT(struct item, i->next)) total += i->amount;
    return total;
}

void name_copy(const char *from, char to[8]) { memcpy(to, from, 8); }

void place_note(struct place *to, int32_t x) { *to = (struct place){x, 2 * x, 3 * x, 0}; }

void item_grows(struct item *item) {
    int32_t amount = item->amount;
    CALL_AS(item_by_two, item->grows, item, &amount);
    item->amount = (int16_t)amount;
}

int32_t mix(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e) { return a + b + (c + d) * e; }

void nobody(int32_t x) { g_count[3] = x; }

CHECK_WITH(beyond, "g_count[3]=&g_count")
int32_t beyond(void) { return *AT(const int32_t, g_count[3]); }

void the_end(int32_t frame) { frame_wait(frame); }

void last_words(int32_t frame) {
    g_count[3] = frame;
    the_end(frame);
}

void asks_first(int32_t frame) {
    if (!g_awake) reboot();
    frame_wait(frame);
    g_count[3] = 2 * frame;
}

int32_t row_now(void) { return g_rows[g_row & 3]; }

int32_t *give(int32_t bytes) { (void)bytes; return g_room; }
void room_note(void) { g_count[3] = 0 * give(16)[1]; }
'''
MAIN_HEADER = '''
/* {main:08x} */ void game_main(void);
DATA({items:08x}, struct item g_items[2])
DATA({name:08x}, char g_name[12])
DATA({copy:08x}, char g_copy[8])
DATA({place:08x}, struct place g_place)
'''
MAIN = '''
void item_by_two(struct item *item, int32_t *amount) { (void)item; *amount = (*amount + 2) & 63; }

void game_main(void) {
    for (int32_t frame = 0;; frame++) {
        g_count[1] = clamp(items_total(g_items), 5, 90);
        name_copy(g_name + 1, g_copy);
        place_note(&g_place, frame);
        item_grows(g_items);
        g_count[2] = mix(frame, 2, 3, 4, 7);
        frame_wait(frame);
    }
}
'''
ALLOWED = '''#include "items.h"

int port_never_returns(uint32_t function) {{ return function == 0x{the_end:08x}u; }}
'''
NATIVE = '''#include "devices.h"
#include "runtime.h"
extern psx_cpu *port_cpu __attribute__((weak));
void psx_game_init(psx_cpu *c) { if (&port_cpu) port_cpu = c; }
void game_frame_wait(psx_cpu *c);
void game_frame_wait(psx_cpu *c) {
    for (uint64_t frame = psx_frames; frame == psx_frames;) {
        if (c->cycles < psx_next_event) c->cycles = psx_next_event;
        psx_events(c, 0);
    }
}
'''


@unittest.skipUnless(CC and platform.system() == "Linux" and shutil.which("ld"), "needs a C compiler and GNU ld")
class Port(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = tempfile.TemporaryDirectory(prefix="psyq-recomp-port-")
        root = Path(cls.folder.name) / "game"
        (root / "port").mkdir(parents=True)
        a = cls.asm = program()
        exe = root / "main.exe"
        exe.write_bytes(a.exe("main"))
        at = {name.replace(" ", "_"): address for name, address in a.labels.items()}
        (root / "config.json").write_text(json.dumps({"overrides": {hex(at["frame_wait"]): "game_frame_wait"}}))
        (root / "native.c").write_text(NATIVE)
        (root / "port" / "items.h").write_text(HEADER.format(**at))
        (root / "port" / "items.c").write_text(SOURCE)
        (root / "port" / "allowed.c").write_text(ALLOWED.format(**at))
        # Locals and the fifth argument must compare correctly in a mirror of main RAM.
        arguments = [str(exe), "--stack", "0x807fff00", "--frames", "60"]
        edition = port.Edition(name="one", exe_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), config="config.json",
                               code=((BASE, a.labels["frame_wait"]),), gp=0, overlays=list, exe=lambda: exe,
                               runs=lambda: [("minute", arguments)], usual=("g_awake=1",), gives_memory=((a.labels["give"], 0),))
        cls.game = port.Game(name="Items", root=root, script="items.py", editions=(edition,), work=Path(cls.folder.name) / "work",
                             sources=lambda: [*(ROOT / "runtime" / n for n in RUNTIME), root / "native.c"])
        said = cls.run_tool("capture")
        assert "0 did not go the same way again" in said, said

    @classmethod
    def tearDownClass(cls):
        cls.folder.cleanup()

    @classmethod
    def run_tool(cls, *arguments, code=0):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            result = port.main(cls.game, list(arguments))
        if result != code:
            raise AssertionError(f"{arguments} gave {result}:\n{out.getvalue()}")
        return out.getvalue()

    def test_the_pseudo_code(self):
        said = self.run_tool("read", "items_total", "name_copy", "place_note", "item_grows", "mix", "clamp")
        self.assertIn("items_total(first) gives v0  // ", said)
        self.assertIn("g_count[0] = g_count[0] + 1", said)
        self.assertIn("to[0] = from[0].un", said)                           # a word at any address
        self.assertIn("s_10 = a + b\n   return ((c + d) * e) + s_10", said)  # a store that looks like one to save a register
        self.assertIn("(*item->grows)(item, &s_10", said)                   # a1 is set in the delay slot of the call
        self.assertIn("if value >= low {", said)

    def test_right_and_wrong_c(self):
        said = self.run_tool("check")
        self.assertIn("14 of 14 functions do the same as the original", said)
        self.assertRegex(said, r"place_note .*the same.*\n    not compared, since the original only has them from leftovers")
        self.assertRegex(said, r"nobody .*the same; \d+ comparisons, 0 of them captured calls")
        source = self.game.root / "port" / "items.c"
        for right, wrong, shows in (("value < low", "value <= low + 1", "result: "),
                                    ("g_count[0]++;", "", "g_count"), ("{x, 2 * x, 3 * x, 0}", "{x, 2 * x, 3, 0}", "a0[8]"),
                                    ("(int16_t)amount;", "(int16_t)(amount | 1);", "a0[4]")):
            source.write_text(SOURCE.replace(right, wrong))
            said = self.run_tool("check", "items.c", code=1)
            self.assertIn("13 of 14 functions", said)
            self.assertIn(shows, said)
        # what comes behind a wait, in a call that nobody captured; a number beyond the limits in its header; memory that nobody has set
        source.write_text(SOURCE.replace("g_count[3] = 2 * frame", "g_count[3] = 3 * frame"))
        self.assertRegex(self.run_tool("check", "asks_first", code=1), r"by native call 2: g_count\[3\]")
        header = self.game.root / "port" / "items.h"
        limited = header.read_text()
        header.write_text(limited.replace("// 0 to 3", ""))
        source.write_text(SOURCE)
        self.assertRegex(self.run_tool("check", "row_now", code=1), r"changed for this trial: g_row .* is ")
        header.write_text(limited)
        self.assertRegex(self.run_tool("check", "row_now", "room_note"), r"only has them from leftovers.*g_count\[3\]")
        source.write_text(SOURCE.replace("CHECK_WITH(", "//"))
        self.assertRegex(self.run_tool("check", "beyond", code=1), r"NOT COMPARED.*\n    no call that was made up made sense")
        for kind, says in (("CHECK_WITH", "nobody .*DIFFERENT"), ("CHECK_ONLY_WITH", "nobody .*the same")):
            source.write_text(SOURCE.replace("void nobody(int32_t x) {", f'{kind}(nobody, "g_count[2]=77")\n'
                                             "void nobody(int32_t x) { if (g_count[2] == 77)"))
            self.assertRegex(self.run_tool("check", "nobody", code=kind == "CHECK_WITH"), says)
        source.write_text(SOURCE)

    def test_whole_run_with_mixer_comparison(self):
        said = self.run_tool("runs", "--sound", "--jobs", "1")
        self.assertRegex(said, r"minute: identical sound, [1-9][0-9]* sample frames, sha256 [0-9a-f]{64}")

    def test_whole_runs_and_what_they_reach(self):
        said = self.run_tool("runs")
        self.assertRegex(said, r"minute: the same; \d+ native calls")
        source = self.game.root / "port" / "items.c"
        source.write_text(SOURCE.replace("int32_t mix(", "static int32_t mixed(") + """
int32_t mix(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e) {
    if (a == 30) frame_wait(a);
    return mixed(a, b, c, d, e);
}
""")
        said = self.run_tool("runs", code=1)
        self.assertRegex(said, r"minute: DIFFERENT from frame \d+ on")
        source.write_text(SOURCE)
        said = self.run_tool("seen", "--missing")
        self.assertRegex(said, r"nobody  4 instructions; no direct caller")
        self.assertIn("8 of 16 functions are called in the 1 recorded runs", said)
        self.assertIn("14 of 16 functions of the game's own are in C", self.run_tool("coverage"))

    def test_only_boot_still_needs_recompilation(self):
        # With every caller's dependencies met but no game_main yet, runs
        # must still enter the executable at the original start address.
        source = self.game.root / "port" / "items.c"
        source.write_text(SOURCE + MAIN.split("void game_main")[0])
        try:
            self.assertRegex(self.run_tool("runs"), r"minute: the same; \d+ native calls")
        finally:
            source.write_text(SOURCE)

    def test_a_whole_run_with_nothing_recompiled(self):
        header, source = self.game.root / "port" / "items.h", self.game.root / "port" / "items.c"
        at = {name.replace(" ", "_"): address for name, address in self.asm.labels.items()}
        header.write_text(HEADER.format(**at) + MAIN_HEADER.format(**at))
        source.write_text(SOURCE + MAIN)
        try:
            self.assertRegex(self.run_tool("runs"), r"minute: the same; \d+ native calls")
            folder = self.game.work / "one" / "built"
            self.assertTrue(list(folder.glob("*/follow/whole/recomp_table.c")))
            self.assertFalse(list(folder.glob("*/follow/whole/recomp_000.c")))
            source.write_text(SOURCE + MAIN.replace("clamp(items_total(g_items), 5, 90)", "clamp(items_total(g_items), 5, 91)")
                              .replace("frame_wait(frame)", "frame_wait(frame + g_count[1] / 91)"))
            said = self.run_tool("runs", code=1)
            self.assertRegex(said, r"native call \d+ is frame_wait .*; it is given something else")
            self.assertRegex(said, r"the original: main < .*|the original: .*with [0-9a-f]{8} ")
            self.assertRegex(said, r"ours: .*game_main, with [0-9a-f]{8} ")
        finally:
            header.write_text(HEADER.format(**at))
            source.write_text(SOURCE)


if __name__ == "__main__":
    unittest.main()
