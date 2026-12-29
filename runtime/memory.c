/* psyq-recomp runtime: memory outside RAM's fast path, the I/O registers, and waits on them.
 *
 * Registers of a modelled device go to its model (the `devices` table below). Any other I/O
 * register either holds what was written to it ("storage": control and configuration registers,
 * which read back on hardware too) or is a device's status or data port, which reads 0 until the
 * baseline's model for that device exists. Every access is traced, and reading the same registers
 * with the same values over and over is a wait. Register names and addresses: psx-spx, "I/O Map".
 */
#include <stdlib.h>
#include <string.h>

#include "devices.h"

uint8_t psx_ram[PSX_RAM_MAX_SIZE];
uint32_t psx_ram_mask = PSX_RAM_SIZE - 1u;
psx_ext_bus_read_fn psx_ext_bus_read;
psx_ext_bus_write_fn psx_ext_bus_write;
uint8_t psx_scratchpad[PSX_SCRATCH_SIZE];
static uint8_t io_bytes[0x2000];          /* 1F801000..1F802FFF */
int psx_cache_isolated;
uint32_t psx_cache_control;

void psx_memory_set_ram_4mb(int enabled) {
    psx_ram_mask = enabled ? (PSX_RAM_MAX_SIZE - 1u) : (PSX_RAM_SIZE - 1u);
}

int psx_memory_ram_4mb(void) {
    return psx_ram_mask == (PSX_RAM_MAX_SIZE - 1u);
}

enum { STORE = 0, STATUS = 1 };

typedef struct io_register {
    uint32_t start, end;    /* physical, end exclusive */
    int kind;
    const char *name;
    const char *group;
} io_register;

