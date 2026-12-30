"""Send owned PCM samples through the real block mixer and capture its stereo output."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from cc import CC, EXE, EXTRA_FLAGS  # noqa: E402

PROBE = r"""
#include <stdio.h>
#include <stdlib.h>
#include "audio_pack.h"
#include "devices.h"

void psx_audio_pack_spu_reset(void) {}
void psx_audio_pack_note_spu_write(uint32_t a, const uint8_t *b, uint32_t c) {}
const psx_wav_data *psx_audio_pack_lookup_vag(const uint8_t *a, uint32_t b, uint64_t *c, int *d) { return NULL; }
void psx_irq_raise(unsigned bit) {}
void psx_schedule(psx_event_id id, uint64_t when) {}

static int left, right;
static void capture(const int16_t *stereo, unsigned pairs) {
    left = stereo[2 * pairs - 2];
    right = stereo[2 * pairs - 1];
}
static void block(psx_cpu *cpu) {
    cpu->cycles += 32 * 768;
    psx_spu_event(cpu, cpu->cycles);
    printf("%d %d\n", left, right);
}

int main(void) {
    psx_cpu cpu = {0};
    const int16_t sample[] = {30000, -30000};
    psx_spu_reset();
    psx_spu_sink = capture;
    psx_spu_enable_cd_audio();
    for (int i = 0; i < 3; ++i)
        if (!psx_sound_play(sample, 1, 2, 44100, 0x3fff, 0x3fff, 1)) return 1;
    block(&cpu);
    psx_sound_silence();
    block(&cpu);
    int16_t cd[2 * 128];
    for (int i = 0; i < 2 * 128; ++i) cd[i] = i < 128 ? 10000 : i < 192 ? 6000 : -2000;
    psx_spu_cd_samples(cd, 128, 44100);
    int sound = psx_sound_play(sample, 1, 2, 44100, 0x2000, 0, 1);
    block(&cpu);
    psx_sound_solo(1);
    block(&cpu);
    psx_sound_solo(0);
    block(&cpu);
    block(&cpu);
    if (!psx_sound_playing(sound)) return 2;
    psx_sound_solo(1);
    psx_spu_direct_write_reg(0x1aa, 0);
    block(&cpu);
    return 0;
}
"""


@unittest.skipUnless(CC, "a C11 compiler is needed")
class NativeSound(unittest.TestCase):
    def test_master_volume_does_not_invert_loud_sounds(self):
        runtime = HERE.parent / "runtime"
        with tempfile.TemporaryDirectory() as tmp:
            source, program = Path(tmp) / "sounds.c", Path(tmp) / ("sounds" + EXE)
            source.write_text(PROBE)
            subprocess.run([CC, "-std=c11", "-O2", *EXTRA_FLAGS, "-I", str(runtime),
                            str(source), str(runtime / "spu.c"), "-o", str(program)], check=True, timeout=60)
            actual = subprocess.check_output([str(program)], text=True, timeout=10)
            self.assertEqual(actual.splitlines(), [
                "32767 -32768", "0 0",    # clip with the original polarity
                "19998 4999", "14999 0",   # CD plus a panned sound, then the sound on its own
                "17998 2999", "13999 -1000",  # CD continued while soloed
                "0 0",                     # master mute also mutes solo
            ])
