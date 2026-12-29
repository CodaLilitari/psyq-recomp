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
    PSX_EVENT_VBLANK, PSX_EVENT_TIMER0, PSX_EVENT_TIMER1, PSX_EVENT_TIMER2, PSX_EVENT_CDROM, PSX_EVENT_SIO0,
    PSX_EVENT_SPU, PSX_EVENT_LIBCD, PSX_EVENT_CHECK, PSX_EVENT_COUNT
} psx_event_id;

void psx_schedule(psx_event_id id, uint64_t when);     /* UINT64_MAX cancels */
uint64_t psx_scheduled(psx_event_id id);
void psx_events_reset(void);
extern uint64_t psx_frames;                            /* vblanks so far */
extern uint64_t psx_frame_budget;                      /* stop after this many frames; 0 = none */
extern void (*psx_frame_hook)(uint64_t frame);         /* called at each vblank: host input goes in here */
extern void (*psx_game_frame_hook)(psx_cpu *c, uint64_t frame); /* optional game-level per-vblank hook */

/* ---- GTE widescreen projection & 3D activity counter (gte.c) ------------------------------------ */
void psx_gte_set_widescreen(int num, int den);         /* X projection scale around OFX (1/1=off, 3/4=16:9) */
void psx_gte_get_widescreen(int *out_num, int *out_den);
int psx_gte_widescreen_enabled(void);                  /* 1 when num != den */
uint64_t psx_gte_rtps_count(void);                     /* monotonic RTPS/RTPT count for 2D-vs-3D detection */

/* ---- host mouse input (time.c, fed by play.c or tests on guest thread) ------------------------- */
enum {
    PSX_MOUSE_LEFT   = 1u << 0,
    PSX_MOUSE_RIGHT  = 1u << 1,
    PSX_MOUSE_MIDDLE = 1u << 2,
};
typedef struct psx_mouse_delta {
    float dx, dy;          /* accumulated relative motion (pixels) since last consume */
    float wheel_y;         /* accumulated vertical wheel scroll since last consume */
    uint32_t buttons;      /* PSX_MOUSE_* bitmask */
    int captured;          /* 1 when relative mouse capture is active */
} psx_mouse_delta;
extern int psx_mouse_game_handled;                     /* game sets 1 when its own aiming hook consumes mouse */
void psx_mouse_set_config(int enabled, float sens, int invert_y);
int psx_mouse_is_enabled(void);
float psx_mouse_sensitivity(void);
int psx_mouse_invert_y(void);
void psx_mouse_push(float dx, float dy, float wheel_y, uint32_t buttons, int captured);
void psx_mouse_consume(psx_mouse_delta *out);
void psx_mouse_reset_deltas(void);

/* ---- interrupt controller (psx-spx, "Interrupts") ---------------------------------------------- */
enum { IRQ_VBLANK = 0, IRQ_GPU = 1, IRQ_CDROM = 2, IRQ_DMA = 3, IRQ_TIMER0 = 4, IRQ_TIMER1 = 5,
       IRQ_TIMER2 = 6, IRQ_SIO0 = 7, IRQ_SIO1 = 8, IRQ_SPU = 9, IRQ_PIO = 10 };
extern uint32_t psx_i_stat, psx_i_mask;
void psx_irq_raise(unsigned bit);
void psx_irq_check(psx_cpu *c, uint32_t pc);           /* take the interrupt now if SR allows it */
void psx_irq_set_mask(uint32_t mask);                  /* I_MASK, set by native code */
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

/* Optional external bus hooks for non-retail hardware (e.g. arcade board MMIO/ROM at 0x1F000000..0x1FFFFFFF).
 * Default NULL; invoked after RAM, scratchpad, 0xFFFE0130, and 0x1F801000..0x1F802FFF. Return 1 if handled. */
typedef int (*psx_ext_bus_read_fn)(uint32_t physical, int size, uint32_t *out);
typedef int (*psx_ext_bus_write_fn)(uint32_t physical, uint32_t value, int size);
extern psx_ext_bus_read_fn psx_ext_bus_read;
extern psx_ext_bus_write_fn psx_ext_bus_write;

/* Device-model shutoff gate (AGENTS.md: a library replacement is finished when its
 * device model can be switched off). Any guest read or write to a disabled device's
 * registers (or its dedicated DMA channel) stops the run with PSX_STOP_ERROR. */
