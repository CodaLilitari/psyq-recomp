/* psyq-recomp runtime: the baseline's device models and the virtual clock they run on.
 *
 * These models exist to be the reference library replacements are checked against (see
 * AGENTS.md): they go only as deep as a game needs to run. Everything is written from psx-spx.
 * Time is virtual: c->cycles is an estimate of the CPU cycles the recompiled code has run (one per
 * instruction, more for loads, stores, MULT, DIV and GTE commands), so a run is the same every time.
 * Device timings are approximate and deterministic.
 */
#ifndef PSX_DEVICES_H
#define PSX_DEVICES_H

#include "runtime.h"

/* NTSC video timing (psx-spx, "GPU Timings"): 263 lines of 3413 GPU clocks at 53.693175 MHz;
 * the CPU runs at 33.8688 MHz, so a line is about 2,153 CPU cycles and a frame 566,239. */
enum {
    PSX_CYCLES_PER_LINE = 2153,
    PSX_LINES_PER_FRAME = 263,
    PSX_VBLANK_FIRST_LINE = 240,           /* vblank interrupt at the start of line 240 */
    PSX_CYCLES_PER_FRAME = PSX_CYCLES_PER_LINE * PSX_LINES_PER_FRAME,
};

/* ---- the scheduler -------------------------------------------------------------------------- */
typedef enum {
    PSX_EVENT_VBLANK, PSX_EVENT_TIMER0, PSX_EVENT_TIMER1, PSX_EVENT_TIMER2, PSX_EVENT_CDROM,
    PSX_EVENT_CHECK, PSX_EVENT_COUNT
} psx_event_id;

void psx_schedule(psx_event_id id, uint64_t when);     /* UINT64_MAX cancels */
uint64_t psx_scheduled(psx_event_id id);
void psx_events_reset(void);
extern uint64_t psx_frames;                            /* vblanks so far */
extern uint64_t psx_frame_budget;                      /* stop after this many frames; 0 = none */

/* ---- interrupt controller (psx-spx, "Interrupts") ---------------------------------------------- */
enum { IRQ_VBLANK = 0, IRQ_GPU = 1, IRQ_CDROM = 2, IRQ_DMA = 3, IRQ_TIMER0 = 4, IRQ_TIMER1 = 5,
       IRQ_TIMER2 = 6, IRQ_SIO0 = 7, IRQ_SIO1 = 8, IRQ_SPU = 9, IRQ_PIO = 10 };
extern uint32_t psx_i_stat, psx_i_mask;
void psx_irq_raise(unsigned bit);
void psx_irq_check(psx_cpu *c, uint32_t pc);           /* take the interrupt now if SR allows it */
const char *psx_irq_name(unsigned bit);

/* ---- devices: register reads and writes (physical address, 1/2/4 bytes) ------------------------ */
typedef struct psx_device {
    uint32_t start, end;
    const char *group;
    uint32_t (*read)(psx_cpu *c, uint32_t physical, int size);
    void (*write)(psx_cpu *c, uint32_t physical, uint32_t value, int size);
} psx_device;
const psx_device *psx_device_at(uint32_t physical);
void psx_devices_reset(void);

uint32_t psx_irq_read(psx_cpu *c, uint32_t physical, int size);
void psx_irq_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
uint32_t psx_timers_read(psx_cpu *c, uint32_t physical, int size);
void psx_timers_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_timers_reset(void);
void psx_timers_event(psx_cpu *c, int timer, uint64_t now);
void psx_timers_vblank(psx_cpu *c, uint64_t now);
uint32_t psx_gpu_read(psx_cpu *c, uint32_t physical, int size);
void psx_gpu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_gpu_reset(void);
void psx_gpu_vblank_event(psx_cpu *c, uint64_t now);
void psx_gpu_gp0(uint32_t word);                       /* a word sent to GP0 by the CPU or by DMA */
uint32_t psx_gpu_hres_dots(void);
void psx_gpu_report(FILE *out);
uint32_t psx_dma_read(psx_cpu *c, uint32_t physical, int size);
void psx_dma_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_dma_reset(void);
uint32_t psx_cdrom_read(psx_cpu *c, uint32_t physical, int size);
void psx_cdrom_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_cdrom_reset(void);
void psx_cdrom_event(psx_cpu *c, uint64_t now);
int psx_cdrom_open(const char *path);                  /* a raw 2352-byte-sector .bin; 0 on success */
uint32_t psx_cdrom_dma_read(uint8_t *out, uint32_t bytes);   /* DMA3: the data FIFO into RAM */
void psx_cdrom_report(FILE *out);
uint32_t psx_spu_read(psx_cpu *c, uint32_t physical, int size);
void psx_spu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_spu_reset(void);
void psx_spu_dma_write(const uint8_t *data, uint32_t bytes);  /* DMA4 into sound RAM */
void psx_spu_dma_read(uint8_t *out, uint32_t bytes);

/* ---- the BIOS's exception handling ---------------------------------------------------------- */
void psx_bios_interrupt(psx_cpu *c, uint32_t pc);      /* an interrupt, as the BIOS handles it */
int psx_bios_in_exception(void);

#endif