static const io_register registers[] = {
    {0x1F801000, 0x1F801004, STORE, "EXP1_BASE", "memctrl"},
    {0x1F801004, 0x1F801008, STORE, "EXP2_BASE", "memctrl"},
    {0x1F801008, 0x1F80100C, STORE, "EXP1_DELAY", "memctrl"},
    {0x1F80100C, 0x1F801010, STORE, "EXP3_DELAY", "memctrl"},
    {0x1F801010, 0x1F801014, STORE, "BIOS_DELAY", "memctrl"},
    {0x1F801014, 0x1F801018, STORE, "SPU_DELAY", "memctrl"},
    {0x1F801018, 0x1F80101C, STORE, "CDROM_DELAY", "memctrl"},
    {0x1F80101C, 0x1F801020, STORE, "EXP2_DELAY", "memctrl"},
    {0x1F801020, 0x1F801024, STORE, "COM_DELAY", "memctrl"},
    {0x1F801040, 0x1F801044, STATUS, "JOY_DATA", "sio0"},
    {0x1F801044, 0x1F801048, STATUS, "JOY_STAT", "sio0"},
    {0x1F801048, 0x1F80104A, STORE, "JOY_MODE", "sio0"},
    {0x1F80104A, 0x1F80104C, STORE, "JOY_CTRL", "sio0"},
    {0x1F80104E, 0x1F801050, STORE, "JOY_BAUD", "sio0"},
    {0x1F801050, 0x1F801054, STATUS, "SIO_DATA", "sio1"},
    {0x1F801054, 0x1F801058, STATUS, "SIO_STAT", "sio1"},
    {0x1F801058, 0x1F80105A, STORE, "SIO_MODE", "sio1"},
    {0x1F80105A, 0x1F80105C, STORE, "SIO_CTRL", "sio1"},
    {0x1F80105C, 0x1F80105E, STORE, "SIO_MISC", "sio1"},
    {0x1F80105E, 0x1F801060, STORE, "SIO_BAUD", "sio1"},
    {0x1F801060, 0x1F801064, STORE, "RAM_SIZE", "memctrl"},
    {0x1F801070, 0x1F801074, STATUS, "I_STAT", "irq"},
    {0x1F801074, 0x1F801078, STORE, "I_MASK", "irq"},
    {0x1F801080, 0x1F801084, STORE, "D0_MADR (MDEC in)", "dma"},
    {0x1F801084, 0x1F801088, STORE, "D0_BCR", "dma"},
    {0x1F801088, 0x1F80108C, STORE, "D0_CHCR", "dma"},
    {0x1F801090, 0x1F801094, STORE, "D1_MADR (MDEC out)", "dma"},
    {0x1F801094, 0x1F801098, STORE, "D1_BCR", "dma"},
    {0x1F801098, 0x1F80109C, STORE, "D1_CHCR", "dma"},
    {0x1F8010A0, 0x1F8010A4, STORE, "D2_MADR (GPU)", "dma"},
    {0x1F8010A4, 0x1F8010A8, STORE, "D2_BCR", "dma"},
    {0x1F8010A8, 0x1F8010AC, STORE, "D2_CHCR", "dma"},
    {0x1F8010B0, 0x1F8010B4, STORE, "D3_MADR (CDROM)", "dma"},
    {0x1F8010B4, 0x1F8010B8, STORE, "D3_BCR", "dma"},
    {0x1F8010B8, 0x1F8010BC, STORE, "D3_CHCR", "dma"},
    {0x1F8010C0, 0x1F8010C4, STORE, "D4_MADR (SPU)", "dma"},
    {0x1F8010C4, 0x1F8010C8, STORE, "D4_BCR", "dma"},
    {0x1F8010C8, 0x1F8010CC, STORE, "D4_CHCR", "dma"},
    {0x1F8010D0, 0x1F8010D4, STORE, "D5_MADR (PIO)", "dma"},
    {0x1F8010D4, 0x1F8010D8, STORE, "D5_BCR", "dma"},
    {0x1F8010D8, 0x1F8010DC, STORE, "D5_CHCR", "dma"},
    {0x1F8010E0, 0x1F8010E4, STORE, "D6_MADR (OTC)", "dma"},
    {0x1F8010E4, 0x1F8010E8, STORE, "D6_BCR", "dma"},
    {0x1F8010E8, 0x1F8010EC, STORE, "D6_CHCR", "dma"},
    {0x1F8010F0, 0x1F8010F4, STORE, "DPCR", "dma"},
    {0x1F8010F4, 0x1F8010F8, STORE, "DICR", "dma"},
    {0x1F801100, 0x1F801104, STATUS, "T0_COUNT (dotclock)", "timers"},
    {0x1F801104, 0x1F801108, STORE, "T0_MODE", "timers"},
    {0x1F801108, 0x1F80110C, STORE, "T0_TARGET", "timers"},
    {0x1F801110, 0x1F801114, STATUS, "T1_COUNT (hblank)", "timers"},
    {0x1F801114, 0x1F801118, STORE, "T1_MODE", "timers"},
    {0x1F801118, 0x1F80111C, STORE, "T1_TARGET", "timers"},
    {0x1F801120, 0x1F801124, STATUS, "T2_COUNT (sysclock/8)", "timers"},
    {0x1F801124, 0x1F801128, STORE, "T2_MODE", "timers"},
    {0x1F801128, 0x1F80112C, STORE, "T2_TARGET", "timers"},
    {0x1F801800, 0x1F801801, STATUS, "CD_STATUS/INDEX", "cdrom"},
    {0x1F801801, 0x1F801802, STATUS, "CD_1 (command/response)", "cdrom"},
    {0x1F801802, 0x1F801803, STATUS, "CD_2 (parameter/data)", "cdrom"},
    {0x1F801803, 0x1F801804, STATUS, "CD_3 (request/interrupt)", "cdrom"},
    {0x1F801810, 0x1F801814, STATUS, "GP0/GPUREAD", "gpu"},
    {0x1F801814, 0x1F801818, STATUS, "GP1/GPUSTAT", "gpu"},
    {0x1F801820, 0x1F801824, STATUS, "MDEC0 (command/data)", "mdec"},
    {0x1F801824, 0x1F801828, STATUS, "MDEC1 (control/status)", "mdec"},
    {0x1F801C00, 0x1F801D80, STORE, "SPU voice registers", "spu"},
    {0x1F801D80, 0x1F801D88, STORE, "SPU main/reverb volume", "spu"},
    {0x1F801D88, 0x1F801D8C, STORE, "SPU KON (key on)", "spu"},
    {0x1F801D8C, 0x1F801D90, STORE, "SPU KOFF (key off)", "spu"},
    {0x1F801D90, 0x1F801D9C, STORE, "SPU PMON/NON/EON", "spu"},
    {0x1F801D9C, 0x1F801DA0, STATUS, "SPU ENDX", "spu"},
    {0x1F801DA0, 0x1F801DA2, STORE, "SPU unknown 1DA0", "spu"},
    {0x1F801DA2, 0x1F801DA4, STORE, "SPU reverb work area start", "spu"},
    {0x1F801DA4, 0x1F801DA6, STORE, "SPU IRQ address", "spu"},
    {0x1F801DA6, 0x1F801DA8, STORE, "SPU transfer address", "spu"},
    {0x1F801DA8, 0x1F801DAA, STORE, "SPU transfer FIFO", "spu"},
    {0x1F801DAA, 0x1F801DAC, STORE, "SPUCNT", "spu"},
    {0x1F801DAC, 0x1F801DAE, STORE, "SPU transfer control", "spu"},
    {0x1F801DAE, 0x1F801DB0, STATUS, "SPUSTAT", "spu"},
    {0x1F801DB0, 0x1F801DC0, STORE, "SPU CD/external volume", "spu"},
    {0x1F801DC0, 0x1F801E00, STORE, "SPU reverb configuration", "spu"},
    {0x1F801E00, 0x1F801E60, STATUS, "SPU current voice volume", "spu"},
    {0x1F801E60, 0x1F802000, STORE, "SPU unknown", "spu"},
    {0x1F802000, 0x1F803000, STORE, "expansion 2", "exp2"},
};

