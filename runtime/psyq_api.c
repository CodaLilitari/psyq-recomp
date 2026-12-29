/* psyq-recomp runtime: PSY-Q's libapi in C (psyq.h). Both functions are system calls, SYS(01h) and SYS(02h) in psx-spx's "BIOS
 * Function Summary", which the runtime answers (cpu.c). */
#include "port.h"
#include "psyq.h"

static uint32_t system_call(uint32_t function) {
    port_cpu->r[4] = function;
    psx_syscall(port_cpu, 0);
    return port_cpu->r[2];
}

int32_t psyq_enter_critical_section(void) { return (int32_t)system_call(1); }
void psyq_exit_critical_section(void) { system_call(2); }
