"""Unit tests for Stage 1 Namco System 12 & Audio Pack extensions.

Covers:
1. --vram-2mb (CXD8654Q 1024x1024 2 MB VRAM): CPU renderer + libgpu_direct + SDL3 GPU HW shaders,
   tpage bit 11 (+512), 10-bit CLUT Y (Y=992/1008), HD texture pack hashing in upper VRAM,
   and bit-identical 1 MB default wrap behavior when disabled.
2. --ram-4mb (4 MB main DRAM): default 2 MB mirroring vs distinct 0x80200000..0x803FFFFF storage
   across CPU reads/writes, guest helpers, and OTC DMA.
3. --audio-pack DIR + --dump-audio DIR + F7 BGM toggle: clean-room RIFF PCM 16-bit WAV loader,
   SPU VAG FNV-1a replacement (bulk VAB-style + _r<rate> compensation + SpuWrite fallback),
   XA BGM streaming (exact LBA + fallback) with live toggle.
4. psx_disc_set_sector_hook: virtual sector interception & fallthrough.
5. headless CLI integration for --ram-4mb, --vram-2mb, --audio-pack, and default 2 MB / 1 MB sizes.
"""
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import wave

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
RT = ROOT / "runtime"
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(HERE))

from asm import Asm, V0  # noqa: E402
from cc import CC, EXE, EXTRA_FLAGS, WINDOWS  # noqa: E402
from test_emit import BASE, RUNTIME  # noqa: E402
from tools.psxagent import Agent  # noqa: E402


def fnv1a64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def write_wav(path: Path, samples: list[int], channels: int = 1, rate: int = 44100,
              extra_chunk: bytes = b"") -> None:
    pcm = struct.pack(f"<{len(samples)}h", *samples)
    fmt_body = struct.pack("<HHIIHH", 1, channels, rate, rate * channels * 2, channels * 2, 16)
    chunks = b"fmt " + struct.pack("<I", len(fmt_body)) + fmt_body
    if extra_chunk:
        pad = b"\x00" if (len(extra_chunk) & 1) else b""
        chunks += b"JUNK" + struct.pack("<I", len(extra_chunk)) + extra_chunk + pad
    chunks += b"data" + struct.pack("<I", len(pcm)) + pcm
    riff = b"RIFF" + struct.pack("<I", 4 + len(chunks)) + b"WAVE" + chunks
    path.write_bytes(riff)