/* The baseline's device models (devices.h). Registers outside them keep the inert behaviour above. */
static const psx_device devices[] = {
    {0x1F801040, 0x1F801050, "sio0", psx_sio0_read, psx_sio0_write},
    {0x1F801070, 0x1F801078, "irq", psx_irq_read, psx_irq_write},
    {0x1F801080, 0x1F801100, "dma", psx_dma_read, psx_dma_write},
    {0x1F801100, 0x1F801130, "timers", psx_timers_read, psx_timers_write},
    {0x1F801800, 0x1F801804, "cdrom", psx_cdrom_read, psx_cdrom_write},
    {0x1F801810, 0x1F801818, "gpu", psx_gpu_read, psx_gpu_write},
    {0x1F801820, 0x1F801828, "mdec", psx_mdec_read, psx_mdec_write},
    {0x1F801C00, 0x1F802000, "spu", psx_spu_read, psx_spu_write},
};

const psx_device *psx_device_at(uint32_t physical) {
    for (size_t i = 0; i < sizeof devices / sizeof devices[0]; i++)
        if (physical >= devices[i].start && physical < devices[i].end) return &devices[i];
    return NULL;
}

static uint32_t disabled_devices;

void psx_device_disable(uint32_t mask) { disabled_devices |= mask; }
void psx_device_enable(uint32_t mask) { disabled_devices &= ~mask; }
uint32_t psx_device_disabled_mask(void) { return disabled_devices; }

static const struct { const char *name; uint32_t bit; } dev_names[] = {
    {"sio0", PSX_DEV_SIO0}, {"irq", PSX_DEV_IRQ}, {"dma", PSX_DEV_DMA},
    {"timers", PSX_DEV_TIMERS}, {"cdrom", PSX_DEV_CDROM}, {"gpu", PSX_DEV_GPU},
    {"mdec", PSX_DEV_MDEC}, {"spu", PSX_DEV_SPU},
};

