/* psyq-recomp runtime: what the runtime's parts and a game's own native code share. */
#ifndef PSX_RUNTIME_H
#define PSX_RUNTIME_H

#include <stdarg.h>
#include <stdio.h>

#include "psx.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- stopping ---------------------------------------------------------------------------------- */
typedef enum {
    PSX_STOP_NONE = 0,
    PSX_STOP_WAIT,       /* the game is waiting on a device the baseline does not model yet */
    PSX_STOP_SPIN,       /* a loop with no I/O and no BIOS calls: waiting on memory nothing will change */
    PSX_STOP_MISSING,    /* a BIOS function, device behaviour or GTE command not written yet */
    PSX_STOP_ERROR,      /* something the recompiled program should never do */
    PSX_STOP_EXIT,       /* the program ended (returned, exit(), WarmBoot) */
    PSX_STOP_BUDGET,     /* ran as long as it was allowed to */
    PSX_STOP_EXEC,       /* BIOS A(51h) LoadAndExecute requested a handoff to another PS-X EXE */
} psx_stop_kind;

PSX_NORETURN void psx_stop(psx_stop_kind kind, uint32_t pc, const char *fmt, ...);
const char *psx_stop_name(psx_stop_kind kind);

/* ---- fibers: host stacks for games that switch stacks (architecture.md, section 1) ----------------
 * A game's own cooperative threads get one host fiber each; native overrides of its switch
 * functions switch fibers. Switching is cooperative only, so a run stays deterministic. */
typedef struct psx_fiber psx_fiber;
typedef void (*psx_fiber_entry)(void *arg);
psx_fiber *psx_fiber_create(psx_fiber_entry entry, void *arg);   /* a few hundred KB of host stack */
void psx_fiber_destroy(psx_fiber *fiber);                        /* never the main or current fiber */
void psx_fiber_switch(psx_fiber *to);                            /* resumes here when switched back */
psx_fiber *psx_fiber_current(void);
psx_fiber *psx_fiber_main(void);                                 /* the thread psx_run_from runs on */
int psx_fiber_finished(const psx_fiber *fiber);                  /* its entry has returned */
/* psx_stop inside a fiber records the stop, sets this and switches to the main fiber; the switch
 * back to the main fiber then leaves the run through psx_stop_leave (cpu.c). */
extern int psx_stop_pending;
PSX_NORETURN void psx_stop_leave(void);

/* failure.h: if the program itself fails (an address that is none, a division by 0), it says on stderr where that was. For the
 * thread that calls this, and on Windows for all. */
void psx_watch_failures(void);
void psx_name_callers(char *out, size_t size);                   /* "this < that": the game's functions that are being called */

/* ---- logging ------------------------------------------------------------------------------------ */
extern FILE *psx_trace;              /* every BIOS call and register access, repeats folded; may be NULL */
extern int psx_trace_reads;          /* also write register reads to the trace (they still count as progress) */
void psx_trace_event(uint32_t pc, const char *fmt, ...);   /* one line, folded with identical neighbours */
void psx_trace_read_event(uint32_t pc, const char *fmt, ...);   /* the same, written only with psx_trace_reads */
void psx_trace_flush(void);
void psx_note_progress(void);        /* I/O write, BIOS call: resets the wait detectors */

/* ---- functions ---------------------------------------------------------------------------------- */
void psx_register_functions(const psx_function *table, unsigned count);
psx_func psx_find_function(uint32_t address);
uint32_t psx_function_owner(uint32_t address);   /* nearest registered function start at or below */
/* Which function begins at or below a place in the program itself: `name` is NULL for a recompiled one. A port's port_glue.c
 * makes those known that are in C. */
typedef struct psx_code { const void *start; uint32_t address; const char *name; } psx_code;
psx_code psx_code_at(const void *place);
void psx_code_known(const psx_code *known, unsigned count);
/* A native function that answers calls to `address` (BIOS vectors, game overrides). */
typedef void (*psx_native)(psx_cpu *c, uint32_t address, uint32_t pc);
void psx_register_native(uint32_t address, psx_native native);
void psx_register_overlays(const psx_overlay *const *overlays, unsigned count);
const psx_overlay *psx_overlay_loaded(uint32_t address);   /* the overlay whose code is at `address` now */
void psx_overlay_is_loaded(const char *name);              /* for a program without recompiled code: that one is there now */