UNIT_PROBE_C = r"""
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_pack.h"
#include "devices.h"
#include "psx.h"

/* Minimal CPU/callback hooks for direct device testing. */
static psx_cpu test_cpu;
static int16_t captured_pcm[44100 * 4];
static uint32_t captured_pairs;

static void capture_sink(const int16_t *stereo, unsigned pairs) {
    for (unsigned i = 0; i < pairs && captured_pairs < 44100 * 2; i++) {
        captured_pcm[captured_pairs * 2] = stereo[i * 2];
        captured_pcm[captured_pairs * 2 + 1] = stereo[i * 2 + 1];
        captured_pairs++;
    }
}

static void reset_capture(void) { captured_pairs = 0; }

static void advance_spu(uint32_t samples) {
    test_cpu.cycles += (uint64_t)samples * 768ull;
    psx_spu_event(&test_cpu, test_cpu.cycles);
}

/* ---- Test 1: --ram-4mb ------------------------------------------------------------------------ */
static void test_ram_4mb(void) {
    /* Default 2 MB mode: 0x80210000 mirrors 0x80010000. */
    psx_memory_set_ram_4mb(0);
    psx_memory_reset();
    assert(psx_memory_ram_4mb() == 0);
    assert(psx_ram_size() == 0x200000u);
    assert(psx_ram_mask == 0x1FFFFFu);
    psx_sw(&test_cpu, 0x80010000u, 0x11223344u, 0);
    assert(psx_lw(&test_cpu, 0x80210000u, 0) == 0x11223344u);
    psx_sw(&test_cpu, 0x80210000u, 0xDEADBEEFu, 0);
    assert(psx_lw(&test_cpu, 0x80010000u, 0) == 0xDEADBEEFu);

    /* 4 MB mode: 0x80010000, 0x80210000, 0x803FFFFC are all distinct. */
    psx_memory_set_ram_4mb(1);
    psx_memory_reset();
    assert(psx_memory_ram_4mb() == 1);
    assert(psx_ram_size() == 0x400000u);
    assert(psx_ram_mask == 0x3FFFFFu);

    psx_sw(&test_cpu, 0x80010000u, 0x11223344u, 0);
    psx_sw(&test_cpu, 0x80210000u, 0xAABBCCDDu, 0);
    psx_sw(&test_cpu, 0x803FFFFCu, 0x55667788u, 0);
    assert(psx_lw(&test_cpu, 0x80010000u, 0) == 0x11223344u);
    assert(psx_lw(&test_cpu, 0x80210000u, 0) == 0xAABBCCDDu);
    assert(psx_lw(&test_cpu, 0x803FFFFCu, 0) == 0x55667788u);

    /* Guest bulk read/write across the 2 MB boundary. */
    uint8_t pat[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    uint8_t got[16] = {0};
    psx_guest_write(0x801FFFF8u, pat, 16);
    psx_guest_read(0x801FFFF8u, got, 16);
    assert(memcmp(pat, got, 16) == 0);
    /* Must NOT wrap into 0x80000000. */
    uint8_t low[8] = {0};
    psx_guest_read(0x80000000u, low, 8);
    assert(low[0] == 0 && low[7] == 0);

    /* OTC DMA in upper 2 MB (0x80300010 down to 0x80300000). */
    psx_dma_reset();
    psx_dma_write(&test_cpu, 0x1F8010F0u, 0x0F654321u, 4); /* DPCR enable ch6 (bit 27) */
    psx_dma_write(&test_cpu, 0x1F8010E0u, 0x00300010u, 4); /* OTC MADR */
    psx_dma_write(&test_cpu, 0x1F8010E4u, 5u, 4);          /* BCR = 5 words */
    psx_dma_write(&test_cpu, 0x1F8010E8u, 0x11000002u, 4); /* CHCR start reverse */
    assert(psx_lw(&test_cpu, 0x80300010u, 0) == 0x0030000Cu);
    assert(psx_lw(&test_cpu, 0x80300000u, 0) == 0x00FFFFFFu);
    /* Verify lower mirror at 0x80100010 stayed zero. */
    assert(psx_lw(&test_cpu, 0x80100010u, 0) == 0u);

    /* Restore default 2 MB mode. */
    psx_memory_set_ram_4mb(0);
    psx_memory_reset();
    printf("ram_4mb: ok\n");
}

/* ---- Test 2: --vram-2mb CPU renderer + libgpu_direct ------------------------------------------ */
static void upload_vram_word(uint32_t x, uint32_t y, uint16_t val) {
    psx_gpu_gp0(0xA0000000u);
    psx_gpu_gp0((y << 16) | x);
    psx_gpu_gp0((1u << 16) | 1u);
    psx_gpu_gp0((uint32_t)val);
}

static void draw_textured_rect(uint32_t x, uint32_t y, uint32_t tpage, uint32_t clut) {
    psx_gpu_gp0(0xE1000000u | (tpage & 0xFFFFu)); /* draw to display bit 10 = 1 */
    psx_gpu_gp0(0x65000000u); /* 1x1? no, variable raw textured rect */
    psx_gpu_gp0((y << 16) | x);
    psx_gpu_gp0((clut << 16) | 0x0000u); /* u=0, v=0, clut */
    psx_gpu_gp0((4u << 16) | 4u); /* 4x4 */
}

static void test_vram_2mb_cpu(void) {
    static uint16_t snap[1024 * 1024];
    static uint32_t disp[1024 * 512];
    uint32_t dw = 0, dh = 0;

    /* Default 1 MB mode: Y=768 wraps to Y=256. */
    psx_gpu_set_vram_2mb(0);
    psx_gpu_reset();
    assert(psx_gpu_vram_2mb() == 0);
    assert(psx_gpu_vram_bytes() == 1024u * 512u * 2u);
    upload_vram_word(64, 256, 0x001Fu); /* red */
    upload_vram_word(64, 768, 0x7C00u); /* blue -> wraps to Y=256 in 1 MB mode */
    psx_gpu_save_vram(snap);
    assert(snap[256u * 1024u + 64u] == 0x7C00u);

    /* 2 MB mode: Y=256 and Y=768 are distinct; tpage bit 11 + 10-bit CLUT Y (992/1008) work! */
    psx_gpu_set_vram_2mb(1);
    psx_gpu_reset();
    assert(psx_gpu_vram_2mb() == 1);
    assert(psx_gpu_vram_bytes() == 1024u * 1024u * 2u);
    psx_gpu_gp1(0x03000000u); /* display enable */
    psx_gpu_gp0(0xE3000000u); /* draw area top-left (0,0) */
    psx_gpu_gp0(0xE407FFFFu); /* draw area bottom-right */
    psx_gpu_gp0(0xE5000000u); /* draw offset (0,0) */

    upload_vram_word(64, 256, 0x001Fu); /* lower VRAM: red */
    upload_vram_word(64, 768, 0x7C00u); /* upper VRAM: blue */
    psx_gpu_save_vram(snap);
    assert(snap[256u * 1024u + 64u] == 0x001Fu);
    assert(snap[768u * 1024u + 64u] == 0x7C00u);

    /* Put 4bpp texture pixel indices at (0, 768): 4 pixels of index 1 -> 0x1111 across 4 rows. */
    for (uint32_t row = 0; row < 4; row++) {
        upload_vram_word(0, 768 + row, 0x1111u);
    }
    /* Put P1 CLUT index 1 at (1, 992) = red (0x001F), P2 CLUT index 1 at (1, 1008) = green (0x03E0). */
    upload_vram_word(1, 992,  0x001Fu);
    upload_vram_word(1, 1008, 0x03E0u);

    /* tpage: X=0, Y=256 (bit 4=1) + Y+512 (bit 11=1) = 768, depth=0 (4bpp), draw-to-disp bit 10=1. */
    uint32_t tpage_768 = (1u << 11) | (1u << 10) | (1u << 4);
    uint32_t clut_p1 = (992u << 6) | 0u;   /* 0xF800 (uses bit 15!) */
    uint32_t clut_p2 = (1008u << 6) | 0u;  /* 0xFC00 (uses bit 15!) */

    draw_textured_rect(8,  8, tpage_768, clut_p1);
    draw_textured_rect(24, 8, tpage_768, clut_p2);

    psx_gpu_read_display(disp, &dw, &dh);
    assert(dw >= 256 && dh >= 240);
    /* ABGR8888 format from psx_gpu_read_display: R in bits 0..7, G in 8..15, B in 16..23. */
    uint32_t p1_px = disp[8u * dw + 8u] & 0x00FFFFFFu;
    uint32_t p2_px = disp[8u * dw + 24u] & 0x00FFFFFFu;
    assert(p1_px == 0x000000FFu); /* red */
    assert(p2_px == 0x0000FF00u); /* green */

    /* Ensure lower VRAM mirror at (0, 256) was NOT overwritten by (0, 768). */
    psx_gpu_save_vram(snap);
    assert(snap[256u * 1024u + 0u] == 0u);

    /* Restore default 1 MB mode. */
    psx_gpu_set_vram_2mb(0);
    psx_gpu_reset();
    printf("vram_2mb_cpu: ok\n");
}

/* ---- Test 3: virtual disc sector hook + XA audio pack + live F7 toggle ------------------------ */
static uint8_t synth_xa_sector[2352];
static uint32_t hook_hits = 0;

static int test_sector_hook(uint32_t lba, uint8_t out[2352]) {
    if (lba == 100u) {
        hook_hits++;
        memset(out, 0x5Au, 2352);
        out[0] = 0xDE; out[1] = 0xAD; out[2] = 0xBE; out[3] = 0xEF;
        return 1;
    }
    if (lba >= 500u && lba < 520u) {
        /* Mode 2 Form 2 XA audio sector: 37.8 kHz stereo (codinginfo = 0x01), submode audio+realtime = 0x64. */
        memset(out, 0, 2352);
        out[15] = 2u;       /* Mode 2 */
        out[16] = 1u;       /* file = 1 */
        out[17] = (lba < 510u) ? 2u : 3u; /* chan 2 for LBA 500..509, chan 3 for 510..519 */
        out[18] = 0x64u;    /* audio | realtime | form2 */
        out[19] = 0x01u;    /* 37.8 kHz, stereo, 4-bit ADPCM */
        out[20] = out[16]; out[21] = out[17]; out[22] = out[18]; out[23] = out[19];
        /* Put non-zero ADPCM sound data (shift=0, filter=0, nibble=+1) so original PSX XA is audible & distinct. */
        for (int sg = 0; sg < 18; sg++) {
            uint8_t *g = out + 24 + sg * 128;
            memset(g, 0x08, 16);        /* shift=8, filter=0 -> small non-zero output */
            memset(g + 16, 0x11, 112);  /* +1 nibbles -> small positive output (~+16..+64), far from pack's +8000/-8000 */
        }
        return 1;
    }
    return 0;
}

static void test_disc_hook_and_xa_pack(const char *disc_path, const char *pack_dir) {
    psx_cdrom_reset();
    assert(psx_cdrom_open(disc_path) == 0);
    psx_disc_set_sector_hook(test_sector_hook);

    uint8_t sec[2352];
    /* LBA 100 intercepted by hook. */
    assert(psx_disc_read_sector(100u, sec) == 1);
    assert(hook_hits == 1);
    assert(sec[0] == 0xDE && sec[3] == 0xEF && sec[200] == 0x5A);

    /* LBA 0 falls through to real backing file (which has 0x33 fill). */
    assert(psx_disc_read_sector(0u, sec) == 1);
    assert(sec[0] == 0x33 && sec[2351] == 0x33);

    /* Now test XA streaming via libcd_direct + audio_pack + live F7 toggle. */
    test_cpu.cycles = 0;
    psx_spu_reset();
    psx_spu_sink = capture_sink;
    /* Enable SPU + CD audio with full volume (0x3FFF). */
    psx_spu_direct_write_reg(0x180u, 0x3FFFu); /* MVOL_L */
    psx_spu_direct_write_reg(0x182u, 0x3FFFu); /* MVOL_R */
    psx_spu_direct_write_reg(0x1AAu, 0xC001u); /* SPUCNT: enable, unmute, CD audio enable */
    psx_spu_direct_write_reg(0x1B0u, 0x3FFFu); /* CDVOL_L */
    psx_spu_direct_write_reg(0x1B2u, 0x3FFFu); /* CDVOL_R */

    assert(psx_audio_pack_load(pack_dir) == 0);
    assert(psx_audio_pack_loaded() == 1);
    assert(psx_audio_pack_xa_count() == 2u);
    assert(psx_audio_pack_bgm_enabled() == 1);

    /* Direct test of psx_audio_pack_xa_sector + live toggle. */
    int16_t buf[2352 * 2];
    memset(buf, 0, sizeof buf);
    assert(psx_audio_pack_xa_sector(500u, 500u, 1u, 2u, buf, 2352u) == 1);
    assert(buf[0] == 8000 && buf[1] == -8000);
    assert(buf[2351 * 2] == 8000 && buf[2351 * 2 + 1] == -8000);

    /* Toggle BGM OFF (F7): returns 0 so original PSX XA plays. */
    psx_audio_pack_set_bgm_enabled(0);
    assert(psx_audio_pack_bgm_enabled() == 0);
    assert(psx_audio_pack_xa_sector(500u, 500u, 1u, 2u, buf, 2352u) == 0);

    /* Toggle BGM ON (F7): immediately resumes pack WAV! */
    psx_audio_pack_set_bgm_enabled(1);
    assert(psx_audio_pack_bgm_enabled() == 1);
    assert(psx_audio_pack_xa_sector(500u, 500u, 1u, 2u, buf, 2352u) == 1);
    /* 2 * 2352 samples have elapsed even though the second sector used disc audio. */
    assert(buf[0] == 7000 && buf[1] == -7000);
    psx_audio_pack_xa_reset();
    assert(psx_audio_pack_xa_sector(500u, 500u, 1u, 2u, buf, 1u) == 1);
    assert(buf[0] == 8000 && buf[1] == -8000);

    /* Fallback LBA-independent track xa_f1_c3.wav! */
    assert(psx_audio_pack_xa_sector(999u, 0u, 1u, 3u, buf, 2352u) == 1);
    assert(buf[0] == 4000 && buf[1] == 4000);

    /* Full end-to-end libcd_direct XA streaming through SPU mix (CdlSetmode + CdlSetfilter + CdlSetloc + CdlReadS). */
    psx_libcd_direct_reset();
    psx_audio_pack_xa_reset();
    /* Put mode=0x48 (XA ADPCM + filter), filter=(f=1,c=2), loc=LBA 500 -> MSF 00:08:50 (500+150=650=8*75+50 -> BCD 00,08,50). */
    uint8_t param[4];
    param[0] = 0x48u; /* XA + filter */
    psx_guest_write(0x80020000u, param, 1);
    test_cpu.r[4] = 0x0Eu; test_cpu.r[5] = 0x80020000u; test_cpu.r[6] = 0u;
    psx_libcd_direct_control(&test_cpu, 0x80010000u); /* CdlSetmode */

    param[0] = 1u; param[1] = 2u;
    psx_guest_write(0x80020000u, param, 2);
    test_cpu.r[4] = 0x0Du; test_cpu.r[5] = 0x80020000u; test_cpu.r[6] = 0u;
    psx_libcd_direct_control(&test_cpu, 0x80010000u); /* CdlSetfilter */

    param[0] = 0x00u; param[1] = 0x08u; param[2] = 0x50u;
    psx_guest_write(0x80020000u, param, 3);
    test_cpu.r[4] = 0x02u; test_cpu.r[5] = 0x80020000u; test_cpu.r[6] = 0u;
    psx_libcd_direct_control(&test_cpu, 0x80010000u); /* CdlSetloc (LBA 500) */

    test_cpu.r[4] = 0x1Bu; test_cpu.r[5] = 0u; test_cpu.r[6] = 0u;
    psx_libcd_direct_control(&test_cpu, 0x80010000u); /* CdlReadS */

    /* Advance 1 XA sector with BGM pack ON -> mixed PCM must show strong +L / -R from pack WAV! */
    reset_capture();
    psx_libcd_direct_event(&test_cpu, test_cpu.cycles);
    advance_spu(2352u);
    assert(captured_pairs >= 1000u);
    int32_t avg_l = 0, avg_r = 0;
    for (uint32_t i = 200; i < 800; i++) {
        avg_l += captured_pcm[i * 2];
        avg_r += captured_pcm[i * 2 + 1];
    }
    avg_l /= 600; avg_r /= 600;
    assert(avg_l > 1500 && avg_r < -1500);

    /* Toggle F7 OFF mid-stream: next sector must decode original PSX XA (small positive on BOTH L and R)! */
    psx_audio_pack_set_bgm_enabled(0);
    reset_capture();
    psx_libcd_direct_event(&test_cpu, test_cpu.cycles);
    advance_spu(2352u);
    int32_t psx_l = 0, psx_r = 0;
    for (uint32_t i = 200; i < 800; i++) {
        psx_l += captured_pcm[i * 2];
        psx_r += captured_pcm[i * 2 + 1];
    }
    psx_l /= 600; psx_r /= 600;
    assert(abs(psx_l) < 500 && abs(psx_r) < 500);

    /* Clear sector hook and verify LBA 100 now reads from file (0x33) instead of hook. */
    psx_disc_set_sector_hook(NULL);
    assert(psx_disc_read_sector(100u, sec) == 1);
    assert(sec[0] == 0x33);

    psx_audio_pack_unload();
    psx_spu_sink = NULL;
    printf("disc_hook_and_xa_pack: ok\n");
}

/* ---- Test 4: SPU VAG override (canonical FNV-1a + _r<rate> + SpuWrite fallback + dump) -------- */
static void test_spu_vag_pack(const char *pack_dir, const char *dump_dir) {
    test_cpu.cycles = 0;
    psx_spu_reset();
    psx_spu_sink = capture_sink;
    psx_spu_direct_write_reg(0x180u, 0x3FFFu); /* MVOL_L */
    psx_spu_direct_write_reg(0x182u, 0x3FFFu); /* MVOL_R */
    psx_spu_direct_write_reg(0x1AAu, 0xC000u); /* SPUCNT: enable, unmute */

    psx_audio_pack_set_dump_dir(dump_dir);
    assert(psx_audio_pack_load(pack_dir) == 0);
    assert(psx_audio_pack_vag_count() == 3u);

    /* Construct a bulk VAB-style upload containing TWO VAGs:
     * VAG0 at 0x2000 (48 bytes = 16B lead-in + 16B mid + 16B end(flags=1), plus 16B unused trailer 00 07 77..77)
     * VAG1 at 0x2040 (48 bytes = 16B lead-in + 16B mid + 16B end(flags=1)) */
    uint8_t vab[112];
    memset(vab, 0, sizeof vab);
    /* VAG0: blocks 0..2 (48B) + trailer at block 3 */
    vab[16] = 0x0C; vab[17] = 0x00; vab[18] = 0xAA; /* distinctive bytes, silent shift=12 */
    vab[32] = 0x0C; vab[33] = 0x01; vab[34] = 0xBB; /* end flag bit 0 */
    vab[48] = 0x00; vab[49] = 0x07; memset(vab + 50, 0x77, 14); /* VAB trailer */
    /* VAG1 at +64 (0x2040): blocks 0..2 (48B) */
    vab[64 + 16] = 0x0C; vab[64 + 17] = 0x00; vab[64 + 18] = 0xCC;
    vab[64 + 32] = 0x0C; vab[64 + 33] = 0x01; vab[64 + 34] = 0xDD;

    /* Upload BOTH VAGs in a single bulk SpuWrite at 0x2000! */
    psx_guest_write(0x80030000u, vab, sizeof vab);
    test_cpu.r[4] = 0x2000u;
    psx_libspu_set_transfer_start_addr(&test_cpu, 0x80010000u);
    test_cpu.r[4] = 0x80030000u; test_cpu.r[5] = sizeof vab;
    psx_libspu_write(&test_cpu, 0x80010000u);

    /* Key on voice 0 at 0x2000 (hits vag_<hash0>.wav = 44.1 kHz constant +12000 for 256 samples). */
    psx_spu_direct_write_reg(0x00u, 0x3FFFu); /* V0 VOL_L */
    psx_spu_direct_write_reg(0x02u, 0x3FFFu); /* V0 VOL_R */
    psx_spu_direct_write_reg(0x04u, 0x1000u); /* V0 PITCH = 44.1 kHz */
    psx_spu_direct_write_reg(0x06u, 0x2000u >> 3); /* V0 START */
    psx_spu_direct_write_reg(0x08u, 0x000Fu); /* V0 ADSR1: instant attack, max sustain */
    psx_spu_direct_write_reg(0x0Au, 0x0000u); /* V0 ADSR2 */
    psx_spu_direct_write_reg(0x188u, 0x0001u); /* KON voice 0 */

    reset_capture();
    /* The original three-block VAG ends at 84 samples. A long
     * replacement must keep playing without postponing ENDX or ADSR=0. */
    advance_spu(64u);
    assert((psx_spu_direct_read_reg(0x19Cu) & 1u) == 0u);
    advance_spu(64u);
    assert((psx_spu_direct_read_reg(0x19Cu) & 1u) != 0u);
    assert(psx_spu_direct_read_reg(0x00Cu) == 0u);
    advance_spu(288u);
    assert(captured_pairs >= 400u);
    /* First ~200 samples must be strongly positive (~+3000 after 0x3FFF*0x3FFF scaling), then silence after 256! */
    int32_t early = 0, late = 0;
    for (uint32_t i = 20; i < 200; i++) early += captured_pcm[i * 2];
    for (uint32_t i = 280; i < 380; i++) late += abs(captured_pcm[i * 2]);
    early /= 180;
    late /= 100;
    assert(early > 2000);
    assert(late == 0);
    /* One-shot PCM completion must leave the original ENDX alone. */
    assert((psx_spu_direct_read_reg(0x19Cu) & 1u) != 0u);

    /* Key on voice 1 at 0x2040 with pitch=0x0400 (11025 Hz) -> hits vag_<hash1>_r11025.wav (44.1 kHz constant).
     * Rate compensation multiplies step by 44100/11025 = 4.0, so the 200-sample WAV plays in 200 ticks. */
    psx_spu_direct_write_reg(0x10u, 0x3FFFu); /* V1 VOL_L */
    psx_spu_direct_write_reg(0x12u, 0x0000u); /* V1 VOL_R = 0 (hard-left pan check!) */
    psx_spu_direct_write_reg(0x14u, 0x0400u); /* V1 PITCH = 11025 Hz */
    psx_spu_direct_write_reg(0x16u, 0x2040u >> 3); /* V1 START */
    psx_spu_direct_write_reg(0x18u, 0x000Fu);
    psx_spu_direct_write_reg(0x1Au, 0x0000u);
    psx_spu_direct_write_reg(0x188u, 0x0002u); /* KON voice 1 */

    reset_capture();
    advance_spu(320u); /* +320 samples */
    /* A shorter replacement cannot make the 336-tick original end early. */
    assert((psx_spu_direct_read_reg(0x19Cu) & 2u) == 0u);
    assert(psx_spu_direct_read_reg(0x01Cu) != 0u);
    advance_spu(64u);
    assert((psx_spu_direct_read_reg(0x19Cu) & 2u) != 0u);
    /* WAV1 has 200 samples of -10000; with _r11025 compensation at pitch 0x0400, it finishes around 200 ticks! */
    int32_t v1_l_early = 0, v1_r_early = 0, v1_l_late = 0;
    for (uint32_t i = 20; i < 160; i++) {
        v1_l_early += captured_pcm[i * 2];
        v1_r_early += abs(captured_pcm[i * 2 + 1]);
    }
    for (uint32_t i = 240; i < 290; i++) v1_l_late += abs(captured_pcm[i * 2]);
    v1_l_early /= 140; v1_r_early /= 140; v1_l_late /= 50;
    assert(v1_l_early < -1500);
    assert(v1_r_early == 0);   /* hard-left pan honored! */
    assert(v1_l_late == 0);    /* finished at ~200 ticks thanks to _r11025 rate compensation! */

    /* Test SpuWrite fallback hash: upload a 32-byte buffer WITHOUT end-flag (flags=0x00) at 0x3000.
     * Wait: fill remainder with zeroed blocks that have end-flag at 0x3040 so canonical scan differs from SpuWrite hash. */
    uint8_t fb[32];
    memset(fb, 0x22, sizeof fb);
    fb[1] = 0x00; fb[17] = 0x00;
    psx_guest_write(0x80031000u, fb, sizeof fb);
    test_cpu.r[4] = 0x3000u;
    psx_libspu_set_transfer_start_addr(&test_cpu, 0x80010000u);
    test_cpu.r[4] = 0x80031000u; test_cpu.r[5] = sizeof fb;
    psx_libspu_write(&test_cpu, 0x80010000u);

    psx_spu_direct_write_reg(0x20u, 0x3FFFu);
    psx_spu_direct_write_reg(0x22u, 0x3FFFu);
    psx_spu_direct_write_reg(0x24u, 0x1000u);
    psx_spu_direct_write_reg(0x26u, 0x3000u >> 3);
    psx_spu_direct_write_reg(0x28u, 0x000Fu);
    psx_spu_direct_write_reg(0x2Au, 0x0000u);
    psx_spu_direct_write_reg(0x188u, 0x0004u); /* KON voice 2 */
    assert(psx_audio_pack_vag_hits() == 3u);

    psx_audio_pack_unload();
    psx_spu_sink = NULL;
    printf("spu_vag_pack: ok\n");
}

/* ---- Test 5: generic external bus read/write hooks (devices.h + memory.c) --------------------- */
static uint8_t ext_sram[0x4000];
static const uint8_t ext_rom[8] = {0x11, 0x22, 0x33, 0x44, 0xAA, 0xBB, 0xCC, 0xDD};

static int test_ext_read(uint32_t physical, int size, uint32_t *out) {
    if (physical >= 0x1F080000u && physical + (uint32_t)size <= 0x1F084000u) {
        uint32_t v = 0;
        memcpy(&v, ext_sram + (physical - 0x1F080000u), (size_t)size);
        /* Deliberately set upper bits to verify memory.c masks to `size` bytes. */
        *out = v | 0xFFFF0000u * (size < 4 ? 1u : 0u);
        return 1;
    }
    if (physical >= 0x1FC00000u && physical + (uint32_t)size <= 0x1FC00008u) {
        uint32_t v = 0;
        memcpy(&v, ext_rom + (physical - 0x1FC00000u), (size_t)size);
        *out = v;
        return 1;
    }
    if (physical >= 0x1FA00000u && physical < 0x1FC00000u) {
        *out = 0xCAFEBABEu;
        return 1;
    }
    /* Return 0 for unhandled regions so stock fallbacks still work. */
    return 0;
}

static int test_ext_write(uint32_t physical, uint32_t value, int size) {
    if (physical >= 0x1F080000u && physical + (uint32_t)size <= 0x1F084000u) {
        memcpy(ext_sram + (physical - 0x1F080000u), &value, (size_t)size);
        return 1;
    }
    return 0;
}

static void test_ext_bus_hooks(void) {
    /* Default NULL: EXP1 reads 0xFFFFFFFF, BIOS reads 0, cache control works. */
    psx_ext_bus_read = NULL;
    psx_ext_bus_write = NULL;
    assert(psx_lw(&test_cpu, 0xBF080000u, 0) == 0xFFFFFFFFu);
    assert(psx_lw(&test_cpu, 0xBFC00000u, 0) == 0u);
    psx_sw(&test_cpu, 0xFFFE0130u, 0x0001E988u, 0);
    assert(psx_lw(&test_cpu, 0xFFFE0130u, 0) == 0x0001E988u);

    /* Install hooks; verify psx_memory_reset() preserves them. */
    memset(ext_sram, 0, sizeof ext_sram);
    psx_ext_bus_read = test_ext_read;
    psx_ext_bus_write = test_ext_write;
    psx_memory_reset();
    assert(psx_ext_bus_read == test_ext_read);
    assert(psx_ext_bus_write == test_ext_write);

    /* 32/16/8-bit writes & reads on 0x1F080000 (H8 shared SRAM). */
    psx_sw(&test_cpu, 0xBF080000u, 0x12345678u, 0);
    assert(psx_lw(&test_cpu, 0xBF080000u, 0) == 0x12345678u);
    assert(psx_lhu(&test_cpu, 0xBF080002u, 0) == 0x1234u);
    assert(psx_lbu(&test_cpu, 0xBF080001u, 0) == 0x56u);
    psx_sh(&test_cpu, 0xBF080010u, 0xBEEFu, 0);
    assert(psx_lhu(&test_cpu, 0xBF080010u, 0) == 0xBEEFu);
    psx_sb(&test_cpu, 0xBF080012u, 0x7Au, 0);
    assert(psx_lbu(&test_cpu, 0xBF080012u, 0) == 0x7Au);

    /* Banked ROM (0x1FA00000) and main ROM (0x1FC00000), plus guest_read from ROM. */
    assert(psx_lw(&test_cpu, 0xBFA00000u, 0) == 0xCAFEBABEu);
    assert(psx_lw(&test_cpu, 0xBFC00000u, 0) == 0x44332211u);
    uint8_t rom_copy[8] = {0};
    psx_guest_read(0xBFC00000u, rom_copy, 8);
    assert(memcmp(rom_copy, ext_rom, 8) == 0);

    /* Cache control 0xFFFE0130 still works even with external bus hooks active. */
    psx_sw(&test_cpu, 0xFFFE0130u, 0x00000804u, 0);
    assert(psx_lw(&test_cpu, 0xFFFE0130u, 0) == 0x00000804u);

    /* Unhandled EXP1 address falls through to stock 0xFFFFFFFF. */
    assert(psx_lw(&test_cpu, 0xBF000000u, 0) == 0xFFFFFFFFu);

    psx_ext_bus_read = NULL;
    psx_ext_bus_write = NULL;
    printf("ext_bus_hooks: ok\n");
}

int main(int argc, char **argv) {
    assert(argc == 5);
    test_ram_4mb();
    test_vram_2mb_cpu();
    test_disc_hook_and_xa_pack(argv[1], argv[2]);
    test_spu_vag_pack(argv[2], argv[3]);
    assert(psx_audio_pack_load(argv[2]) == 0);
    assert(psx_audio_pack_add(argv[4]) == 0);
    assert(psx_audio_pack_xa_count() == 3);
    assert(psx_audio_pack_vag_count() == 3);
    int16_t buf[4] = {0};
    psx_audio_pack_set_bgm_enabled(1);
    assert(psx_audio_pack_xa_sector(101u, 0u, 2u, 4u, buf, 2u));
    assert(buf[0] == -32768 && buf[1] == -32768);
    assert(buf[2] == 16192 && buf[3] == 16192);  /* phase .75 across a full swing */
    psx_audio_pack_unload();
    test_ext_bus_hooks();
    return 0;
}
"""

