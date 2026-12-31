/* What a game's own code is written with once it is in C (docs/port.md).
 *
 * The C works on the game's data where the game keeps it, in the console's memory, so that C and recompiled code can call
 * each other. There an address is a number: a `ref`. AT makes a pointer of it, ADDRESS a number of the pointer.
 *
 *     struct process *next = AT(struct process, g_running->next);
 *     if (next) next->state = 0;
 *     g_first = ADDRESS(next);
 *
 * Names like g_running stand for the game's data at their place in memory (DATA in the port's headers). A function that
 * has a prototype there is called like any other in C, whether it is in C already or not.
 */
#ifndef PORT_H
#define PORT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "psx.h"

typedef uint32_t ref;                       /* an address in the game's memory, 0 for none */
#define REF(type) ref                       /* the same, and says what is there */
#define DATA(address, declaration)          /* a name for data of the game: read by tools/port/glue.py */
#define HOST(address, name)                 /* a function of a library that C has itself: read there too */
#define GONE(address, why)                  /* a function of the game that has nothing left to do in C: read there too */
#define CHECK_WITH(function, ...)           /* what to set for a part no recorded run goes through: "character->mode=2", ... */
#define CHECK_ONLY_WITH(function, ...)      /* the same for one that makes no sense without: it is compared in such states alone */
#define CHECK_CAPTURED(function, why)       /* it is only compared on captured calls and what is made from them, not on others' */

/* A structure of the game of which not every part is known yet. Each field says where it is, so they can come in one by
 * one and in any order; that they are there is checked as the port is compiled.
 *
 *     struct process {
 *         union {
 *             SIZE(0x54)
 *             FIELD(0x00, REF(struct process) next)
 *             FIELD(0x0C, int32_t sleeps)                 // frames until it goes on
 *         };
 *     };
 */
#define SIZE(bytes) uint8_t all_bytes[bytes];
#define FIELD(offset, ...) struct { uint8_t before_##offset[offset]; __VA_ARGS__; };

extern psx_cpu *port_cpu;                   /* the registers, for what is not in C yet: a game sets it in psx_game_init */

/* Use the same mirror as translated loads and stores. A game may enable
 * the upper 2 MiB at run time for additional data. A scratchpad
 * address is never a mirror of main RAM. Unlike AT, port_ram treats
 * address zero as physical memory, usable by the game's low-level C. */
static inline void *port_ram(uint32_t address) {
    if ((address & 0x1FFFFC00u) == 0x1F800000u) return psx_scratchpad + (address & 0x3FFu);
    return psx_ram + (address & psx_ram_mask);
}

static inline void *port_at(ref address) { return address ? port_ram(address) : NULL; }
#define AT(type, address) ((type *)port_at(address))

static inline ref port_address(const void *pointer) {
    uintptr_t ram = (uintptr_t)pointer - (uintptr_t)psx_ram;
    uintptr_t scratch = (uintptr_t)pointer - (uintptr_t)psx_scratchpad;
    if (ram <= psx_ram_mask) return 0x80000000u + (uint32_t)ram;
    if (scratch < PSX_SCRATCH_SIZE) return 0x1F800000u + (uint32_t)scratch;
    return 0;
}
#define ADDRESS(pointer) port_address(pointer)      /* ADDRESS_g_running is that of a name, as a constant */

/* One of the game's functions as its data holds it, for a process to start in or a method to call */
#define FUNCTION(name) FUNCTION_##name

/* Calls what an address leads to. Arguments are numbers of 32 bits, so a pointer goes in as ADDRESS(p). */
uint32_t port_call(ref function, unsigned count, const uint32_t *arguments);
#define CALL(function, ...) port_call((function), sizeof((const uint32_t[]){0, __VA_ARGS__}) / 4 - 1, \
                                      (const uint32_t[]){0, __VA_ARGS__} + 1)

