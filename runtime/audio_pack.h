/* psyq-recomp runtime: clean-room audio replacement pack loader & streaming hooks.
 *
 * Supports --audio-pack DIR (zero third-party dependencies, standard RIFF PCM 16-bit WAV):
 * - XA BGM overrides: xa_<lba>_f<file>_c<chan>.wav (with xa_f<file>_c<chan>.wav fallback),
 *   streamed seamlessly into psx_spu_cd_samples at 44.1 kHz stereo with live F7 toggle.
 * - SPU VAG SFX/voice overrides: vag_<16-hex>.wav (or vag_<16-hex>_r<psx_rate>.wav),
 *   matched by 64-bit FNV-1a over the canonical VAG ADPCM blocks from voice.start_addr
 *   through the first 16-byte block with (block[1] & 1) != 0 inclusive (with SpuWrite
 *   buffer hash fallback for standalone uploads).
 */
#ifndef PSX_AUDIO_PACK_H
#define PSX_AUDIO_PACK_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct psx_wav_data {
    int16_t *samples;      /* interleaved stereo or mono 16-bit signed PCM */
    uint32_t frames;       /* sample frames */
    uint32_t sample_rate;  /* Hz */
    uint16_t channels;     /* 1 or 2 */
    uint32_t nominal_rate; /* optional PSX VAG nominal Hz (0 = raw SPU pitch/4096.0) */
} psx_wav_data;

/* Clean-room RIFF PCM 16-bit WAV loader (mono/stereo, any sample rate). Returns 0 on success. */
int psx_wav_load(const char *path, psx_wav_data *out);
void psx_wav_free(psx_wav_data *wav);

/* Scan DIR recursively for vag_*.wav and xa_*.wav entries. Returns 0 on success. */
int psx_audio_pack_load(const char *dir);
/* Append another independent group (e.g. voices or a particular mix) before starting playback. */
int psx_audio_pack_add(const char *dir);
void psx_audio_pack_unload(void);
int psx_audio_pack_loaded(void);

/* Live BGM toggle (F7 in play.c): 1 = Audio Pack XA BGM active, 0 = original PSX XA. */
void psx_audio_pack_set_bgm_enabled(int enabled);
int psx_audio_pack_bgm_enabled(void);

/* Optional diagnostic dump (--dump-audio DIR) or stderr logging via PSX_DUMP_VAG_HASHES=1. */
void psx_audio_pack_set_dump_dir(const char *dir);

/* 64-bit FNV-1a (offset 0xCBF29CE484222325, prime 0x100000001B3). */
uint64_t psx_audio_fnv1a64(const void *data, size_t len);

/* Canonical VAG byte length starting at start_addr in 512 KB SPU RAM: scans 16-byte ADPCM blocks
 * through the first block with (block[1] & 1) != 0 inclusive. Sets *out_looped if (block[1] & 2). */
uint32_t psx_audio_vag_scan(const uint8_t sound_ram[512 * 1024], uint32_t start_addr, int *out_looped);

/* SPU hooks (called from libspu.c and spu.c). */
void psx_audio_pack_spu_reset(void);
void psx_audio_pack_note_spu_write(uint32_t spu_addr, const uint8_t *data, uint32_t bytes);
const psx_wav_data *psx_audio_pack_lookup_vag(const uint8_t sound_ram[512 * 1024],
                                              uint32_t start_addr, uint64_t *out_hash, int *out_looped);

/* XA BGM streaming hook (called from libcd_direct.c on each XA audio sector).
 * Returns 1 if Audio Pack filled out_stereo[0..out_pairs*2-1] at 44.1 kHz stereo;
 * returns 0 if caller should decode the original PSX XA sector. */
void psx_audio_pack_xa_reset(void);
int psx_audio_pack_xa_sector(uint32_t start_lba, uint32_t file_lba, uint8_t file, uint8_t chan,
                             int16_t *out_stereo, unsigned out_pairs);

/* Report & stats helpers. */
uint32_t psx_audio_pack_vag_count(void);
uint32_t psx_audio_pack_xa_count(void);
uint32_t psx_audio_pack_vag_hits(void);
uint32_t psx_audio_pack_xa_hits(void);
void psx_audio_pack_report(FILE *out);

#ifdef __cplusplus
}
#endif
#endif /* PSX_AUDIO_PACK_H */