int psx_device_parse_mask(const char *spec, uint32_t *out_mask) {
    if (!spec || !*spec || !out_mask) return -1;
    uint32_t mask = 0;
    const char *p = spec;
    while (*p) {
        size_t len = strcspn(p, ",");
        if (len == 0) return -1;
        uint32_t bit = 0;
        for (size_t i = 0; i < sizeof dev_names / sizeof dev_names[0]; i++) {
            if (strlen(dev_names[i].name) == len && memcmp(p, dev_names[i].name, len) == 0) {
                bit = dev_names[i].bit;
                break;
            }
        }
        if (!bit) return -1;
        mask |= bit;
        p += len + (p[len] == ',');
    }
    *out_mask = mask;
    return 0;
}

static uint32_t device_mask_for(uint32_t physical) {
    if (physical >= 0x1F801040u && physical < 0x1F801050u) return PSX_DEV_SIO0;
    if (physical >= 0x1F801070u && physical < 0x1F801078u) return PSX_DEV_IRQ;
    if (physical >= 0x1F801080u && physical < 0x1F8010A0u) return PSX_DEV_DMA | PSX_DEV_MDEC;
    if (physical >= 0x1F8010A0u && physical < 0x1F8010B0u) return PSX_DEV_DMA | PSX_DEV_GPU;
    if (physical >= 0x1F8010B0u && physical < 0x1F8010C0u) return PSX_DEV_DMA | PSX_DEV_CDROM;
    if (physical >= 0x1F8010C0u && physical < 0x1F8010D0u) return PSX_DEV_DMA | PSX_DEV_SPU;
    if (physical >= 0x1F8010D0u && physical < 0x1F8010E0u) return PSX_DEV_DMA;
    if (physical >= 0x1F8010E0u && physical < 0x1F8010F0u) return PSX_DEV_DMA | PSX_DEV_GPU;
    if (physical >= 0x1F8010F0u && physical < 0x1F801100u) return PSX_DEV_DMA;
    if (physical >= 0x1F801100u && physical < 0x1F801130u) return PSX_DEV_TIMERS;
    if (physical >= 0x1F801800u && physical < 0x1F801804u) return PSX_DEV_CDROM;
    if (physical >= 0x1F801810u && physical < 0x1F801818u) return PSX_DEV_GPU;
    if (physical >= 0x1F801820u && physical < 0x1F801828u) return PSX_DEV_MDEC;
    if (physical >= 0x1F801C00u && physical < 0x1F802000u) return PSX_DEV_SPU;
    return 0;
}

static const char *first_disabled_name(uint32_t bits) {
    for (size_t i = 0; i < sizeof dev_names / sizeof dev_names[0]; i++)
        if (bits & dev_names[i].bit) return dev_names[i].name;
    return "io";
}

void psx_devices_reset(void) {
    psx_events_reset();
    psx_i_stat = psx_i_mask = 0;
    psx_timers_reset();
    psx_gpu_reset();
    psx_dma_reset();
    psx_cdrom_reset();
    psx_mdec_reset();
    psx_spu_reset();
    psx_sio0_reset();
    psx_libetc_reset();
    psx_libpad_reset();
    psx_libcd_direct_reset();
    psx_libmcrd_reset();
    psx_libgpu_direct_reset();
    psx_libpress_reset();
    psx_libspu_reset();
}

static const io_register *find_register(uint32_t physical) {
    for (size_t i = 0; i < sizeof registers / sizeof registers[0]; i++)
        if (physical >= registers[i].start && physical < registers[i].end) return &registers[i];
    return NULL;
}

const char *psx_io_name(uint32_t physical) {
    const io_register *r = find_register(physical);
    return r ? r->name : NULL;
}

const char *psx_io_group(uint32_t physical) {
    const io_register *r = find_register(physical);
    return r ? r->group : "io";
}

/* Per-register counts for the report. */
typedef struct io_count {
    uint32_t physical;
    uint64_t reads, writes;
    uint32_t last_read, last_written;
    uint32_t first_pc;
} io_count;
static io_count counts[512];
static unsigned count_used;

static io_count *count_for(uint32_t physical, uint32_t pc) {
    for (unsigned i = 0; i < count_used; i++)
        if (counts[i].physical == physical) return &counts[i];
    if (count_used == sizeof counts / sizeof counts[0]) return NULL;
    io_count *n = &counts[count_used++];
    memset(n, 0, sizeof *n);
    n->physical = physical;
    n->first_pc = pc;
    return n;
}

