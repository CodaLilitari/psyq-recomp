/* Calls of a game's functions, captured from its recorded runs and played again (docs/port.md, "How a function is checked").
 *
 * A captured call holds all that the function got from outside: the registers as it began, every word of memory it read
 * before it had written it, and what each native function it called gave back. With that it can be run again anywhere, by
 * the recompiled code and by ours. A call is cut into stretches by the native functions in it, since memory may be
 * another one after each: some fill it, and at some the rest of the game goes on for a while.
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#ifndef PORT_SPY_H
#define PORT_SPY_H

#include "runtime.h"

enum {
    SPY_RAM_WORDS = 0x200000 / 4, SPY_PAD_WORDS = PSX_SCRATCH_SIZE / 4,          /* the scratchpad comes behind the RAM */
    SPY_WORDS = SPY_RAM_WORDS + SPY_PAD_WORDS,
    SPY_PAGE = 4096, SPY_PAGES = 0x200000 / SPY_PAGE,
    SPY_REGISTERS = 32 + 2 + 32 + 32,                                            /* r, hi and lo, the GTE's data and control */
    SPY_STACKED = 4,                                                             /* arguments kept from the stack of a call */
};

/* The word of memory at an address, by its number: the game may have its stack in the scratchpad. */
static inline uint32_t spy_word(uint32_t address) {
    return (address & 0x1FFFFC00u) == 0x1F800000u ? SPY_RAM_WORDS + ((address & 0x3FFu) >> 2) : (address & 0x1FFFFFu) >> 2;
}

typedef struct spy_function {
    uint32_t address;
    unsigned module;
    const char *name;
    psx_func hook;                                      /* the port's own, run as it begins */
    void (*wrapper)(psx_cpu *c, psx_func original, uint32_t entry);
    unsigned long calls, next;
    uint8_t *seen;                                      /* its blocks that some captured call went through */
} spy_function;
extern spy_function spy_functions[];
extern const unsigned spy_function_count;

typedef struct spy_native {
    uint32_t address;
    unsigned module;
    const char *name;
    psx_func func;
    int switches;                                       /* the rest of the game goes on before it returns */
    unsigned takes;                                     /* its arguments: bits 0 to 3 a0 to a3, from 4 on those on the stack */
    int shows;                                          /* a new picture is seen from then on */
} spy_native;
extern const spy_native spy_natives[];
extern const unsigned spy_native_count;
extern const uint32_t spy_overlay_regions[];            /* where overlays are loaded, 0 at the end */

/* What the checker knows of a function besides */
typedef struct spy_shape {
    uint32_t low, high;                                 /* its first instruction, and behind its last */
    unsigned takes, addresses;                          /* the same as for a native function; those it uses as addresses */
    unsigned stacked;                                   /* bytes of arguments above its stack pointer, those in registers included */
    unsigned gives;                                     /* 1: somebody reads v0 after it; 2: perhaps somebody who calls through a pointer */
    uint32_t gives_gte, gives_control;                  /* and these of the GTE's data registers, and of its control registers */
    uint32_t first_constant, constants;                 /* numbers that its code and what it calls compare with */
    uint32_t own_stack;                                 /* bytes below the stack pointer that it has for variables of its own */
    unsigned gives_memory;                              /* 1 + the number of the argument that says how many bytes, else 0 */
} spy_shape;
extern const spy_shape spy_shapes[];
extern const uint32_t spy_constants[];
extern const uint32_t spy_address_loads[];              /* the loads whose value is used as an address, by their own */
extern const unsigned spy_address_load_count;
extern const uint32_t spy_image[2];                     /* where the program file lies in memory, and where it ends */

/* What the port's headers say of a function (port_shapes.c, from glue.py). A type has a number of its own if it is a
 * pointer, and 0 if not. */
#define PORT_CONSTANT 0x80000000u                       /* it is only read */
#define PORT_STRING   0x40000000u                       /* and it is a text */
typedef struct port_shape {
    uint32_t address;
    unsigned module, count, gives, returns;             /* does it have a result, and of what type if that is a pointer */
    unsigned types[12];                                 /* of the parameters */
    uint32_t bytes[12];                                 /* what each leads to: how big, 0 if that is not known, and how it is used */
    uint64_t pads[12];                                  /* which of its first 64 bytes hold nothing */
    int32_t least[12], most[12];                        /* what it can be, where the header says so; else both are 0 */
} port_shape;
extern const port_shape port_shapes[];
extern const unsigned port_shape_count, port_type_count;

/* What addresses lead to, by number: how big it is, and where in it there are addresses again */
typedef struct port_field { uint32_t offset; unsigned leads; } port_field;
typedef struct port_type { uint32_t size; unsigned first, count; } port_type;               /* its fields, in order */
extern const port_field port_fields[];
extern const port_type port_types[];
/* The game's data with a name: `count` things of `step` bytes, each a structure, or an address that leads to something */
typedef struct port_datum { uint32_t address; unsigned module, step, count, type, leads; } port_datum;
extern const port_datum port_data[];                    /* by module and address */
extern const unsigned port_datum_count;
/* Those of which the header says what they can be */
typedef struct port_range { uint32_t address; unsigned module, step, count; int32_t least, most; } port_range;
extern const port_range port_ranges[];
extern const unsigned port_range_count;
/* and those fields of a type */
typedef struct port_limit { unsigned type; uint32_t offset, size; int32_t least, most; } port_limit;
extern const port_limit port_limits[];
extern const unsigned port_limit_count;
extern const uint32_t port_gone[];                      /* the functions that C has no use for (GONE) */
extern const unsigned port_gone_count;

/* What ends a stretch */
enum { SPY_NATIVE = 1, SPY_KERNEL, SPY_SYSCALL, SPY_END, SPY_CUT };

/* A file of calls: words. Each call is
 *     SPY_MAGIC, words that follow, address and module of the function, image, frame, SPY_REGISTERS registers,
 * then for each stretch
 *     number of words read, (place | size and part << 24, value) of each,
 *     kind and module << 8, address or number, a0 to a3, sp, SPY_STACKED words from sp+10h, v0, v1, does it switch;
 *     if it does: the GTE's 64 registers as it returned
 * up to one of kind SPY_END (v0 and v1 are the function's own) or SPY_CUT (it was not followed any further). */
#define SPY_MAGIC 0x324C4143u
enum { SPY_HEAD = 6, SPY_BOUND = 2 + 4 + 1 + SPY_STACKED + 3 };

void spy_enter(psx_cpu *c, psx_func original, unsigned which);
void spy_call_native(psx_cpu *c, unsigned which);

#endif
