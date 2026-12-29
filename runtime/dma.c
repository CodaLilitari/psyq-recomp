/* psyq-recomp runtime: the DMA controller (psx-spx, "DMA Channels").
 *
 * A transfer runs to the end as soon as it starts, then clears CHCR's busy bits and raises the
 * channel's DICR flag and the DMA interrupt if they are enabled. GPU transfers go word by word to
 * the GP0 parser (linked lists walked to their end marker); OTC writes ordering tables into RAM;
 * CD-ROM transfers take the CD controller's data FIFO; SPU transfers go to sound RAM; the MDEC
 * channels feed the decoder and take its decoded words. A channel with no model behind it (PIO)
 * completes without moving data, and the trace says so.
 */
#include <string.h>

#include "devices.h"

static uint32_t madr[7], bcr[7], chcr[7];
static uint32_t dpcr = 0x07654321u, dicr;

static const char *const channel_names[7] = {"MDEC in", "MDEC out", "GPU", "CD-ROM", "SPU", "PIO", "OTC"};

void psx_dma_reset(void) {
    memset(madr, 0, sizeof madr);
    memset(bcr, 0, sizeof bcr);
    memset(chcr, 0, sizeof chcr);
    dpcr = 0x07654321u;
    dicr = 0;
}

static void update_dicr_irq(void) {
    int master = (dicr & (1u << 15)) || ((dicr & (1u << 23)) && ((dicr >> 16) & (dicr >> 24) & 0x7F));
    uint32_t before = dicr & (1u << 31);
    dicr = (dicr & 0x7FFFFFFFu) | ((uint32_t)master << 31);
    if (master && !before) psx_irq_raise(IRQ_DMA);
}

static uint32_t ram_word(uint32_t address) {
    uint32_t v;
    memcpy(&v, psx_ram + (address & (psx_ram_mask & ~3u)), 4);
    return v;
}

static void transfer(psx_cpu *c, int n) {
    uint32_t rmask4 = psx_ram_mask & ~3u;
    uint32_t control = chcr[n], address = madr[n] & 0xFFFFFCu;
    unsigned sync = (control >> 9) & 3;
    int from_ram = control & 1, step = (control & 2) ? -4 : 4;
    uint32_t words;
    if (sync == 0) words = bcr[n] & 0xFFFF ? bcr[n] & 0xFFFF : 0x10000;
    else words = (bcr[n] & 0xFFFF) * (bcr[n] >> 16);
    uint64_t moved = 0;

    if (n == 6) {                                        /* OTC: an empty ordering table, back to front */
        for (uint32_t i = 0; i < words; i++, address -= 4) {
            uint32_t v = i + 1 == words ? 0x00FFFFFFu : ((address - 4) & psx_ram_mask);
            memcpy(psx_ram + (address & rmask4), &v, 4);
        }
        moved = words;
    } else if (n == 2 && sync == 2 && from_ram) {       /* GPU linked list */
        uint32_t node = address;
        for (unsigned guard = 0; guard < 1u << 20; guard++) {
            uint32_t header = ram_word(node);
            for (uint32_t i = 1; i <= header >> 24; i++) psx_gpu_gp0_from(node + 4 * i, ram_word(node + 4 * i));
            moved += (header >> 24) + 1;
            if (header & 0x800000u) break;
            node = header & rmask4;
        }
        madr[n] = 0x00FFFFFFu;
    } else if (n == 2) {
        for (uint32_t i = 0; i < words; i++, address += (uint32_t)step) {
            if (from_ram) psx_gpu_gp0_from(address, ram_word(address));
            else { uint32_t v = psx_gpu_read(c, 0x1F801810u, 4); memcpy(psx_ram + (address & rmask4), &v, 4); }
        }
        moved = words;
    } else if (n == 3 && !from_ram) {
        for (uint32_t i = 0; i < words; i++, address += 4) {
            uint8_t bytes[4] = {0};
            psx_cdrom_dma_read(bytes, 4);
            memcpy(psx_ram + (address & rmask4), bytes, 4);
        }
        moved = words;
    } else if (n == 0 && from_ram) {                    /* MDEC in */
        for (uint32_t i = 0; i < words; i++, address += (uint32_t)step) psx_mdec_word_in(ram_word(address));
        moved = words;
    } else if (n == 1 && !from_ram) {                   /* MDEC out */
        for (uint32_t i = 0; i < words; i++, address += (uint32_t)step) {
            uint32_t v = psx_mdec_word_out();
            memcpy(psx_ram + (address & rmask4), &v, 4);
        }
        moved = words;
    } else if (n == 4) {
        for (uint32_t i = 0; i < words; i++, address += 4) {
            if (from_ram) psx_spu_dma_write(psx_ram + (address & rmask4), 4);
            else psx_spu_dma_read(psx_ram + (address & rmask4), 4);
        }
        moved = words;
    } else {
        psx_trace_event(c->pc, "DMA %d (%s): %u words not moved: no model for it yet", n, channel_names[n], words);
    }
    psx_trace_event(c->pc, "DMA %d (%s) %s RAM %08x, %llu words, sync mode %u", n, channel_names[n],
                    from_ram ? "from" : "to", madr[n], (unsigned long long)moved, sync);
    chcr[n] &= ~((1u << 24) | (1u << 28));
    if (dicr & (1u << (16 + n))) dicr |= 1u << (24 + n);
    update_dicr_irq();
}

