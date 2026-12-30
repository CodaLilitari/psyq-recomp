"""A native function and translated code must see the same RAM, including expanded allocations."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from cc import CC, EXE, EXTRA_FLAGS  # noqa: E402

PROGRAM = r"""
#include <assert.h>
#include "port.h"

uint8_t psx_ram[PSX_RAM_MAX_SIZE], psx_scratchpad[PSX_SCRATCH_SIZE];
uint32_t psx_ram_mask = PSX_RAM_SIZE - 1u;

int main(void) {
    const ref base = 0x80010010u, upper = base + PSX_RAM_SIZE;
    uint8_t *low = psx_ram + 0x10010, *high = low + PSX_RAM_SIZE;
    assert(AT(void, 0u) == NULL);
    assert(AT(void, upper) == low);
    assert(ADDRESS(high) == 0u);
    psx_ram_mask = PSX_RAM_MAX_SIZE - 1u;
    assert(AT(void, upper) == high);
    assert(port_ram(upper) == high);
    assert(AT(void, upper + PSX_RAM_MAX_SIZE) == high);
    assert(ADDRESS(high) == upper);
    assert(ADDRESS(psx_ram + PSX_RAM_MAX_SIZE - 1u) == 0x80000000u + PSX_RAM_MAX_SIZE - 1u);
    *AT(uint8_t, upper) = 91;
    assert(*low == 0 && *high == 91);
    assert(AT(void, 0x1F800010u) == psx_scratchpad + 16);
    assert(ADDRESS(psx_scratchpad + 16) == 0x1F800010u);
    psx_ram_mask = PSX_RAM_SIZE - 1u;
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
            probe.write_text(PROGRAM, encoding="utf-8")
            subprocess.run([CC, "-std=c11", "-O2", *EXTRA_FLAGS, "-I", str(HERE.parent / "runtime"),
                            str(probe), "-o", str(program)], check=True)
            subprocess.run([str(program)], check=True, timeout=10)