typedef enum {
    PSX_DEV_SIO0   = 1u << 0,   /* 1F801040..1F80104F (controller and card port) */
    PSX_DEV_IRQ    = 1u << 1,   /* 1F801070..1F801077 */
    PSX_DEV_DMA    = 1u << 2,   /* all DMA registers 1F801080..1F8010FF */
    PSX_DEV_TIMERS = 1u << 3,   /* 1F801100..1F80112F */
    PSX_DEV_CDROM  = 1u << 4,   /* 1F801800..1F801803 and DMA3 (CD-ROM) */
    PSX_DEV_GPU    = 1u << 5,   /* 1F801810..1F801817 and DMA2 (GPU) / DMA6 (OTC) */
    PSX_DEV_MDEC   = 1u << 6,   /* 1F801820..1F801827 and DMA0/DMA1 (MDEC) */
    PSX_DEV_SPU    = 1u << 7,   /* 1F801C00..1F801FFF and DMA4 (SPU) */
} psx_dev_mask;

void psx_device_disable(uint32_t mask);
void psx_device_enable(uint32_t mask);
uint32_t psx_device_disabled_mask(void);
int psx_device_parse_mask(const char *spec, uint32_t *out_mask);

uint32_t psx_irq_read(psx_cpu *c, uint32_t physical, int size);
void psx_irq_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
uint32_t psx_timers_read(psx_cpu *c, uint32_t physical, int size);
void psx_timers_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_timers_reset(void);
void psx_timers_event(psx_cpu *c, int timer, uint64_t now);
void psx_timers_vblank(psx_cpu *c, uint64_t now);
/* The root counters as the BIOS's functions use them (0-2 the timers, 3 the vblank; psx-spx). */
int psx_rcnt_init(psx_cpu *c, unsigned n, uint32_t reload, uint32_t mode);   /* mode: the register's value */
uint32_t psx_rcnt_get(psx_cpu *c, unsigned n);
int psx_rcnt_restart(psx_cpu *c, unsigned n);
int psx_rcnt_enable(unsigned n);
int psx_rcnt_disable(unsigned n);
uint32_t psx_gpu_read(psx_cpu *c, uint32_t physical, int size);
void psx_gpu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_gpu_reset(void);
void psx_gpu_vblank_event(psx_cpu *c, uint64_t now);
void psx_gpu_gp0(uint32_t word);                       /* a word sent to GP0 by the CPU or by DMA */
void psx_gpu_gp0_from(uint32_t address, uint32_t word);/* the same, read from a packet at this guest address */
void psx_gpu_gp1(uint32_t word);                       /* direct GP1 control command (bypasses MMIO) */
uint32_t psx_gpu_stat(uint64_t now);                   /* direct GPUSTAT query (bypasses MMIO) */
uint32_t psx_gpu_read_word(void);                      /* direct VRAM readback word (StoreImage) */
void psx_gpu_direct_otag(uint32_t addr);               /* a linked list to draw (bypasses DMA2), walked when: */
void psx_gpu_finish_list(void);                        /* the GPU is next used, the list may change or a frame ends */
void psx_gpu_direct_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb);   /* any rectangle */
void psx_gpu_direct_otc_clear(uint32_t addr, uint32_t count);  /* direct reverse OTC clear (bypasses DMA6) */
void psx_libgpu_direct_reset(void);
uint32_t psx_gpu_hres_dots(void);
uint32_t psx_gpu_display_control(unsigned op);         /* GP1(05h), (06h) or (07h) as last written: start, x and y range */
void psx_gpu_report(FILE *out);
void psx_gpu_write_frame(FILE *out);                   /* the display area, as a binary PPM */
void psx_gpu_set_vram_2mb(int enabled);                /* CXD8654Q 1024x1024 2 MB VRAM (default 0 = 1 MB) */
int psx_gpu_vram_2mb(void);
size_t psx_gpu_vram_bytes(void);                       /* 1 MB default, 2 MB when vram_2mb is active */
void psx_gpu_load_vram(const uint16_t *src);           /* load raw 1 MB (or 2 MB) VRAM snapshot */
void psx_gpu_save_vram(uint16_t *dst);                 /* save raw 1 MB (or 2 MB) VRAM snapshot */
uint16_t psx_gpu_peek_vram(uint32_t x, uint32_t y);    /* guest thread, wrapped word coordinates, no GP0 side effects */
uint64_t psx_gpu_vram_hash(void);                      /* deterministic 64-bit FNV-1a hash of VRAM + GPU state */
void psx_gpu_read_display(uint32_t *rgba, uint32_t *width, uint32_t *height);
    /* the display area as 0xFFBBGGRR pixels, row by row; rgba must hold 1024*512 pixels */