GPU_HW_2MB_PROBE_C = r"""
#define SDL_MAIN_HANDLED
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL_main.h>
#include "gpu_hw.h"

uint8_t psx_ram[PSX_RAM_MAX_SIZE];
uint32_t psx_ram_mask = PSX_RAM_SIZE - 1u;
uint64_t psx_frames;
void psx_irq_raise(unsigned bit) { (void)bit; }
void psx_schedule(psx_event_id id, uint64_t when) { (void)id; (void)when; }
void psx_note_progress(void) {}
void psx_trace_event(uint32_t pc, const char *fmt, ...) { (void)pc; (void)fmt; }
void psx_gte_set_widescreen(int num, int den) { (void)num; (void)den; }
uint64_t psx_gte_rtps_count(void) { return 0; }

static void upload_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint16_t *pix) {
    psx_gpu_gp0(0xA0000000u);
    psx_gpu_gp0((y << 16) | x);
    psx_gpu_gp0((h << 16) | w);
    uint32_t total = w * h;
    for (uint32_t i = 0; i < total; i += 2) {
        uint32_t lo = pix[i];
        uint32_t hi = (i + 1 < total) ? pix[i + 1] : 0u;
        psx_gpu_gp0(lo | (hi << 16));
    }
}

static void scene_2mb(void) {
    psx_gpu_reset();
    psx_gpu_gp1(0x03000000u); /* display enable */
    psx_gpu_gp0(0xE3000000u);
    psx_gpu_gp0(0xE407FFFFu);
    psx_gpu_gp0(0xE5000000u);

    /* Upload 8x8 4bpp texture tile (2 halfwords wide x 8 rows) at (0, 768) in upper 1 MB VRAM. */
    uint16_t tex[16];
    for (int i = 0; i < 16; i++) tex[i] = 0x1111u; /* every pixel = palette index 1 */
    upload_rect(0, 768, 2, 8, tex);

    /* Upload P1 CLUT (Y=992 -> clut=0xF800) with index 1 = red (0x001F),
     * and P2 CLUT (Y=1008 -> clut=0xFC00) with index 1 = blue (0x7C00). */
    uint16_t clut1[16] = {0}, clut2[16] = {0};
    clut1[1] = 0x001Fu;
    clut2[1] = 0x7C00u;
    upload_rect(0, 992,  16, 1, clut1);
    upload_rect(0, 1008, 16, 1, clut2);

    /* tpage = 0x0C10 (bit 11 = +512, bit 10 = draw to display, bit 4 = +256 -> Y=768, depth=0 -> 4bpp). */
    psx_gpu_gp0(0xE1000C10u);

    /* Draw 8x8 raw textured rect at (8,8) using P1 CLUT (Y=992, native red). */
    psx_gpu_gp0(0x65000000u);
    psx_gpu_gp0((8u << 16) | 8u);
    psx_gpu_gp0(((992u << 6) << 16) | 0x0000u);
    psx_gpu_gp0((8u << 16) | 8u);

    /* Draw 8x8 raw textured rect at (24,8) using P2 CLUT (Y=1008, replaced by HD green PNG if pack active!). */
    psx_gpu_gp0(0x65000000u);
    psx_gpu_gp0((8u << 16) | 24u);
    psx_gpu_gp0(((1008u << 6) << 16) | 0x0000u);
    psx_gpu_gp0((8u << 16) | 8u);
}

static int capture(psx_gpu_hw_ctx *ctx, const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) { perror(path); return 1; }
    int rc = psx_gpu_hw_write_ppm(ctx, out);
    return fclose(out) != 0 || rc != 0;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO) ||
        !SDL_GPUSupportsShaderFormats(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL, NULL)) {
        fprintf(stderr, "SDL GPU unavailable: %s\n", SDL_GetError());
        return 77;
    }
    /* Test 1: created with 2 MB VRAM already enabled. */
    psx_gpu_set_vram_2mb(1);
    scene_2mb();
    uint64_t ref_hash = psx_gpu_vram_hash();

    psx_gpu_hw_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.res_scale = 1;
    cfg.texture_pack_dir = argv[1];
    psx_gpu_hw_ctx *ctx = psx_gpu_hw_create(NULL, &cfg);
    if (!ctx) { fprintf(stderr, "GPU creation failed: %s\n", SDL_GetError()); return 1; }
    psx_gpu_hw_attach(ctx);
    scene_2mb();
    psx_gpu_hw_submit_frame(ctx);
    if (capture(ctx, "2mb_1x.ppm")) return 1;
    psx_gpu_hw_set_res_scale(ctx, 2);
    if (capture(ctx, "2mb_2x.ppm")) return 1;
    assert(psx_gpu_hw_pack_count(ctx) == 1u);
    assert(psx_gpu_hw_pack_hits(ctx) >= 2u);
    psx_gpu_hw_destroy(ctx);
    assert(psx_gpu_vram_hash() == ref_hash);

    /* Test 2: late Frame-0 upgrade (psx_gpu_hw_create while 1 MB, then psx_gpu_load_vram 1 MB
     * followed by psx_gpu_set_vram_2mb(1) inside psx_game_init(), exact play.c order). */
    psx_gpu_set_vram_2mb(0);
    psx_gpu_hw_ctx *ctx_late = psx_gpu_hw_create(NULL, &cfg);
    if (!ctx_late) { fprintf(stderr, "GPU late creation failed: %s\n", SDL_GetError()); return 1; }
    psx_gpu_hw_attach(ctx_late);
    psx_gpu_reset();
    static uint16_t init_vram[1024 * 512];
    memset(init_vram, 0, sizeof init_vram);
    /* Yellow pixel (0x03FF) at display (40, 10) from 1 MB --vram-in before game enables 2 MB. */
    init_vram[10u * 1024u + 40u] = 0x03FFu;
    psx_gpu_load_vram(init_vram);
    /* Now psx_game_init() switches to 2 MB VRAM! */
    psx_gpu_set_vram_2mb(1);
    psx_gpu_gp1(0x03000000u);
    psx_gpu_gp0(0xE3000000u);
    psx_gpu_gp0(0xE407FFFFu);
    psx_gpu_gp0(0xE5000000u);
    uint16_t tex[16];
    for (int i = 0; i < 16; i++) tex[i] = 0x1111u;
    upload_rect(0, 768, 2, 8, tex);
    uint16_t clut1[16] = {0}, clut2[16] = {0};
    clut1[1] = 0x001Fu;
    clut2[1] = 0x7C00u;
    upload_rect(0, 992,  16, 1, clut1);
    upload_rect(0, 1008, 16, 1, clut2);
    psx_gpu_gp0(0xE1000C10u);
    psx_gpu_gp0(0x65000000u); psx_gpu_gp0((8u << 16) | 8u);
    psx_gpu_gp0(((992u << 6) << 16) | 0u); psx_gpu_gp0((8u << 16) | 8u);
    psx_gpu_gp0(0x65000000u); psx_gpu_gp0((8u << 16) | 24u);
    psx_gpu_gp0(((1008u << 6) << 16) | 0u); psx_gpu_gp0((8u << 16) | 8u);
    psx_gpu_hw_submit_frame(ctx_late);
    if (capture(ctx_late, "2mb_late_f0.ppm")) return 1;
    assert(psx_gpu_hw_pack_hits(ctx_late) >= 2u);
    psx_gpu_hw_destroy(ctx_late);

    /* Test 3: mid-run Frame-1 upgrade (frame 0 rendered in 1 MB mode, frame 1 switches to 2 MB without reset). */
    psx_gpu_set_vram_2mb(0);
    psx_gpu_hw_ctx *ctx_mid = psx_gpu_hw_create(NULL, &cfg);
    if (!ctx_mid) { fprintf(stderr, "GPU mid creation failed: %s\n", SDL_GetError()); return 1; }
    psx_gpu_hw_attach(ctx_mid);
    psx_gpu_reset();
    psx_gpu_gp1(0x03000000u);
    psx_gpu_gp0(0xE3000000u); psx_gpu_gp0(0xE407FFFFu); psx_gpu_gp0(0xE5000000u);
    uint16_t cyan = 0x7FE0u;
    upload_rect(40, 10, 1, 1, &cyan);
    psx_gpu_hw_submit_frame(ctx_mid);
    psx_gpu_hw_step(ctx_mid, 0); /* frame 0 replayed while ctx_mid->vram_h == 512 */
    /* Frame 1: upgrade to 2 MB VRAM without reset, upload & draw upper-VRAM tile! */
    psx_gpu_set_vram_2mb(1);
    upload_rect(0, 768, 2, 8, tex);
    upload_rect(0, 992, 16, 1, clut1);
    psx_gpu_gp0(0xE1000C10u);
    psx_gpu_gp0(0x65000000u); psx_gpu_gp0((8u << 16) | 8u);
    psx_gpu_gp0(((992u << 6) << 16) | 0u); psx_gpu_gp0((8u << 16) | 8u);
    psx_gpu_hw_submit_frame(ctx_mid);
    if (capture(ctx_mid, "2mb_mid_f1.ppm")) return 1;
    psx_gpu_hw_destroy(ctx_mid);

    SDL_Quit();
    return 0;
}
"""


