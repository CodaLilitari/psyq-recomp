/* psyq-recomp runtime: the SPU's registers and sound RAM (psx-spx, "Sound Processing Unit").
 *
 * No sound yet. The registers hold what is written; SPUSTAT reports SPUCNT's mode at once and
 * never busy; transfers to sound RAM (manual, through the FIFO, or by DMA 4) land in a 512 KB
 * array that the mixer will read later.
 */
#include <string.h>

#include "devices.h"

static uint16_t regs[0x200];        /* 1F801C00..1F801FFF, as halfwords */
static uint8_t sound_ram[512 * 1024];
static uint32_t transfer_address;

void psx_spu_reset(void) {
    memset(regs, 0, sizeof regs);
    memset(sound_ram, 0, sizeof sound_ram);
    transfer_address = 0;
}

static uint16_t spucnt(void) { return regs[(0x1F801DAAu - 0x1F801C00u) / 2]; }

uint32_t psx_spu_read(psx_cpu *c, uint32_t physical, int size) {
    (void)c;
    uint32_t index = (physical - 0x1F801C00u) / 2;
    uint32_t value;
    if (physical == 0x1F801DAEu) {                    /* SPUSTAT */
        uint16_t control = spucnt();
        unsigned mode = (control >> 4) & 3;
        value = (control & 0x3Fu) | ((control >> 5 & 1u) << 7) | ((mode == 2) << 8) | ((mode == 3) << 9);
    } else if (physical == 0x1F801DA6u) {
        value = transfer_address / 8;
    } else {
        value = regs[index & 0x1FF];
    }
    if (size == 4) value |= (uint32_t)regs[(index + 1) & 0x1FF] << 16;
    return value;
}

void psx_spu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    (void)c;
    for (int half = 0; half < (size == 4 ? 2 : 1); half++, physical += 2, value >>= 16) {
        uint32_t index = (physical - 0x1F801C00u) / 2;
        uint16_t v = (uint16_t)value;
        if (size == 1) v = (uint16_t)((regs[index & 0x1FF] & 0xFF00u) | (value & 0xFFu));
        if (physical == 0x1F801DA6u) transfer_address = (uint32_t)v * 8u;
        if (physical == 0x1F801DA8u) {                /* the transfer FIFO, written straight to sound RAM */
            memcpy(sound_ram + (transfer_address & 0x7FFFE), &v, 2);
            transfer_address = (transfer_address + 2) & 0x7FFFF;
        }
        regs[index & 0x1FF] = v;
    }
}

void psx_spu_dma_write(const uint8_t *data, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) sound_ram[(transfer_address + i) & 0x7FFFF] = data[i];
    transfer_address = (transfer_address + bytes) & 0x7FFFF;
}

void psx_spu_dma_read(uint8_t *out, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) out[i] = sound_ram[(transfer_address + i) & 0x7FFFF];
    transfer_address = (transfer_address + bytes) & 0x7FFFF;
}