void psx_memory_report(FILE *out) {
    if (disabled_devices) {
        fprintf(out, "disabled devices:");
        for (size_t i = 0; i < sizeof dev_names / sizeof dev_names[0]; i++)
            if (disabled_devices & dev_names[i].bit) fprintf(out, " %s", dev_names[i].name);
        fprintf(out, "\n");
    }
    fprintf(out, "register access, by address (reads/writes, first pc):\n");
    for (unsigned i = 0; i < count_used; i++) {
        for (unsigned j = i + 1; j < count_used; j++)
            if (counts[j].physical < counts[i].physical) { io_count t = counts[i]; counts[i] = counts[j]; counts[j] = t; }
    }
    for (unsigned i = 0; i < count_used; i++) {
        const io_count *n = &counts[i];
        const char *name = psx_io_name(n->physical);
        fprintf(out, "  %08x %-28s %-8s reads %8llu (last %08x)  writes %8llu (last %08x)  first at %08x\n",
                n->physical, name ? name : "?", psx_io_group(n->physical), (unsigned long long)n->reads, n->last_read,
                (unsigned long long)n->writes, n->last_written, n->first_pc);
    }
}

void psx_memory_reset(void) {
    memset(psx_ram, 0, sizeof psx_ram);
    memset(psx_scratchpad, 0, sizeof psx_scratchpad);
    memset(io_bytes, 0, sizeof io_bytes);
    psx_cache_isolated = 0;
    psx_cache_control = 0;
    count_used = 0;
}

static uint32_t read_bytes(const uint8_t *p, int size) {
    uint32_t v = 0;
    memcpy(&v, p, (size_t)size);
    return v;
}

static void write_bytes(uint8_t *p, uint32_t value, int size) { memcpy(p, &value, (size_t)size); }

/* ---- waits on registers ------------------------------------------------------------------------ */
unsigned psx_waits_allowed;
uint64_t psx_poll_threshold = 2000000;
static struct { uint32_t pc, physical, value; } poll_set[8];
static unsigned poll_used;
static uint64_t poll_reads, poll_generation_seen;
static unsigned waits_seen;

static uint64_t io_progress;   /* bumped by writes; reads alone are not progress */

void psx_io_read_seen(uint32_t physical, uint32_t value, int size, uint32_t pc) {
    (void)size;
    if (poll_generation_seen != io_progress) {
        poll_generation_seen = io_progress;
        poll_used = 0;
        poll_reads = 0;
    }
    unsigned i;
    for (i = 0; i < poll_used; i++)
        if (poll_set[i].pc == pc && poll_set[i].physical == physical && poll_set[i].value == value) break;
    if (i == poll_used) {
        if (poll_used == sizeof poll_set / sizeof poll_set[0]) { poll_used = 0; poll_reads = 0; }
        poll_set[poll_used].pc = pc;
        poll_set[poll_used].physical = physical;
        poll_set[poll_used].value = value;
        poll_used++;
        return;
    }
    if (++poll_reads < psx_poll_threshold) return;
    poll_reads = 0;
    char what[400];
    int n = 0;
    for (unsigned k = 0; k < poll_used && n < (int)sizeof what - 80; k++) {
        const char *name = psx_io_name(poll_set[k].physical);
        n += snprintf(what + n, sizeof what - (size_t)n, "%s%s %s=%08x at %08x", k ? "; " : "",
                      psx_io_group(poll_set[k].physical), name ? name : "?", poll_set[k].value, poll_set[k].pc);
    }
    waits_seen++;
    psx_trace_event(pc, "WAIT %u: %llu identical reads: %s", waits_seen, (unsigned long long)psx_poll_threshold, what);
    if (waits_seen > psx_waits_allowed)
        psx_stop(PSX_STOP_WAIT, pc, "%s (function %08x)", what, psx_function_owner(pc));
}