uint32_t psx_dma_read(psx_cpu *c, uint32_t physical, int size) {
    (void)c; (void)size;
    uint32_t reg = physical & ~3u;
    uint32_t value;
    if (reg == 0x1F8010F0u) value = dpcr;
    else if (reg == 0x1F8010F4u) value = dicr;
    else {
        int n = (int)((reg - 0x1F801080u) >> 4);
        if (n < 0 || n > 6) return 0;
        switch (reg & 0xC) {
        case 0x0: value = madr[n]; break;
        case 0x4: value = bcr[n]; break;
        case 0x8: value = chcr[n]; break;
        default: return 0;
        }
    }
    return value >> (8 * (physical & 3));        /* byte and halfword reads take their own slice */
}

/* A byte or halfword write merged into the register it lands in (libraries set DICR's enable
 * bits by writing its third byte, for one). */
static uint32_t merged(uint32_t old, uint32_t value, uint32_t physical, int size) {
    if (size >= 4) return value;
    unsigned shift = (physical & 3) * 8;
    uint32_t mask = (size == 1 ? 0xFFu : 0xFFFFu) << shift;
    return (old & ~mask) | ((value << shift) & mask);
}

void psx_dma_write(psx_cpu *c, uint32_t physical, uint32_t value, int size) {
    uint32_t reg = physical & ~3u;
    if (reg == 0x1F8010F0u) { dpcr = merged(dpcr, value, physical, size); return; }
    if (reg == 0x1F8010F4u) {
        /* Bits 0-5, 15, 16-23 are written; flags 24-30 are acknowledged by writing 1. A sub-word
         * write touches only its own bytes: it neither rewrites the other control bits nor
         * acknowledges flags outside them. */
        unsigned shift = (physical & 3) * 8;
        uint32_t written = (size >= 4 ? 0xFFFFFFFFu : (size == 1 ? 0xFFu : 0xFFFFu) << shift);
        uint32_t incoming = merged(dicr, value, physical, size);
        uint32_t control = 0x00FF803Fu & written;
        uint32_t flags = dicr & ~(incoming & written) & 0x7F000000u;
        dicr = (dicr & ~written & ~0x7F000000u) | (incoming & control) | flags;
        update_dicr_irq();
        return;
    }
    int n = (int)((reg - 0x1F801080u) >> 4);
    if (n < 0 || n > 6) return;
    switch (reg & 0xC) {
    case 0x0: madr[n] = merged(madr[n], value, physical, size) & 0xFFFFFFu; break;
    case 0x4: bcr[n] = merged(bcr[n], value, physical, size); break;
    case 0x8: {
        value = merged(chcr[n], value, physical, size);
        chcr[n] = n == 6 ? (value & 0x51000000u) | 2u : value;
        unsigned sync = (chcr[n] >> 9) & 3;
        int enabled = (dpcr >> (4 * n + 3)) & 1;
        int start = (chcr[n] & (1u << 24)) && (sync != 0 || (chcr[n] & (1u << 28)));
        if (start && enabled) transfer(c, n);
        break;
    }
    }
}
