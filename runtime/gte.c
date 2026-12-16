/* psyq-recomp runtime: the GTE (COP2) register file.
 *
 * Register transfers follow psx-spx, "GTE Registers": which registers read back sign- or
 * zero-extended, the SXY FIFO, IRGB/ORGB, LZCS/LZCR and FLAG's summary bit. The commands
 * themselves (RTPS, MVMVA, ...) are not written yet: the first one a program runs stops it
 * and says which, so the run shows when the GTE is needed.
 */
#include "runtime.h"

static const char *command_name(uint32_t command) {
    switch (command & 0x3F) {
    case 0x01: return "RTPS"; case 0x06: return "NCLIP"; case 0x0C: return "OP"; case 0x10: return "DPCS";
    case 0x11: return "INTPL"; case 0x12: return "MVMVA"; case 0x13: return "NCDS"; case 0x14: return "CDP";
    case 0x16: return "NCDT"; case 0x1B: return "NCCS"; case 0x1C: return "CC"; case 0x1E: return "NCS";
    case 0x20: return "NCT"; case 0x28: return "SQR"; case 0x29: return "DCPL"; case 0x2A: return "DPCT";
    case 0x2D: return "AVSZ3"; case 0x2E: return "AVSZ4"; case 0x30: return "RTPT"; case 0x3D: return "GPF";
    case 0x3E: return "GPL"; case 0x3F: return "NCCT";
    }
    return "?";
}

static uint32_t sext16(uint32_t v) { return (uint32_t)(int32_t)(int16_t)v; }

static int32_t clamp(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

uint32_t gte_read_data(psx_cpu *c, int reg) {
    uint32_t *d = c->gte_data;
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        return sext16(d[reg]);
    case 7: case 16: case 17: case 18: case 19:
        return d[reg] & 0xFFFFu;
    case 15:
        return d[14];                                  /* SXYP reads as SXY2 */
    case 28: case 29: {                                /* IRGB and ORGB both read the saturated IR1..3 / 80h */
        uint32_t r = (uint32_t)clamp((int16_t)d[9] >> 7, 0, 0x1F);
        uint32_t g = (uint32_t)clamp((int16_t)d[10] >> 7, 0, 0x1F);
        uint32_t b = (uint32_t)clamp((int16_t)d[11] >> 7, 0, 0x1F);
        return r | (g << 5) | (b << 10);
    }
    default:
        return d[reg];
    }
}

void gte_write_data(psx_cpu *c, int reg, uint32_t value) {
    uint32_t *d = c->gte_data;
    switch (reg) {
    case 15:                                           /* SXYP: push the screen XY FIFO */
        d[12] = d[13]; d[13] = d[14]; d[14] = value;
        return;
    case 28:                                           /* IRGB: sets IR1..3 from 5-bit fields */
        d[28] = value & 0x7FFFu;
        d[9] = (value & 0x1F) << 7;
        d[10] = ((value >> 5) & 0x1F) << 7;
        d[11] = ((value >> 10) & 0x1F) << 7;
        return;
    case 29:                                           /* ORGB is read-only */
        return;
    case 30: {                                         /* LZCS: LZCR counts leading bits equal to bit 31 */
        d[30] = value;
        uint32_t v = (value & 0x80000000u) ? ~value : value;
        uint32_t n = 0;
        while (n < 32 && !(v & (0x80000000u >> n))) n++;
        d[31] = n;
        return;
    }
    case 31:                                           /* LZCR is read-only */
        return;
    default:
        d[reg] = value;
    }
}

uint32_t gte_read_ctrl(psx_cpu *c, int reg) {
    uint32_t *k = c->gte_ctrl;
    switch (reg) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30:
        return sext16(k[reg]);                         /* H (26) reads sign-extended too (psx-spx) */
    default:
        return k[reg];
    }
}

void gte_write_ctrl(psx_cpu *c, int reg, uint32_t value) {
    if (reg == 31) {
        value &= 0x7FFFF000u;
        if (value & 0x7F87E000u) value |= 0x80000000u;
    }
    c->gte_ctrl[reg] = value;
}

void gte_command(psx_cpu *c, uint32_t command, uint32_t pc) {
    c->pc = pc;
    psx_stop(PSX_STOP_MISSING, pc, "GTE command %s (%07x) in function %08x: GTE commands are not written yet",
             command_name(command), command, psx_function_owner(pc));
}
