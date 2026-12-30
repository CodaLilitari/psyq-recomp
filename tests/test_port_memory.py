"""A native function and translated code must see the same RAM, including expanded allocations."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent), str(HERE.parent / "tools")]
from port.glue import Function, Parameter, entry  # noqa: E402
from cc import CC, EXE, EXTRA_FLAGS  # noqa: E402

PROGRAM = r"""
#include <assert.h>
#include "port.h"
#include "spy.h"
#include "free.h"
#include "kernel.h"

uint32_t psx_read_slow(psx_cpu *c, uint32_t addr, int size, uint32_t pc) {
    (void)c; (void)addr; (void)size; (void)pc; assert(0); return 0;
}
void psx_write_slow(psx_cpu *c, uint32_t addr, uint32_t value, int size, uint32_t pc) {
    (void)c; (void)addr; (void)value; (void)size; (void)pc; assert(0);
}

static uint64_t event_after(void) { return 900; }
void psx_events(psx_cpu *c, uint32_t pc) { (void)c; (void)pc; }

uint8_t psx_ram[PSX_RAM_MAX_SIZE], psx_scratchpad[PSX_SCRATCH_SIZE];
uint32_t psx_ram_mask = PSX_RAM_SIZE - 1u;
int psx_cache_isolated;

static uint8_t *choose(const uint8_t *in, uint8_t *out) {
    port_cpu->r[5] = 0;                    /* a nested call may clobber the arguments */
    return *in ? out : out + 1;
}
psx_cpu *port_cpu;
ENTRY_POINT

int main(void) {
    const ref base = 0x80010010u, upper = base + PSX_RAM_SIZE;
    uint8_t *low = psx_ram + 0x10010, *high = low + PSX_RAM_SIZE;
    assert(AT(void, 0u) == NULL);
    assert(port_ram(0) == psx_ram);
    assert(port_ram(0x1f800000u) == psx_scratchpad);
    assert(port_ram(0x9f8003ffu) == psx_scratchpad + 0x3ff);
    assert(AT(void, upper) == low);
    static psx_cpu cpu;
    port_cpu = &cpu;
    cpu.r[4] = base;
    cpu.r[5] = upper;
    *low = 1;
    port_choose(&cpu);
    assert(cpu.r[2] == upper);
    *low = 0;
    cpu.r[5] = upper;
    port_choose(&cpu);
    assert(cpu.r[2] == base + 1u);
    assert(ADDRESS(high) == 0u);
    psx_ram_mask = PSX_RAM_MAX_SIZE - 1u;
    assert(AT(void, upper) == high);
    assert(port_ram(upper) == high);
    *AT(uint8_t, 0x1f800004u) = 17;
    assert(*(uint8_t *)port_ram(0x1f800004u) == 17 && !psx_ram[4]);
    assert(ADDRESS(port_ram(0x1f800004u)) == 0x1f800004u);
    assert(AT(void, upper + PSX_RAM_MAX_SIZE) == high);
    assert(ADDRESS(high) == upper);
    assert(ADDRESS(psx_ram + PSX_RAM_MAX_SIZE - 1u) == 0x80000000u + PSX_RAM_MAX_SIZE - 1u);
    /* The checker must see the same string operation as the C command
     * parser, even across the two halves of RAM. Do not pad or overrun. */
    memcpy(low, "Z+", 3);
    memcpy(high, "ABCD", 5);
    low[5] = 0x5a;
    cpu.r[4] = base;
    cpu.r[5] = upper;
    cpu.r[6] = 2;
    assert(kernel_memory(&cpu, 0x16) && cpu.r[2] == base);
    assert(!strcmp((char *)low, "Z+AB") && low[5] == 0x5a);
    cpu.r[6] = 0;
    assert(kernel_memory(&cpu, 0x16) && low[4] == 0 && low[5] == 0x5a);
    cpu.r[6] = 16;
    low[9] = 0x5b;
    assert(kernel_memory(&cpu, 0x16) && !strcmp((char *)low, "Z+ABABCD") && low[9] == 0x5b);
    *low = 0;
    *AT(uint8_t, upper) = 91;
    assert(*low == 0 && *high == 91);
    assert(AT(void, 0x1F800010u) == psx_scratchpad + 16);
    assert(ADDRESS(psx_scratchpad + 16) == 0x1F800010u);
    /* The reference clears locals and new allocations in the very
     * same bank that the program is about to use, even on a mirror. */
    const spy_shape shape = {.own_stack = 8, .gives_memory = 1};
    const uint32_t sizes[4] = {5, 0, 0, 0};
    time_passes(&cpu);
    assert(cpu.cycles == CALL_COST);
    *low = 0x61;
    cpu.r[29] = upper + PSX_RAM_MAX_SIZE + 8;
    forget(&cpu, &shape);
    assert(*low == 0x61 && *high == 0);
    *high = high[7] = high[8] = 0x62;
    cpu.r[2] = upper;
    make_fresh(&cpu, &shape, sizes);
    assert(*low == 0x61 && *high == 0 && high[7] == 0 && high[8] == 0x62);
    cpu.r[29] = 0x1f800018u;
    psx_scratchpad[16] = 9;
    forget(&cpu, &shape);
    assert(psx_scratchpad[16] == 0 && *low == 0x61);
    psx_ram_mask = PSX_RAM_SIZE - 1u;
    *high = 0x63;
    cpu.r[29] = upper + 8;
    forget(&cpu, &shape);
    assert(*low == 0 && *high == 0x63);
    *low = 0x64;
    make_fresh(&cpu, &shape, sizes);
    assert(*low == 0 && *high == 0x63);
    assert(port_ram(upper) == low);
    assert(ADDRESS(high) == 0u);
    return 0;
}
"""


@unittest.skipUnless(CC, "a C11 compiler is needed")
class PortMemory(unittest.TestCase):
    def test_both_ram_sizes_and_their_mirrors(self):
        with tempfile.TemporaryDirectory() as tmp:
            probe, program = Path(tmp) / "addresses.c", Path(tmp) / ("addresses" + EXE)
            fn = Function("choose", 0x80012000, "uint8_t *",
                          [Parameter("const uint8_t *", "in"), Parameter("uint8_t", "out", "[2]")], "game.h")
            probe.write_text(PROGRAM.replace("ENTRY_POINT", entry(fn)), encoding="utf-8")
            subprocess.run([CC, "-std=c11", "-O2", *EXTRA_FLAGS, "-I", str(HERE.parent / "runtime"),
                            "-I", str(HERE.parent / "tools" / "port"),
                            str(probe), "-o", str(program)], check=True, timeout=60)
            subprocess.run([str(program)], check=True, timeout=10)