/* ---- memory and devices ------------------------------------------------------------------------- */
void psx_memory_reset(void);
const char *psx_io_name(uint32_t physical);       /* register name from psx-spx, or NULL */
const char *psx_io_group(uint32_t physical);
void psx_memory_report(FILE *out);                 /* reads and writes per register */
extern uint32_t psx_cache_control;

/* ---- the BIOS, answered natively ------------------------------------------------------------- */
void psx_bios_init(psx_cpu *c);
void psx_bios_call(psx_cpu *c, char table, uint32_t function, uint32_t pc);
void psx_bios_report(FILE *out);
uint32_t psx_guest_strlen(uint32_t address);
void psx_guest_read(uint32_t address, void *out, uint32_t size);
void psx_guest_write(uint32_t address, const void *data, uint32_t size);
void psx_guest_string(uint32_t address, char *out, size_t size);

/* ---- wait detection ------------------------------------------------------------------------------ */
extern unsigned psx_waits_allowed;   /* waits to log and run past before stopping */
extern int psx_quiet_allowed;        /* a second with nothing new does not end the run: somebody is watching */
extern uint64_t psx_poll_threshold;  /* identical register reads that make a wait */
extern uint64_t psx_loop_budget;     /* backward branches before PSX_STOP_BUDGET; 0 = none */
void psx_io_read_seen(uint32_t physical, uint32_t value, int size, uint32_t pc);

/* ---- the run ------------------------------------------------------------------------------------ */
typedef struct psx_run {
    psx_stop_kind stop;
    uint32_t stop_pc;
    char message[512];
    char chain[512];   /* recompiled functions on the host stack at the stop, innermost first, if known */
    char exec_path[256]; /* guest path passed to BIOS A(51h) LoadAndExecute when stop == PSX_STOP_EXEC */
    uint32_t exec_stack_base, exec_stack_off;
} psx_run;
extern psx_run psx_last_run;
/* Calls `entry` with the context; returns when the program stops. */
psx_stop_kind psx_run_from(psx_cpu *c, uint32_t entry);
/* ADD, ADDI and SUB trap on overflow. No handler of the BIOS takes that exception: it hangs the console
 * (psx-spx, "Unresolved Exception Events" and A(40h)), and here it stops the run. A game whose own code
 * overflows in play sets this in psx_game_init; its sums then wrap, as ADDU's do, and the report counts them. */
extern int psx_overflow_wraps;
void psx_overflow_report(FILE *out);
/* Native code a game links in: overrides, patches. Every program provides it; runtime/game_none.c
 * is the empty one. Called once the functions and the BIOS are registered. */
void psx_game_init(psx_cpu *c);
int psx_try_init(psx_cpu *c, void (*init)(psx_cpu *));

/* Sounds of the port's own, mixed beside the SPU's 24 voices, under the game's main volume and mute. The samples are
 * the caller's and stay in place while they play: 16 bits, one or two channels, at any rate. A volume goes to
 * 0x3FFF, as a voice's does. Sixteen play at once, and one more takes the oldest one's place. The game cannot
 * tell that they are there. psx_sound_play answers with a number for the next three, 0 if it cannot play;
 * psx_sound_stop fades out, and psx_sound_silence ends all of them at once, before their samples go. */
int psx_sound_play(const int16_t *samples, uint32_t frames, unsigned channels, uint32_t rate, int left, int right, int loop);
void psx_sound_volume(int sound, int left, int right);
void psx_sound_stop(int sound);
int psx_sound_playing(int sound);
void psx_sound_silence(void);
/* Monitor just the sounds started by psx_sound_play, with master volume
 * and mute intact. Other sources keep running. Reset restores the mix. */
void psx_sound_solo(int enabled);

/* Settings of the game's own, given to a front end as --option NAME=VALUE. psx_game_init asks for the ones it
 * knows by name and gets NULL for those not given; a front end then refuses any that nobody asked for, or
 * whose value the game rejected (after saying on stderr what it takes).
 * psx_picture_option is for those that change what is shown and nothing the game can see. They work online, where
 * any other could put the players out of step. */
const char *psx_game_option(const char *name);
const char *psx_picture_option(const char *name);
void psx_game_option_reject(const char *name);
int psx_game_option_set(const char *text);             /* 0 if it is not NAME=VALUE, or there are too many */
const char *psx_game_option_unknown(void);             /* one nobody asked for, or NULL */
const char *psx_game_option_in_game(void);             /* one that is not only for the picture, or NULL */
void psx_game_option_report(FILE *out);                /* a line for each one given */

#ifdef __cplusplus
}
#endif
#endif
