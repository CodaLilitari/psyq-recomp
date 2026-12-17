/* psyq-recomp runtime: CUE multi-track table and Red Book CD-DA helpers.
 *
 * Kept in its own header so cdrom.c, libcd_direct.c, and game glue files can share
 * multi-track TOC queries, Red Book audio playback, and direct CdRead without
 * widening devices.h.
 */
#ifndef PSX_CDDA_H
#define PSX_CDDA_H

#include <stdint.h>

#include "devices.h"

unsigned psx_disc_track_count(void);
uint32_t psx_disc_track_start(unsigned track);
uint32_t psx_disc_track_end(unsigned track);
int psx_disc_track_at(uint32_t lba, unsigned *track_out, uint32_t *rel_lba_out);
int psx_disc_is_audio_lba(uint32_t lba);
int psx_disc_play_cdda_sector(uint32_t lba, int muted, int direct);

/* Direct-disc PSY-Q CdRead(sectors, buf, mode) + StClearRing / StSetMask helpers. */
void psx_libcd_direct_read(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_st_clear_ring(psx_cpu *c, uint32_t pc);
void psx_libcd_direct_st_set_mask(psx_cpu *c, uint32_t pc);

#endif