/* The same for a function that takes pointers, as one calls `name`, whose prototype it shares. Then a pointer may lead to a
 * variable of the C as well, which an address never does: CALL_AS(move_fits, row->fits, character, &copy) */
#define CALL_AS(name, ...) port_as_##name(__VA_ARGS__)

/* Room for something that the game has to reach by its address, such as a text that is drawn while its writer sleeps: on the
 * game's stack, until port_room_end.
 *
 *     struct port_room room = port_room_begin();
 *     char *text = port_room_for(&room, 64);
 */
struct port_room { uint32_t stack; };
struct port_room port_room_begin(void);
void *port_room_for(struct port_room *room, uint32_t bytes);
void port_room_end(const struct port_room *room);

/* The game gives out a piece of memory. Whoever gets it finds 0 in it. On the console he found what somebody else had left there,
 * often a stack, which C does not have there. So what a game forgets to set is at least the same every time. */
void port_fresh(void *memory, uint32_t bytes);

/* What stands for something that the original forgets to set, where C has a better answer than 0. When whole runs are compared, the
 * original finds 0 in such a place, so there it is 0 in C, too (docs/port.md). */
#ifdef PSX_FREE
#define UNSET(better) 0
#else
#define UNSET(better) (better)
#endif

/* How often a loop asks a native function for something before it gives up. A call takes 200 cycles here (port.c), often far more
 * than on the console, so the original's number would take too long. Where the two are compared, both ask alike. */
#if defined PSX_FREE || defined SPY_REPLAY
#define TRIES(original, better) (original)
#else
#define TRIES(original, better) (better)
#endif

/* The game has just put the overlay of that name in its place. Where nothing is recompiled there is no other way to tell which of
 * those that share a place is there. */
void port_overlay_loaded(const char *name);

/* In a loop that only waits for something that an interrupt or a callback changes: lets time go on until there is one. */
void port_wait(void);

/* ---- the GTE, the console's unit for points and vectors ------------------------------------------------------ */
enum { GTE_VXY0, GTE_VZ0, GTE_VXY1, GTE_VZ1, GTE_VXY2, GTE_VZ2, GTE_RGBC, GTE_OTZ, GTE_IR0, GTE_IR1, GTE_IR2, GTE_IR3,
       GTE_SXY0, GTE_SXY1, GTE_SXY2, GTE_SXYP, GTE_SZ0, GTE_SZ1, GTE_SZ2, GTE_SZ3, GTE_RGB0, GTE_RGB1, GTE_RGB2, GTE_RES1,
       GTE_MAC0, GTE_MAC1, GTE_MAC2, GTE_MAC3, GTE_IRGB, GTE_ORGB, GTE_LZCS, GTE_LZCR };
enum { GTE_RT11_12, GTE_RT13_21, GTE_RT22_23, GTE_RT31_32, GTE_RT33, GTE_TRX, GTE_TRY, GTE_TRZ, GTE_L11_12, GTE_L13_21,
       GTE_L22_23, GTE_L31_32, GTE_L33, GTE_RBK, GTE_GBK, GTE_BBK, GTE_LR1_2, GTE_LR3_G1, GTE_LG2_3, GTE_LB1_2, GTE_LB3,
       GTE_RFC, GTE_GFC, GTE_BFC, GTE_OFX, GTE_OFY, GTE_H, GTE_DQA, GTE_DQB, GTE_ZSF3, GTE_ZSF4, GTE_FLAG };

static inline void gte_set(int data, uint32_t value) { gte_write_data(port_cpu, data, value); }
static inline uint32_t gte_get(int data) { return gte_read_data(port_cpu, data); }
static inline void gte_set_control(int control, uint32_t value) { gte_write_ctrl(port_cpu, control, value); }
static inline uint32_t gte_get_control(int control) { return gte_read_ctrl(port_cpu, control); }
static inline void gte_do(uint32_t command) { gte_command(port_cpu, command, 0); }