/* ---- the slow paths ---------------------------------------------------------------------------- */
static const char *size_name(int size) { return size == 4 ? "32" : size == 2 ? "16" : "8"; }

uint32_t psx_read_slow(psx_cpu *c, uint32_t address, int size, uint32_t pc) {
    c->pc = pc;
    if (c->cycles >= psx_next_event) psx_events(c, pc);
    uint32_t physical = address & 0x1FFFFFFFu;
    if (address & (uint32_t)(size - 1))
        psx_stop(PSX_STOP_ERROR, pc, "misaligned %s-bit read at %08x", size_name(size), address);
    if (physical < 0x00800000u) {
        uint32_t offset = physical & psx_ram_mask;
        uint32_t value = read_bytes(psx_ram + offset, size);
        if (offset < 0xE000u || offset >= 0xF000u)
            psx_trace_event(pc, "kernel read%s [%08x] -> %08x", size_name(size), address, value);
        return value;
    }
    if (physical >= 0x1F800000u && physical < 0x1F800400u && address < 0xA0000000u)
        return read_bytes(psx_scratchpad + (physical & 0x3FF), size);
    if (physical >= 0x1F801000u && physical < 0x1F803000u) {
        const io_register *r = find_register(physical);
        uint32_t hit = device_mask_for(physical) & disabled_devices;
        if (hit)
            psx_stop(PSX_STOP_ERROR, pc, "disabled device %s: %s-bit read of %s [%08x] (function %08x)",
                     first_disabled_name(hit), size_name(size), r ? r->name : "?", physical, psx_function_owner(pc));
        const psx_device *d = psx_device_at(physical);
        uint32_t value;
        c->cycles += 2;
        if (d) value = d->read(c, physical, size) & (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu);
        else value = (r && r->kind == STORE) || !r ? read_bytes(io_bytes + (physical - 0x1F801000u), size) : 0;
        io_count *n = count_for(physical, pc);
        if (n) { n->reads++; n->last_read = value; }
        psx_trace_read_event(pc, "read%s  %-8s %-26s [%08x] -> %08x", size_name(size), r ? r->group : "io",
                             r ? r->name : "?", physical, value);
        psx_io_read_seen(physical, value, size, pc);
        return value;
    }
    if (address == 0xFFFE0130u) return psx_cache_control;
    if (psx_ext_bus_read) {
        uint32_t value = 0;
        if (psx_ext_bus_read(physical, size, &value))
            return value & (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu);
    }
    if (physical >= 0x1F000000u && physical < 0x1F800000u) {
        psx_trace_event(pc, "read%s  expansion 1 [%08x] -> ffffffff (nothing there)", size_name(size), physical);
        return size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu;
    }
    if (physical >= 0x1FC00000u && physical < 0x1FC80000u) {
        psx_trace_event(pc, "read%s  BIOS ROM [%08x] -> 0 (no BIOS image: the BIOS is answered natively)",
                        size_name(size), physical);
        return 0;
    }
    psx_stop(PSX_STOP_ERROR, pc, "%s-bit read from %08x, where nothing is mapped", size_name(size), address);
}