@unittest.skipUnless(CC, "needs a C11 compiler")
class System12Extensions(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="psyq-sys12-")
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.work = Path(cls.tmp.name)
        cls.common = [CC, "-std=c11", "-O1", "-fwrapv", "-fno-strict-aliasing", *EXTRA_FLAGS, "-I", str(RT)]
        sources = [RT / f for f in RUNTIME]
        subprocess.run([*cls.common, "-c", *sources], cwd=cls.work, check=True, timeout=120)
        cls.objects = [*cls.work.glob("*.o"), *cls.work.glob("*.obj")]

    def test_ram_4mb_vram_2mb_disc_hook_and_audio_pack(self):
        # 1. Create synthetic backing disc image (120 sectors filled with 0x33).
        disc = self.work / "disc.bin"
        disc.write_bytes(b"\x33" * (2352 * 120))

        # 2. Create audio pack directory with XA tracks and VAG replacements.
        pack_dir = self.work / "audio_pack"
        pack_dir.mkdir()
        dump_dir = self.work / "audio_dump"

        # XA exact LBA 500 f1 c2: stereo 44.1 kHz (+8000 L, -8000 R) with extra JUNK chunk!
        samples = [8000, -8000] * 4096
        samples[1216:1218] = [7000, -7000]  # frame 608, first frame after two sectors and wrap
        write_wav(pack_dir / "xa_500_f1_c2.wav", samples, channels=2, rate=44100,
                  extra_chunk=b"TESTJUNKCHUNK")
        # XA fallback f1 c3: mono 22050 Hz (+4000) -> tests mono + resampling!
        write_wav(pack_dir / "xa_f1_c3.wav", [4000] * 2048, channels=1, rate=22050)

        # VAG0 canonical bytes (48 bytes matching test_spu_vag_pack).
        vag0 = bytearray(48)
        vag0[16], vag0[17], vag0[18] = 0x0C, 0x00, 0xAA
        vag0[32], vag0[33], vag0[34] = 0x0C, 0x01, 0xBB
        h0 = fnv1a64(bytes(vag0))
        write_wav(pack_dir / f"vag_{h0:016x}.wav", [12000] * 256, channels=1, rate=44100)

        # VAG1 canonical bytes with _r11025 rate compensation!
        vag1 = bytearray(48)
        vag1[16], vag1[17], vag1[18] = 0x0C, 0x00, 0xCC
        vag1[32], vag1[33], vag1[34] = 0x0C, 0x01, 0xDD
        h1 = fnv1a64(bytes(vag1))
        write_wav(pack_dir / f"vag_{h1:016x}_r11025.wav", [-10000] * 200, channels=1, rate=44100)

        # Fallback SpuWrite buffer hash (32 bytes of 0x22 with flags cleared at offsets 1 and 17).
        fb = bytearray([0x22] * 32)
        fb[1] = 0x00
        fb[17] = 0x00
        hfb = fnv1a64(bytes(fb))
        write_wav(pack_dir / f"vag_{hfb:016x}.wav", [6000] * 128, channels=1, rate=44100)

        # 3. Compile and run probe.
        probe_c = self.work / "sys12_probe.c"
        probe_c.write_text(UNIT_PROBE_C)
        binary = self.work / ("sys12_probe" + EXE)
        subprocess.run([*self.common, str(probe_c), *self.objects, "-o", str(binary)],
                       cwd=self.work, check=True, timeout=60)
        music = self.work / "mix"
        music.mkdir()
        write_wav(music / "xa_f2_c4.wav", [-32768, 32512], channels=1, rate=33075)
        res = subprocess.run([str(binary), str(disc), str(pack_dir), str(dump_dir), str(music)],
                             cwd=self.work, capture_output=True, text=True, timeout=30)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("ram_4mb: ok", res.stdout)
        self.assertIn("vram_2mb_cpu: ok", res.stdout)
        self.assertIn("disc_hook_and_xa_pack: ok", res.stdout)
        self.assertIn("spu_vag_pack: ok", res.stdout)
        self.assertIn("ext_bus_hooks: ok", res.stdout)

        # Verify --dump-audio wrote the exact canonical VAG file for VAG0!
        dumped_vag0 = dump_dir / f"vag_{h0:016x}.vag"
        self.assertTrue(dumped_vag0.exists(), "expected dumped VAG file")
        self.assertEqual(dumped_vag0.read_bytes(), bytes(vag0))

    def test_vram_2mb_gpu_hw_and_hd_texpack(self):
        env = os.environ.copy()
        if WINDOWS:
            if not env.get("SDL3_DIR"):
                self.skipTest("set SDL3_DIR to the SDL3 development folder")
            sdl = Path(env["SDL3_DIR"]).resolve()
            lib = sdl / "lib" / "x64"
            shutil.copyfile(lib / "SDL3.dll", self.work / "SDL3.dll")
            flags = ["-I", str(sdl / "include"), str(lib / "SDL3.lib")]
        else:
            if not shutil.which("pkg-config"):
                self.skipTest("needs pkg-config and SDL3")
            chk = subprocess.run(["pkg-config", "--cflags", "--libs", "sdl3"],
                                 text=True, capture_output=True, timeout=15)
            if chk.returncode:
                self.skipTest("needs the SDL3 development package")
            flags = shlex.split(chk.stdout)
            env.setdefault("SDL_VIDEO_DRIVER", "offscreen")

        # Compute exact gpu_hw.c texture hash for the 8x8 4bpp tile at (0,768) with P2 CLUT at Y=1008 (blue 0x7C00).
        hdr = struct.pack("<HHB", 8, 8, 0)
        decoded = struct.pack("<64H", *([0x7C00] * 64))
        p2_hash = fnv1a64(hdr + decoded)

        # Write a minimal valid 8x8 solid-green RGBA PNG using a tiny zlib helper.
        import zlib

        def png_chunk(tag: bytes, payload: bytes) -> bytes:
            return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)

        raw_rows = b"".join(b"\x00" + b"\x00\xff\x00\xff" * 8 for _ in range(8))
        green_png = (b"\x89PNG\r\n\x1a\n"
                     + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 8, 8, 8, 6, 0, 0, 0))
                     + png_chunk(b"IDAT", zlib.compress(raw_rows))
                     + png_chunk(b"IEND", b""))
        tex_dir = self.work / "texpack_2mb"
        tex_dir.mkdir(exist_ok=True)
        (tex_dir / f"{p2_hash:016x}_8x8.png").write_bytes(green_png)

        probe_c = self.work / "gpu_hw_2mb_probe.c"
        probe_c.write_text(GPU_HW_2MB_PROBE_C)
        binary = self.work / ("gpu_hw_2mb_probe" + EXE)
        subprocess.run([CC, "-std=c11", "-O2", *EXTRA_FLAGS, "-I", str(RT),
                        str(probe_c), str(RT / "gpu.c"), str(RT / "gpu_hw.c"), str(RT / "png_io.c"),
                        *flags, "-o", str(binary)],
                       cwd=self.work, check=True, timeout=120)
        res = subprocess.run([str(binary), str(tex_dir)], cwd=self.work, env=env,
                             capture_output=True, text=True, timeout=45)
        if res.returncode == 77:
            self.skipTest(res.stderr.strip())
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

        for scale in (1, 2):
            fmt, dims, depth, rgb = (self.work / f"2mb_{scale}x.ppm").read_bytes().split(b"\n", 3)
            w, h = 256 * scale, 240 * scale
            self.assertEqual((fmt, dims, depth, len(rgb)), (b"P6", f"{w} {h}".encode(), b"255", w * h * 3))
            # (8,8) uses P1 CLUT at Y=992 -> native red (ff0000).
            # (24,8) uses P2 CLUT at Y=1008 -> replaced by HD green PNG (00ff00) at 1x!
            # (Note: at 2x after scale change, full_blit reconstructs from native 15-bit VRAM -> blue 0000ff.)
            for x, expected in [(10, "ff0000"), (26, "00ff00" if scale == 1 else "0000ff")]:
                at = 3 * scale * (w * 10 + x)
                self.assertEqual(rgb[at:at + 3].hex(), expected, f"2MB GPU HW {scale}x at ({x},10)")

        # Verify late Frame-0 upgrade (exact play.c + psx_game_init order): 1 MB --vram-in pixel AND 2nd-MB draws intact!
        fmt, dims, depth, rgb = (self.work / "2mb_late_f0.ppm").read_bytes().split(b"\n", 3)
        self.assertEqual((fmt, dims, depth, len(rgb)), (b"P6", b"256 240", b"255", 256 * 240 * 3))
        for x, expected in [(10, "ff0000"), (26, "00ff00"), (40, "ffff00")]:
            at = 3 * (256 * 10 + x)
            self.assertEqual(rgb[at:at + 3].hex(), expected, f"2MB GPU HW late f0 at ({x},10)")

        # Verify mid-run Frame-1 upgrade preserves Frame-0 1st-MB cyan pixel AND renders Frame-1 2nd-MB red tile!
        fmt, dims, depth, rgb = (self.work / "2mb_mid_f1.ppm").read_bytes().split(b"\n", 3)
        self.assertEqual((fmt, dims, depth, len(rgb)), (b"P6", b"256 240", b"255", 256 * 240 * 3))
        for x, expected in [(10, "ff0000"), (40, "00ffff")]:
            at = 3 * (256 * 10 + x)
            self.assertEqual(rgb[at:at + 3].hex(), expected, f"2MB GPU HW mid f1 at ({x},10)")

    def test_headless_cli_flags_and_defaults(self):
        cli_dir = self.work / "cli"
        cli_dir.mkdir(exist_ok=True)
        loop = Asm(BASE)
        loop.label("main")
        loop.addiu(V0, V0, 1)
        loop.j("main")
        loop.nop()
        (cli_dir / "loop.exe").write_bytes(loop.exe("main"))
        subprocess.run([sys.executable, "-B", str(ROOT / "recomp/psxrecomp.py"), "loop.exe", "--out", "."],
                       cwd=cli_dir, check=True, stdout=subprocess.DEVNULL, timeout=30)
        net_obj = cli_dir / "net.o"
        subprocess.run([*self.common, "-c", str(RT / "net.c"), "-o", str(net_obj)],
                       cwd=cli_dir, check=True, timeout=60)
        libs = ["-lws2_32"] if WINDOWS else []
        headless = cli_dir / ("headless" + EXE)
        subprocess.run([*self.common, str(RT / "headless.c"), str(RT / "game_none.c"),
                        *map(str, cli_dir.glob("recomp_*.c")), str(net_obj), *map(str, self.objects),
                        *libs, "-o", str(headless)],
                       cwd=cli_dir, check=True, timeout=60)

        # 1. Default mode: 2 MB RAM dump, 1 MB VRAM dump.
        r_def = subprocess.run([str(headless), "loop.exe", "--frames", "2",
                                "--ram", "ram_2mb.bin", "--vram-out", "vram_1mb.bin"],
                               cwd=cli_dir, capture_output=True, text=True, timeout=15)
        self.assertEqual(r_def.returncode, 6, r_def.stderr)
        self.assertEqual((cli_dir / "ram_2mb.bin").stat().st_size, 2 * 1024 * 1024)
        self.assertEqual((cli_dir / "vram_1mb.bin").stat().st_size, 1 * 1024 * 1024)

        # 2. Capacity flags after --poke still choose 4 MiB of RAM and 2 MiB of VRAM.
        ap = cli_dir / "ap"
        ap.mkdir(exist_ok=True)
        write_wav(ap / "xa_f1_c0.wav", [1000] * 128, channels=1, rate=44100)
        r_s12 = subprocess.run([str(headless), "loop.exe", "--frames", "2",
                                "--poke", "1:0x80210000=0xCAFEBABE", "--ram-4mb", "--vram-2mb",
                                "--audio-pack", str(ap), "--ram", "ram_4mb.bin", "--vram-out", "vram_2mb.bin",
                                "--report", "report.txt"],
                               cwd=cli_dir, capture_output=True, text=True, timeout=15)
        self.assertEqual(r_s12.returncode, 6, r_s12.stderr)
        ram4 = (cli_dir / "ram_4mb.bin").read_bytes()
        self.assertEqual(len(ram4), 4 * 1024 * 1024)
        self.assertEqual((cli_dir / "vram_2mb.bin").stat().st_size, 2 * 1024 * 1024)
        self.assertEqual(struct.unpack_from("<I", ram4, 0x210000)[0], 0xCAFEBABE)
        self.assertNotEqual(struct.unpack_from("<I", ram4, 0x010000)[0], 0xCAFEBABE)
        self.assertIn("audio pack: 0 VAGs (0 hits), 1 XA tracks", (cli_dir / "report.txt").read_text())

        # 3. The target profile must match the individual switches, including in agent mode.
        def run(*flags):
            return subprocess.run([str(headless), "loop.exe", "--frames", "2", *flags],
                                  cwd=cli_dir, capture_output=True, text=True, timeout=15)

        poke = ["--poke", "1:0x80210000=0xCAFEBABE"]
        result = run(*poke, "--target", "system12", "--ram", "board.ram", "--vram-out", "board.vram",
                     "--report", "board.txt")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertIn("target: system12 (4096 KiB RAM, 2048 KiB VRAM)", (cli_dir / "board.txt").read_text())
        self.assertEqual((cli_dir / "board.ram").read_bytes(), ram4)
        self.assertEqual((cli_dir / "board.vram").read_bytes(), (cli_dir / "vram_2mb.bin").read_bytes())
        self.assertEqual(run("--target", "psx").returncode, 6)
        for flags in [poke, [*poke, "--target", "psx"], [*poke, "--report", "--ram-4mb"],
                      ["--target", "xyz"], ["--target", "system12", "--target", "psx"]]:
            with self.subTest(flags=flags):
                self.assertEqual(run(*flags).returncode, 64)
        with Agent(headless, cli_dir / "loop.exe", target="system12") as agent:
            agent.poke(0x80210000, 0xDEADC0DE)
            self.assertEqual(agent.peek(0x80210000), [0xDEADC0DE])
            self.assertEqual(len(agent.ram()), 4 * 1024 * 1024)
        with self.assertRaises(ValueError):
            Agent(headless, cli_dir / "loop.exe", target="xyz")

        # A segment cannot spill out of the selected physical RAM.
        for field, value in [(0x1C, 0xFFFFFFFF), (0x28, 0x803FFFFC)]:
            data = bytearray((cli_dir / "loop.exe").read_bytes())
            struct.pack_into("<I", data, field, value)
            if field == 0x28:
                struct.pack_into("<I", data, 0x2C, 8)
            (cli_dir / "oversize.exe").write_bytes(data)
            bad = subprocess.run([str(headless), "oversize.exe", "--target", "system12", "--frames", "2"],
                                 cwd=cli_dir, capture_output=True, timeout=15)
            self.assertEqual(bad.returncode, 70, bad.stderr)

        # 4. Missing --audio-pack directory returns PSX_RUN_ERROR (70).
        r_bad = subprocess.run([str(headless), "loop.exe", "--frames", "1",
                                "--audio-pack", str(cli_dir / "does_not_exist")],
                               cwd=cli_dir, capture_output=True, text=True, timeout=15)
        self.assertEqual(r_bad.returncode, 70, r_bad.stderr)


if __name__ == "__main__":
    unittest.main()