/* Optional hardware renderer hook (gpu_hw.c). NULL keeps the deterministic CPU VRAM renderer. */
typedef struct psx_gpu_hw_vtx {
    float x, y;          /* VRAM coordinates [0..1024, 0..512] */
    float u, v;          /* texel coordinates */
    uint8_t r, g, b, a;  /* vertex colour (0..255); a unused */
} psx_gpu_hw_vtx;

typedef struct psx_gpu_hw_draw_state {
    int16_t clip_x1, clip_y1, clip_x2, clip_y2;
    uint32_t tpage;      /* GP0(E1h) or polygon tpage */
    uint32_t clut;       /* CLUT word */
    uint32_t texwin;     /* GP0(E2h) */
    uint8_t textured;    /* 1 = textured */
    uint8_t raw;         /* 1 = raw texture (no vertex colour modulation) */
    uint8_t abe;         /* 1 = semi-transparency enabled */
    uint8_t dither;      /* 1 = dithering enabled */
    uint8_t mask_set;    /* GP0(E6h) bit 0 */
    uint8_t mask_check;  /* GP0(E6h) bit 1 */
    uint8_t is_rect;     /* 1 = rectangle/sprite */
    uint8_t is_line;     /* 1 = half of a line, drawn as a narrow rectangle */
    uint8_t is_half;     /* 1 = half of a polygon with four corners */
    uint32_t packet;     /* guest address of the command's first word; 0 if it was not read from memory */
    int16_t origin_x, origin_y;   /* the drawing offset, GP0(E5h) */
} psx_gpu_hw_draw_state;

typedef struct psx_gpu_hw_display_info {
    uint32_t x, y, w, h;
    uint32_t lines;      /* what fills a television's height: 240 or 256, twice that interlaced */
    uint8_t rgb24;
    uint8_t disabled;
} psx_gpu_hw_display_info;

typedef struct psx_gpu_hw_sink {
    void (*on_reset)(void);
    void (*on_vram_upload)(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint16_t *vram);
    void (*on_vram_fill)(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                         uint8_t r, uint8_t g, uint8_t b, uint16_t hw);
    void (*on_vram_copy)(uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
                         uint8_t mask_set, uint8_t mask_check, const uint16_t *vram);
    void (*on_tri)(const psx_gpu_hw_vtx v[3], const psx_gpu_hw_draw_state *st);
    /* Update texture/CLUT source words without painting over HD geometry. Optional. */
    void (*on_raw_upload)(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint16_t *vram);
    void (*on_keep)(uint32_t x, uint32_t y, uint32_t w, uint32_t h);     /* psx_render_keep. Optional. */
} psx_gpu_hw_sink;

extern const psx_gpu_hw_sink *psx_gpu_hw;
void psx_gpu_flush_draws(void);  /* guest thread only, before handing off a recorded frame */
void psx_gpu_get_display_info(psx_gpu_hw_display_info *out);
float psx_gpu_display_shape(const psx_gpu_hw_display_info *d);   /* width / height as a television shows it */
uint32_t psx_dma_read(psx_cpu *c, uint32_t physical, int size);
void psx_dma_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_dma_reset(void);
uint32_t psx_cdrom_read(psx_cpu *c, uint32_t physical, int size);
void psx_cdrom_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_cdrom_reset(void);
void psx_cdrom_event(psx_cpu *c, uint64_t now);
int psx_cdrom_open(const char *path);                  /* a raw 2352-byte-sector .bin; 0 on success */
int psx_cdrom_reopen(void);                            /* the same image again, in a forked copy of the process */
uint32_t psx_cdrom_dma_read(uint8_t *out, uint32_t bytes);   /* DMA3: the data FIFO into RAM */
void psx_cdrom_report(FILE *out);