void psx_write_slow(psx_cpu *c, uint32_t address, uint32_t value, int size, uint32_t pc) {
    c->pc = pc;
    if (c->cycles >= psx_next_event) psx_events(c, pc);
    uint32_t physical = address & 0x1FFFFFFFu;
    if (address & (uint32_t)(size - 1))
        psx_stop(PSX_STOP_ERROR, pc, "misaligned %s-bit write at %08x", size_name(size), address);
    if (address == 0xFFFE0130u) {
        psx_cache_control = value;
        psx_trace_event(pc, "write%s cache control [fffe0130] <- %08x", size_name(size), value);
        return;
    }
    if (psx_cache_isolated) {
        psx_trace_event(pc, "write%s [%08x] <- %08x while the cache is isolated (goes to the cache)", size_name(size),
                        address, value);
        return;
    }
    if (physical < 0x00800000u) {
        uint32_t offset = physical & psx_ram_mask;
        write_bytes(psx_ram + offset, value, size);
        if (offset < PSX_KERNEL_END && (offset < 0xE000u || offset >= 0xF000u))
            psx_trace_event(pc, "kernel write%s [%08x] <- %08x", size_name(size), address, value);
        return;
    }
    if (physical >= 0x1F800000u && physical < 0x1F800400u && address < 0xA0000000u) {
        write_bytes(psx_scratchpad + (physical & 0x3FF), value, size);
        return;
    }
    if (physical >= 0x1F801000u && physical < 0x1F803000u) {
        const io_register *r = find_register(physical);
        uint32_t hit = device_mask_for(physical) & disabled_devices;
        if (hit)
            psx_stop(PSX_STOP_ERROR, pc, "disabled device %s: %s-bit write of %08x to %s [%08x] (function %08x)",
                     first_disabled_name(hit), size_name(size), value, r ? r->name : "?", physical,
                     psx_function_owner(pc));
        const psx_device *d = psx_device_at(physical);
        c->cycles += 2;
        write_bytes(io_bytes + (physical - 0x1F801000u), value, size);
        io_count *n = count_for(physical, pc);
        if (n) { n->writes++; n->last_written = value; }
        psx_trace_event(pc, "write%s %-8s %-26s [%08x] <- %08x", size_name(size), r ? r->group : "io",
                        r ? r->name : "?", physical, value);
        io_progress++;
        if (d) d->write(c, physical, value, size);
        return;
    }
    if (psx_ext_bus_write && psx_ext_bus_write(physical, value, size)) {
        io_progress++;
        return;
    }
    if (physical >= 0x1F000000u && physical < 0x1F800000u) {
        psx_trace_event(pc, "write%s expansion 1 [%08x] <- %08x (nothing there)", size_name(size), physical, value);
        return;
    }
    psx_stop(PSX_STOP_ERROR, pc, "%s-bit write of %08x to %08x, where nothing is mapped", size_name(size), value, address);
}

/* ---- guest memory for the BIOS and native code ---------------------------------------------- */
static uint8_t *guest_pointer(uint32_t address, uint32_t size) {
    uint32_t physical = address & 0x1FFFFFFFu;
    if (physical < 0x00800000u) {
        uint32_t offset = physical & psx_ram_mask;
        if (offset + size <= psx_ram_size()) return psx_ram + offset;
    }
    if (physical >= 0x1F800000u && physical + size <= 0x1F800400u) return psx_scratchpad + (physical & 0x3FF);
    return NULL;
}

void psx_guest_read(uint32_t address, void *out, uint32_t size) {
    uint8_t *p = guest_pointer(address, size);
    if (p) { memcpy(out, p, size); return; }
    if (psx_ext_bus_read) {
        uint32_t physical = address & 0x1FFFFFFFu;
        uint8_t *dst = (uint8_t *)out;
        uint32_t i = 0;
        for (; i < size; i++) {
            uint32_t v = 0;
            if (!psx_ext_bus_read(physical + i, 1, &v)) break;
            dst[i] = (uint8_t)v;
        }
        if (i == size) return;
    }
    psx_stop(PSX_STOP_ERROR, address, "BIOS read of %u bytes at %08x, outside RAM", size, address);
}

void psx_guest_write(uint32_t address, const void *data, uint32_t size) {
    uint8_t *p = guest_pointer(address, size);
    if (!p) psx_stop(PSX_STOP_ERROR, address, "BIOS write of %u bytes at %08x, outside RAM", size, address);
    memcpy(p, data, size);
}

uint32_t psx_guest_strlen(uint32_t address) {
    uint32_t n = 0;
    for (;;) {
        uint8_t *p = guest_pointer(address + n, 1);
        if (!p || !*p) return n;
        n++;
    }
}

void psx_guest_string(uint32_t address, char *out, size_t size) {
    size_t n = 0;
    while (n + 1 < size) {
        uint8_t *p = guest_pointer(address + (uint32_t)n, 1);
        if (!p || !*p) break;
        out[n++] = (char)*p;
    }
    out[n] = 0;
}
