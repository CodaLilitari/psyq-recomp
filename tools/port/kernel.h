/* The BIOS functions that only work on memory, for calls that are watched or played again: what they read and write is
 * seen like the game's own, so they are no end of a stretch. Nor is printf, which nobody hears. By their descriptions in psx-spx, "BIOS String Functions"
 * and "BIOS Memory Fill/Copy/Compare", as runtime/bios.c has them.
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#ifndef PORT_KERNEL_H
#define PORT_KERNEL_H

#include "psx.h"

static uint32_t kernel_length(psx_cpu *c, uint32_t s) {
    uint32_t n = 0;
    while (psx_lbu(c, s + n, 0)) n++;
    return n;
}

/* 0 if it is none of them */
static int kernel_memory(psx_cpu *c, uint32_t function) {
    uint32_t a = c->r[4], b = c->r[5], n = c->r[6], i = 0, result = a;
    switch (function) {
    case 0x15: case 0x19:                                                           /* strcat, strcpy */
        if (function == 0x15) a += kernel_length(c, a);
        do psx_sb(c, a + i, psx_lbu(c, b + i, 0), 0); while (psx_lbu(c, b + i++, 0));
        break;
    case 0x16: {                                                                   /* strncat */
        a += kernel_length(c, a);
        while (i < n) {
            uint32_t x = psx_lbu(c, b + i, 0);
            if (!x) break;
            psx_sb(c, a + i, x, 0);
            ++i;
        }
        psx_sb(c, a + i, 0, 0);
        break;
    }
    case 0x17: case 0x18:                                                           /* strcmp, strncmp */
        result = 0;
        for (; function == 0x17 || i < n; i++) {
            uint32_t x = psx_lbu(c, a + i, 0), y = psx_lbu(c, b + i, 0);
            if (x != y) { result = x - y; break; }
            if (!x) break;
        }
        break;
    case 0x1A: {                                                                    /* strncpy */
        uint32_t x = 1;
        for (; i < n; i++) {
            if (x) x = psx_lbu(c, b + i, 0);
            psx_sb(c, a + i, x, 0);
        }
        break;
    }
    case 0x1B: result = kernel_length(c, a); break;                                 /* strlen */
    case 0x1E:                                                                      /* strchr */
        for (result = 0;; i++) {
            uint32_t x = psx_lbu(c, a + i, 0);
            if (x == (b & 0xFF)) { result = a + i; break; }
            if (!x) break;
        }
        break;
    case 0x24: {                                                                    /* strstr */
        uint32_t length = kernel_length(c, b);
        for (result = length ? 0 : a; !result && psx_lbu(c, a + i, 0); i++) {
            uint32_t j = 0;
            while (j < length && psx_lbu(c, a + i + j, 0) == psx_lbu(c, b + j, 0)) j++;
            if (j == length) result = a + i;
        }
        break;
    }
    case 0x28: for (; i < b; i++) psx_sb(c, a + i, 0, 0); break;                    /* bzero */
    case 0x29: case 0x2D:                                                           /* bcmp, memcmp */
        for (result = 0; i < n; i++) {
            uint32_t x = psx_lbu(c, a + i, 0), y = psx_lbu(c, b + i, 0);
            if (x != y) { result = x - y; break; }
        }
        break;
    case 0x2A: for (; i < n; i++) psx_sb(c, a + i, psx_lbu(c, b + i, 0), 0); break; /* memcpy */
    case 0x2B: for (; i < n; i++) psx_sb(c, a + i, b, 0); break;                    /* memset */
    case 0x2C:                                                                      /* memmove */
        if (a - b >= n) for (; i < n; i++) psx_sb(c, a + i, psx_lbu(c, b + i, 0), 0);
        else for (i = n; i > 0; i--) psx_sb(c, a + i - 1, psx_lbu(c, b + i - 1, 0), 0);
        break;
    case 0x2E:                                                                      /* memchr */
        for (result = 0; i < n; i++) if (psx_lbu(c, a + i, 0) == (b & 0xFF)) { result = a + i; break; }
        break;
    case 0x3F: result = 0; break;                                                   /* printf */
    default: return 0;
    }
    c->r[2] = result;
    return 1;
}

/* How many arguments of the others count, from a0 on */
static inline unsigned kernel_arguments(uint32_t physical, uint32_t function) {
    if (physical == 0xA0) return function == 0x2F || function == 0x44 || function == 0xA0 ? 0 : function == 0x39 ? 2 : 1;
    if (physical == 0xB0) return function == 0x08 ? 4 : function == 0x07 ? 2 : function >= 0x13 && function <= 0x19 ? 0 : 1;
    return 0;
}

/* exit, WarmBoot and SystemError do not come back. */
static inline int kernel_ends(uint32_t physical, uint32_t function) {
    return (physical == 0xA0 && (function == 0x06 || function == 0xA0 || function == 0xA1)) || (physical == 0xB0 && function == 0x38);
}

#endif