/* Host-side raw disc access for direct-disc libcd (no CD-ROM hardware registers or DMA3). */
typedef int (*psx_disc_sector_hook)(uint32_t lba, uint8_t out[2352]);
void psx_disc_set_sector_hook(psx_disc_sector_hook hook);
int psx_disc_read_sector(uint32_t lba, uint8_t out[2352]);
uint32_t psx_disc_sector_count(void);
void psx_disc_decode_xa_sector(const uint8_t raw[2352]);
void psx_disc_note_xa_sector(void);
void psx_disc_reset_xa(void);

/* Native direct-disc libcd lifecycle hooks (libcd_direct.c). */
void psx_libcd_direct_reset(void);
void psx_libcd_direct_event(psx_cpu *c, uint64_t when);
void psx_libcd_direct_set_instant(int on);
uint32_t psx_spu_read(psx_cpu *c, uint32_t physical, int size);
void psx_spu_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_spu_reset(void);
void psx_spu_dma_write(const uint8_t *data, uint32_t bytes);  /* DMA4 into sound RAM */
void psx_spu_dma_read(uint8_t *out, uint32_t bytes);
void psx_spu_event(psx_cpu *c, uint64_t when);
void psx_spu_cd_samples(const int16_t *stereo, unsigned pairs, unsigned rate);   /* XA from the CD model */
void psx_spu_enable_cd_audio(void);                                              /* direct-disc CdInit hook */
uint16_t psx_spu_direct_read_reg(uint32_t offset);                               /* direct libspu reg read (no MMIO) */
void psx_spu_direct_write_reg(uint32_t offset, uint16_t value);                  /* direct libspu reg write (no MMIO) */
void psx_spu_direct_write_ram(uint32_t addr, const uint8_t *src, uint32_t bytes);/* direct SPU RAM write (no DMA4) */
void psx_spu_direct_read_ram(uint32_t addr, uint8_t *dst, uint32_t bytes);       /* direct SPU RAM read (no DMA4) */
void psx_spu_direct_clear_ram(uint32_t addr, uint32_t bytes);                    /* direct SPU RAM zero fill */
void psx_spu_note_write_done(uint32_t addr, uint32_t bytes);                     /* notify audio-pack of SpuWrite */
void psx_libspu_reset(void);
void psx_spu_report(FILE *out);
extern void (*psx_spu_sink)(const int16_t *stereo, unsigned pairs);             /* 44.1 kHz output, if set */
uint32_t psx_mdec_read(psx_cpu *c, uint32_t physical, int size);
void psx_mdec_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_mdec_reset(void);
void psx_mdec_word_in(uint32_t word);                  /* a word for MDEC0, from the CPU or DMA0 */
uint32_t psx_mdec_word_out(void);                      /* a decoded word, for DMA1 */
void psx_mdec_direct_reset(int tables_too);            /* direct libpress reset (bypasses MDEC1 MMIO) */
size_t psx_mdec_out_available(void);                   /* decoded words currently queued in output FIFO */
void psx_libpress_reset(void);
void psx_mdec_report(FILE *out);

/* ---- the controller and memory card port (psx-spx, "Controllers and Memory Cards") ------------- */
enum {   /* a standard pad's buttons, in the order it sends them (psx-spx); bits 1 and 2 only in analog mode */
    PSX_PAD_SELECT = 1u << 0, PSX_PAD_L3 = 1u << 1, PSX_PAD_R3 = 1u << 2, PSX_PAD_START = 1u << 3,
    PSX_PAD_UP = 1u << 4, PSX_PAD_RIGHT = 1u << 5, PSX_PAD_DOWN = 1u << 6, PSX_PAD_LEFT = 1u << 7,
    PSX_PAD_L2 = 1u << 8, PSX_PAD_R2 = 1u << 9, PSX_PAD_L1 = 1u << 10, PSX_PAD_R1 = 1u << 11,
    PSX_PAD_TRIANGLE = 1u << 12, PSX_PAD_CIRCLE = 1u << 13, PSX_PAD_CROSS = 1u << 14, PSX_PAD_SQUARE = 1u << 15,
};
extern uint16_t psx_pad_buttons[2];                    /* held now, 1 = pressed; slot 1 has an analog pad */
extern uint8_t psx_pad_sticks[4];                      /* slot 1 sticks: RX, RY, LX, LY (0x80 centred) */
extern uint8_t psx_pad_sticks_p2[4];                   /* slot 2 sticks: RX, RY, LX, LY (0x80 centred) */
extern int psx_pad_connected[2];                       /* 1 = controller plugged into slot 0/1 (default {1, 0}) */
uint32_t psx_sio0_read(psx_cpu *c, uint32_t physical, int size);
void psx_sio0_write(psx_cpu *c, uint32_t physical, uint32_t value, int size);
void psx_sio0_reset(void);
void psx_sio0_event(psx_cpu *c, uint64_t now);
void psx_sio0_report(FILE *out);

