/* psyq-recomp runtime: PSY-Q's libapi in C (psyq.h). The critical section calls are SYS(01h) and SYS(02h) in
 * psx-spx's "BIOS Function Summary", which the runtime answers (cpu.c). */
#include "port.h"
#include "psyq.h"

static uint32_t system_call(uint32_t function) {
    port_cpu->r[4] = function;
    psx_syscall(port_cpu, 0);
    return port_cpu->r[2];
}

int32_t psyq_enter_critical_section(void) { return (int32_t)system_call(1); }
void psyq_exit_critical_section(void) { system_call(2); }

/* BIOS Pad Functions and BIOS Memory Card Functions (psx-spx).
 * Preserve the calls seen by the game, including ChangeClearPad and
 * the table queries. The runtime owns the handlers, so there is no
 * firmware to modify. */
static uint32_t b_call(unsigned id) {
    port_cpu->r[9] = id;
    psx_call(port_cpu, 0xb0, 0);
    return port_cpu->r[2];
}

static uint32_t keep_pad(void) {
    port_cpu->r[4] = 0;
    return b_call(0x5b);
}

static void visit_table(unsigned id) {
    psyq_enter_critical_section();
    b_call(id);
    port_cpu->r[9] = 0x44;
    psx_call(port_cpu, 0xa0, 0);
}

void psyq_pad_init(uint32_t destination) {
    visit_table(0x57);
    keep_pad();
    port_cpu->r[4] = 0x20000001;
    port_cpu->r[5] = destination;
    b_call(0x15);
    keep_pad();
}

int32_t psyq_init_pad(uint32_t first, int32_t first_size, uint32_t second, int32_t second_size) {
    visit_table(0x57);
    keep_pad();
    port_cpu->r[4] = first;
    port_cpu->r[5] = first_size;
    port_cpu->r[6] = second;
    port_cpu->r[7] = second_size;
    return (int32_t)b_call(0x12);
}

int32_t psyq_start_pad(void) {
    b_call(0x13);
    return (int32_t)keep_pad();
}

void psyq_init_card(int32_t mode) {
    keep_pad();
    psyq_enter_critical_section();
    port_cpu->r[4] = mode;
    b_call(0x4a);
    visit_table(0x56);
    visit_table(0x57);
    psyq_exit_critical_section();
}

void psyq_start_card(void) {
    psyq_enter_critical_section();
    b_call(0x4b);
    keep_pad();
    psyq_exit_critical_section();
}

void psyq_stop_card(void) {
    psyq_enter_critical_section();
    b_call(0x4c);
    psyq_exit_critical_section();
}

int32_t psyq_card_clear(int32_t channel) {
    port_cpu->r[4] = channel;
    b_call(0x50);
    port_cpu->r[4] = channel;
    port_cpu->r[5] = 0x3f;
    port_cpu->r[6] = 0;
    return (int32_t)b_call(0x4e);
}
