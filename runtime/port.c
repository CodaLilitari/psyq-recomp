/* psyq-recomp runtime: calls between a game's own code in C and what is still recompiled (port.h). */
#include <stdio.h>
#include <stdlib.h>

#include "port.h"
#include "runtime.h"

psx_cpu *port_cpu;

static int in_game(const void *pointer) { return !pointer || port_address(pointer); }

void port_begin(struct port_frame *frame) { frame->stack = frame->bottom = port_cpu->r[29]; }

void port_argument(struct port_frame *frame, unsigned number, uint32_t value) { frame->values[number] = value; }

/* Recompiled code cannot reach a variable of the C. It gets a copy on the game's stack. */
void port_pointer(struct port_frame *frame, unsigned number, const void *pointer, size_t size) {
    if (in_game(pointer)) {
        frame->values[number] = port_address(pointer);
        return;
    }
    frame->bottom -= (uint32_t)((size + 7) & ~(size_t)7);
    memcpy(port_at(frame->bottom), pointer, size);
    frame->values[number] = frame->bottom;
}

void port_string(struct port_frame *frame, unsigned number, const char *text) {
    port_pointer(frame, number, text, in_game(text) ? 1 : strlen(text) + 1);
}

/* Code in C takes no time, so a call takes a little. Whoever asks a native function again and again until something has
 * happened gets there that way, and interrupts come in between. (Where whole runs are compared, tools/port/follow.c does
 * this for the native functions, and for them alone.) */
#ifdef PSX_FREE
static void let_time_pass(psx_cpu *c) { (void)c; }
void port_wait(void) { psx_idle(port_cpu, port_cpu->pc); }
#else
enum { CALL_COST = 200 };

static void let_time_pass(psx_cpu *c) {
    c->cycles += CALL_COST;
    if (c->cycles >= psx_next_event) psx_events(c, c->pc);
}

void port_wait(void) {
    if (port_cpu->cycles < psx_next_event) port_cpu->cycles = psx_next_event;
    psx_events(port_cpu, port_cpu->pc);
}
#endif

void port_go(struct port_frame *frame, unsigned count) {
    psx_cpu *c = port_cpu;
    c->r[29] = (frame->bottom - 4 * (count > 4 ? count : 4)) & ~7u;
    for (unsigned i = 0; i < count; i++) {
        if (i < 4) c->r[4 + i] = frame->values[i];
        else memcpy(port_at(c->r[29] + 4 * i), &frame->values[i], 4);
    }
    let_time_pass(c);                               /* now that nothing an interrupt puts on the stack can do harm */
}

void port_give_back(const struct port_frame *frame, unsigned number, void *pointer, size_t size) {
    if (!in_game(pointer)) memcpy(pointer, port_at(frame->values[number]), size);
}

void port_end(const struct port_frame *frame) { port_cpu->r[29] = frame->stack; }

struct port_room port_room_begin(void) { return (struct port_room){port_cpu->r[29]}; }
void port_room_end(const struct port_room *room) { port_cpu->r[29] = room->stack; }
void *port_room_for(struct port_room *room, uint32_t bytes) {
    (void)room;
    port_cpu->r[29] = (port_cpu->r[29] - bytes) & ~7u;
    return port_at(port_cpu->r[29]);
}

void port_overlay_loaded(const char *name) { psx_overlay_is_loaded(name); }

/* Not where single calls are compared: the original does nothing there. */
void port_fresh(void *memory, uint32_t bytes) {
#ifdef SPY_REPLAY
    (void)memory, (void)bytes;
#else
    memset(memory, 0, bytes);
#endif
}

uint32_t port_call(ref function, unsigned count, const uint32_t *arguments) {
    struct port_frame frame;
    port_begin(&frame);
    if (count > PORT_ARGUMENTS) {
        fprintf(stderr, "port_call: %u arguments\n", count);
        abort();
    }
    for (unsigned i = 0; i < count; i++) port_argument(&frame, i, arguments[i]);
    port_go(&frame, count);
    psx_call(port_cpu, function, 0);
    port_end(&frame);
    return port_cpu->r[2];
}
