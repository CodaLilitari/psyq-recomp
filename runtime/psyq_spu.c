/* psyq-recomp runtime: PSY-Q's libspu in C (psyq.h), as far as it needs no sound chip. All else of it is in libspu.c.
 *
 * The chip has 512 KB of memory. It records into the first 1000h bytes itself (psx-spx, "SPU Memory layout"), and SpuInit puts a
 * silent block of 16 behind them. What is free begins after that.
 */
#include "psyq.h"

enum { SOUND_MEMORY = 0x80000, FIRST_FREE = 0x1010 };

int32_t psyq_spu_init_malloc(int32_t blocks, uint32_t *list) {
    if (blocks <= 0) return 0;
    list[0] = 0x40000000u | FIRST_FREE;
    list[1] = SOUND_MEMORY - FIRST_FREE;
    return blocks;
}

int32_t psyq_spu_set_transfer_mode(int32_t mode) { return mode == 1; }