/* ---- native libpad lifecycle hooks (libpad.c; replaces SIO0 pad traffic) ---------------------- */
void psx_libpad_reset(void);
void psx_libpad_vblank(void);
/* For a game that knows the analog pad and leaves it to the player to switch it on: a host's gamepad has no ANALOG
 * button to do that with. To be called by psx_game_init. A game that sets the mode itself still does. */
void psx_libpad_begin_analog(int analog);
void psx_libpad_motors(int slot, uint8_t motors[2]);   /* what the game wants now: the small one, on or off, and the large one */
void psx_libpad_report(FILE *out);

/* ---- memory cards (card.c; the BIOS file layer in bios.c works through here) -------------------- */
int psx_card_open(unsigned slot, const char *path);    /* load a 128 KB image, or create one formatted */
int psx_card_present(unsigned slot);
int psx_card_formatted(unsigned slot);
void psx_card_format(unsigned slot);
void psx_card_sector_read(unsigned slot, unsigned sector, uint8_t dst[128]);    /* direct, no replacement */
void psx_card_sector_write(unsigned slot, unsigned sector, const uint8_t src[128]);
typedef struct {
    int index;                 /* directory frame (and first block) number, 1..15 */
    int deleted;
    uint32_t size;
    char name[21];
    int blocks[15], count;     /* the file's block chain */
} psx_card_entry;
int psx_card_scan(unsigned slot, const char *pattern, int start, int deleted, psx_card_entry *out);
int psx_card_lookup(unsigned slot, const char *name, psx_card_entry *out);   /* a file that exists */
int psx_card_create(unsigned slot, const char *name, unsigned blocks);   /* 0, or a file error number */
int psx_card_delete(unsigned slot, const char *name);
int psx_card_undelete(unsigned slot, const char *name);
int psx_card_rename(unsigned slot, const char *from, const char *to);
uint32_t psx_card_file_read(unsigned slot, const psx_card_entry *file, uint32_t pos, uint8_t *dst, uint32_t length);
uint32_t psx_card_file_write(unsigned slot, const psx_card_entry *file, uint32_t pos, const uint8_t *src, uint32_t length);
void psx_card_report(FILE *out);
void psx_libmcrd_reset(void);

/* ---- the BIOS's exception handling ---------------------------------------------------------- */
enum { PSX_EXCEPTION_STACK = 0x8000EFF0u };            /* the kernel's own stack, for handlers and callbacks */
void psx_bios_interrupt(psx_cpu *c, uint32_t pc);      /* an interrupt, as the BIOS handles it */
int psx_bios_in_exception(void);
uint32_t psx_bios_random(void);                       /* what the next random number is made of */
int psx_bios_event_open(uint32_t cls);                 /* has the game opened an event of this class? */

/* ---- native libetc (libetc.c): the game's callbacks, once ResetCallback has run natively -------- */
void psx_libetc_reset(void);
int psx_libetc_interrupt(psx_cpu *c, uint32_t pc, uint32_t pending);   /* 0: no native callbacks here */
extern int psx_libetc_in_callback;                     /* what CheckCallback answers */
/* A native library has finished something: run the game's callback as that interrupt would have, once
 * interrupts are allowed. The callback gets a0 and, if there is one, a pointer to the 8-byte result.
 * While the game's libetc is still the recompiled one, it runs at once instead. */
void psx_libetc_deliver(psx_cpu *c, uint32_t pc, unsigned interrupt, uint32_t function, uint32_t a0, const uint8_t *result);

#endif
