"""A program that is made of a port alone (recomp/psxport.py): nothing is recompiled, and nothing of a game is read to build it."""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT), str(Path(__file__).resolve().parent)]

from asm import Asm  # noqa: E402
from cc import CC, EXE, EXTRA_FLAGS, WINDOWS  # noqa: E402
from recomp import psxport  # noqa: E402

RUNTIME = ["cpu.c", "memory.c", "bios.c", "gte.c", "time.c", "irq.c", "timers.c", "gpu.c", "dma.c", "cdrom.c", "spu.c",
           "audio_pack.c", "sio0.c", "mdec.c", "fiber.c", "card.c", "net.c", "libetc.c", "libapi.c", "libcd_direct.c",
           "libgpu_direct.c", "libpad.c", "libmcrd.c", "libpress.c", "libspu.c", "port.c", "headless.c"]
HEADER = '''#include "port.h"
#include "port_names.h"

/* 80010000 */ void program_start(void);
/* 80010800 */ void divides(const int32_t *what, int32_t by);
/* 80020000 A0:2F */ int32_t bios_rand(void);
/* 80020010 */ void show(const char *what, int32_t number);
/* 80020020 */ int32_t nobody_asks(int32_t for_this);
/* one:80100000 */ int32_t one_first(int32_t x);
/* one:80100100 */ int32_t one_last(int32_t x);
/* two:80100000 */ int32_t two_first(int32_t x);
DATA(80010010, int32_t g_number)
'''
SOURCE = '''#include "program.h"

void program_start(void) {
    port_cpu->r[29] = 0x801FFF00;
    show("in the file", g_number);
    if (g_number == 43) divides(&g_number, 0);
    if (g_number == 44) show("on a stack of its own", 0);
    if (g_number == 45) divides(&g_number, one_last(2));
    port_overlay_loaded("one.ovr");
    show("one", CALL(0x80100000, 5));
    port_overlay_loaded("TWO.OVR");
    show("two", CALL(0x80100000, 5));
    show("behind two", CALL(0x80100100, 5));
    const int32_t first = bios_rand();
    show("a random number", first >= 0 && first <= 32767 && first != bios_rand());
    int32_t block[2] = {7, 7};
    port_fresh(block, sizeof block);
    show("fresh", block[0] | block[1]);
    show("the end", 0);
}
__attribute__((noinline)) void divides(const int32_t *what, int32_t by) {
    if (by > 1) show("nobody is there", CALL(0x80040000, by));
    show("the answer", *(const volatile int32_t *)what / by);
}
int32_t one_first(int32_t x) { return 10 + x; }
int32_t one_last(int32_t x) { return 20 + x; }
int32_t two_first(int32_t x) { return 30 + x; }
'''
NATIVE = '''#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "devices.h"
#include "program.h"
#include "runtime.h"
void psx_game_init(psx_cpu *c) { port_cpu = c; }
static void on_a_fiber(void *nothing) { divides(nothing, 1); }
void game_show(psx_cpu *c);
void game_show(psx_cpu *c) {
    printf("%s: %d\\n", AT(const char, c->r[4]), (int)c->r[5]);
    if (!strcmp(AT(const char, c->r[4]), "on a stack of its own")) psx_fiber_switch(psx_fiber_create(on_a_fiber, NULL));
    if (!strcmp(AT(const char, c->r[4]), "the end")) exit(0);
}
'''


class PsxPort(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="psyq-recomp-psxport-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.port, self.out = self.root / "port", self.root / "generated"
        self.port.mkdir()
        self.write(HEADER, SOURCE)
        self.config({"overrides": {"0x80020010": "game_show"}, "hooks": {"0x80010000": "nothing_that_counts"}})

    def write(self, header, source):
        (self.port / "program.h").write_text(header)
        (self.port / "program.c").write_text(source)

    def config(self, settings):
        (self.root / "config.json").write_text(json.dumps(settings))

    def generate(self):
        return psxport.main([str(self.port), "--out", str(self.out), "--config", str(self.root / "config.json"),
                             "--overlay", "one.ovr=0x200@0x80100000", "--overlay", "two.ovr=0x100@0x80100000"])

    @unittest.skipUnless(CC, "needs a C compiler")
    def test_a_program_with_overlays(self):
        self.out.mkdir()
        (self.out / "recomp_000.c").write_text("#error what a recompiler left there\n")
        self.assertEqual(self.generate(), 0)
        self.assertEqual(sorted(p.name for p in self.out.iterdir()), ["port_glue.c", "port_names.h", "recomp_table.c"])
        (self.root / "native.c").write_text(NATIVE)
        program = Asm(0x80010000)
        program.label("start")
        program.data(0, 0, 0, 0, 42)                                # no code, only what g_number begins with
        (self.root / "main.exe").write_bytes(program.exe("start"))
        sources = [*sorted(self.out.glob("*.c")), *sorted(self.port.glob("*.c")), self.root / "native.c",
                   *(ROOT / "runtime" / name for name in RUNTIME)]
        binary = self.root / f"program{EXE}"
        built = subprocess.run([CC, "-std=c11", "-O1", "-w", "-fwrapv", "-fno-strict-aliasing", *EXTRA_FLAGS, "-I", ROOT / "runtime",
                                "-I", self.out, "-I", self.port, *sources, "-o", binary, *(["-lws2_32"] if WINDOWS else ["-lm"])],
                               capture_output=True, text=True)
        self.assertEqual(built.returncode, 0, built.stderr)
        command = [binary, self.root / "main.exe", "--stack", "0x801fff00", "--frames", "3"]
        said = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(said.stdout.splitlines()[:7], ["in the file: 42", "one: 15", "two: 35", "behind two: 25", "a random number: 1",
                                                        "fresh: 0", "the end: 0"], said.stderr)
        # If the C itself fails, or the library stops it, the log says where.
        for number, what, caller in ((43, "a division by 0", "program_start"), (44, "no memory is at 0", ""), (45, None, "")):
            with self.subTest(what):
                program = Asm(0x80010000)
                program.label("start")
                program.data(0, 0, 0, 0, number)
                (self.root / "main.exe").write_bytes(program.exe("start"))
                said = subprocess.run(command, capture_output=True, text=True)
                if what:
                    self.assertNotIn(said.returncode, range(256), said.stderr)
                    self.assertRegex(said.stderr, r"(?m)^  in divides\+0x[0-9a-f]+ \(\S+\+0x[0-9a-f]+\)\n  from " + caller)
                    self.assertEqual(said.stderr.splitlines()[-1],
                                     f"The game failed in divides, in frame 0: {what}. Please report it with this log.")
                else:
                    self.assertIn("  called from: divides < program_start\n", said.stdout, said.stderr)

    def test_what_is_missing_is_named(self):
        self.write(HEADER, SOURCE.replace('show("the end", 0);', 'show("the end", nobody_asks(1));'))
        with self.assertRaisesRegex(SystemExit, r"has to be recompiled for 1: nobody_asks \(program.h\)"):
            self.generate()
        self.write(HEADER, SOURCE)
        self.config({"overrides": {"0x80020010": "game_show", "0x80010000": "game_start"}})
        with self.assertRaisesRegex(SystemExit, "in the config as well: program_start"):
            self.generate()
        self.config({"overlay_overrides": {"three.ovr": {"0x80100000": "game_three"}}})
        with self.assertRaisesRegex(SystemExit, "no overlay is called three.ovr"):
            self.generate()


if __name__ == "__main__":
    unittest.main()