/* Commands, numbered as in psx-spx, "GTE Command Summary". Those that have a version without the shift say so. */
enum {
    GTE_RTPS = 0x0180001, GTE_RTPT = 0x0280030, GTE_NCLIP = 0x1400006, GTE_AVSZ3 = 0x158002D, GTE_AVSZ4 = 0x168002E,
    GTE_OP = 0x178000C, GTE_OP_UNSHIFTED = 0x170000C, GTE_SQR = 0x0A80428, GTE_SQR_UNSHIFTED = 0x0A00428,
    GTE_GPF = 0x198003D, GTE_GPF_UNSHIFTED = 0x190003D, GTE_GPL = 0x1A8003E, GTE_GPL_UNSHIFTED = 0x1A0003E,
    GTE_DPCS = 0x0780010, GTE_DPCT = 0x0F8002A, GTE_INTPL = 0x0980011, GTE_DCPL = 0x0680029,
    GTE_NCDS = 0x0E80413, GTE_NCDT = 0x0F80416, GTE_NCCS = 0x108041B, GTE_NCCT = 0x118043F, GTE_NCS = 0x0C8041E,
    GTE_NCT = 0x0D80420, GTE_CC = 0x138041C, GTE_CDP = 0x1280414
};
/* MVMVA: matrix (0 rotation, 1 light, 2 color) times vector (0 to 2, or 3 for IR1 to IR3) plus translation (0 TR, 1 the
 * background color, 3 none); `shift` drops the 12 bits after the point, `clamp` keeps results from going below 0 */
#define GTE_MVMVA(shift, matrix, vector, translation, clamp) \
    (0x0400012u | (uint32_t)(shift) << 19 | (matrix) << 17 | (vector) << 15 | (translation) << 13 | (clamp) << 10)

/* ---- what a game's port can tell the comparison with the original, in port/allowed.c (docs/port.md) ------------------ */
#ifdef SPY_REPLAY
int port_visited(uint32_t pc);             /* was this block entered during this comparison? */
#endif
int port_may_differ(uint32_t address);      /* a word that C may leave as something else than the original does */
int port_never_changes(uint32_t address);   /* one that is always the same in the game, so that no trial changes it */
int port_is_stack(uint32_t address);        /* a place that is used as a stack besides the usual one */
int port_never_returns(uint32_t function);  /* one that ends the process that calls it. In the check its native calls return. */
/* How much of what an argument leads to a native function looks at, if its first argument decides that */
uint32_t port_looks_at(uint32_t function, unsigned argument, uint32_t first, uint32_t bytes);
/* Which of the first 64 bytes, a bit for each, it leaves alone, if something in them says so. `what` is what the argument leads to. */
uint64_t port_ignores(uint32_t function, unsigned argument, const void *what);

/* ---- for the glue (tools/port/glue.py) ---------------------------------------------------------------------------- */
typedef struct port_entry {
    uint32_t address;
    unsigned module;                        /* 0 for the main program, else the number of its overlay */
    const char *name;
    psx_func func;
} port_entry;
extern const port_entry port_entries[];
extern const unsigned port_entry_count;

enum { PORT_ARGUMENTS = 12 };
struct port_frame { uint32_t stack, bottom, values[PORT_ARGUMENTS]; };
void port_begin(struct port_frame *frame);
void port_argument(struct port_frame *frame, unsigned number, uint32_t value);
void port_pointer(struct port_frame *frame, unsigned number, const void *pointer, size_t size);
void port_string(struct port_frame *frame, unsigned number, const char *text);
void port_go(struct port_frame *frame, unsigned count);
void port_give_back(const struct port_frame *frame, unsigned number, void *pointer, size_t size);
void port_end(const struct port_frame *frame);
/* An argument after the fourth, which lies on the stack */
static inline uint32_t port_stacked(psx_cpu *c, unsigned number) { return psx_lw(c, c->r[29] + 4 * number, 0); }

#endif
