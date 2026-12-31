/* psyq-recomp runtime: PSY-Q's libpress in C (psyq.h), as far as it only unpacks: from the bits of a movie's frame to the codes
 * that the MDEC takes. What reaches the MDEC is in libpress.c.
 *
 * The format is in psx-spx, "CDROM File Video BS Compression Headers", "... DC Values" and "... AC Values", with the codes that
 * are below. They are MPEG-1's. What the library does with bits that mean nothing was watched from outside.
 */
#include "port.h"
#include "psyq.h"

enum { END_OF_BLOCK = 0xFE00, BLOCKS = 6 };             /* of a macroblock: one for Cr, one for Cb, and four for the light */

/* Halfwords, the highest bit first. In a scrambled movie each of them is XORed with the key. */
typedef struct stream { const uint16_t *next; uint64_t bits; unsigned count, exhausted; uint16_t key; } stream;

/* The next bits, 32 at most */
static uint32_t peek(stream *s, unsigned count) {
    for (; s->count < count; s->count += 16) {
        if (s->next == (const uint16_t *)(const void *)(psx_ram + psx_ram_size())) {
            s->count = count;   /* zero-fill the final partial code only */
            s->exhausted = 1;
            break;
        }
        s->bits |= (uint64_t)(uint16_t)(*s->next++ ^ s->key) << (48 - s->count);
    }
    return (uint32_t)(s->bits >> (64 - count));
}
static uint32_t take(stream *s, unsigned count) {
    uint32_t bits = peek(s, count);
    s->bits <<= count;
    s->count -= count;
    return bits;
}

/* ---- the numbers of a block ---------------------------------------------------------------------------------------------- */

/* Codes that begin alike and go on with `more` bits, which say what is meant: how many zeros come first, times 400h, and the
 * number after them. One more bit makes it negative. */
typedef struct group { uint8_t length, more; uint16_t begins, means[16]; } group;
static const group groups[] = {
    {2, 0, 3, {0x0001}},
    {3, 0, 3, {0x0401}},
    {3, 1, 2, {0x0002, 0x0801}},
    {4, 1, 3, {0x1001, 0x0C01}},
    {5, 0, 5, {0x0003}},
    {5, 3, 4, {0x3401, 0x0006, 0x3001, 0x2C01, 0x0C02, 0x0403, 0x0005, 0x2801}},
    {4, 2, 1, {0x1C01, 0x1801, 0x0402, 0x1401}},
    {5, 2, 1, {0x0802, 0x2401, 0x0004, 0x2001}},
    {7, 3, 1, {0x4001, 0x1402, 0x0007, 0x0803, 0x0404, 0x3C01, 0x3801, 0x1002}},
    {8, 4, 1, {0x000B, 0x2002, 0x1003, 0x000A, 0x0804, 0x1C02, 0x5401, 0x5001,
               0x0009, 0x4C01, 0x4801, 0x0405, 0x0C03, 0x0008, 0x1802, 0x4401}},
    {9, 4, 1, {0x2802, 0x2402, 0x1403, 0x0C04, 0x0805, 0x0407, 0x0406, 0x000F,
               0x000E, 0x000D, 0x000C, 0x6801, 0x6401, 0x6001, 0x5C01, 0x5801}},
    {10, 4, 1, {0x001F, 0x001E, 0x001D, 0x001C, 0x001B, 0x001A, 0x0019, 0x0018,
                0x0017, 0x0016, 0x0015, 0x0014, 0x0013, 0x0012, 0x0011, 0x0010}},
    {11, 4, 1, {0x0028, 0x0027, 0x0026, 0x0025, 0x0024, 0x0023, 0x0022, 0x0021,
                0x0020, 0x040E, 0x040D, 0x040C, 0x040B, 0x040A, 0x0409, 0x0408}},
    {12, 4, 1, {0x0412, 0x0411, 0x0410, 0x040F, 0x1803, 0x4002, 0x3C02, 0x3802,
                0x3402, 0x3002, 0x2C02, 0x7C01, 0x7801, 0x7401, 0x7001, 0x6C01}},
};
enum { GROUPS = sizeof groups / sizeof groups[0] };

/* The next code for the MDEC. Gives 0 if that is the end of the block. */
static int next_code(stream *s, uint16_t *code) {
    enum { END_BITS = 2, END = 2, ESCAPE_BITS = 6, ESCAPE = 1, ZERO_BITS = 8 };
    if (peek(s, END_BITS) == END) {
        take(s, END_BITS);
        *code = END_OF_BLOCK;
        return 0;
    }
    if (peek(s, ESCAPE_BITS) == ESCAPE) {
        take(s, ESCAPE_BITS);
        *code = (uint16_t)take(s, 16);
        return 1;
    }
    for (int i = 0; i < GROUPS; i++) {
        const group *g = &groups[i];
        if (peek(s, g->length) != g->begins) continue;
        uint32_t found = take(s, g->length + g->more + 1u), means = g->means[found >> 1 & ((1u << g->more) - 1u)];
        *code = (uint16_t)(found & 1 ? (means & 0xFC00) | (-means & 0x3FF) : means);
        return 1;
    }
    take(s, ZERO_BITS);                                 /* 12 zeros or more mean nothing. The library makes one 0 of 8 of them. */
    *code = 0;
    return 1;
}

/* ---- the level of a block -------------------------------------------------------------------------------------------------- */

/* Since version 3 it is told by how much it differs from that of the last block of its kind: how many bits the difference has,
 * which is one of nine codes, and those bits. If the first of them is 0, it is negative. */
static int32_t next_difference(stream *s, int is_light) {
    static const struct { uint8_t length, code; } sizes[2][9] = {
        {{2, 0}, {2, 1}, {2, 2}, {3, 6}, {4, 14}, {5, 30}, {6, 62}, {7, 126}, {8, 254}},
        {{3, 4}, {2, 0}, {2, 1}, {3, 5}, {3, 6}, {4, 14}, {5, 30}, {6, 62}, {7, 126}},
    };
    for (unsigned bits = 0; bits < 9; bits++) {
        if (peek(s, sizes[is_light][bits].length) != sizes[is_light][bits].code) continue;
        take(s, sizes[is_light][bits].length);
        if (!bits) return 0;
        int32_t number = (int32_t)take(s, bits);
        return number >> (bits - 1) ? number : number - (1 << bits) + 1;
    }
    return 0;                                           /* no such code: the library leaves the bits to what comes next */
}

/* ---- a frame ------------------------------------------------------------------------------------------------------------ */

enum { WORDS, COMMAND, SCALE, VERSION, HEAD };
/* What follows the codes: ends of blocks up to the number that the head tells the MDEC, or 64 of them, from the next whole word on
 * or at once */
enum ending { AS_TOLD, BLOCK_OF_WORDS, BLOCK_AT_ONCE };

/* `version` is 0 where the head says it */
static void unpack(const uint16_t *frame, uint16_t *codes, enum ending ending, int version, uint16_t key) {
    enum { LEVEL_BITS = 10 };
    const uint16_t *const end_of_memory = (const uint16_t *)(const void *)(psx_ram + psx_ram_size());
    if (frame > end_of_memory - HEAD || codes > end_of_memory - 2) return;
    const int differences = (version ? version : frame[VERSION]) >= 3;
    const uint32_t scale = (uint32_t)frame[SCALE] << LEVEL_BITS, words = frame[WORDS];
    stream s = {frame + HEAD, 0, 0, 0, key};
    int32_t levels[3] = {0, 0, 0};
    *codes++ = (uint16_t)words;
    *codes++ = frame[COMMAND];
    const uint16_t *start = codes;
    const uint32_t last = differences ? 0x3FF : 0x1FF;
    for (int block = 0; codes < end_of_memory && peek(&s, LEVEL_BITS) != last && !s.exhausted; block = (block + 1) % BLOCKS) {
        int kind = block < 2 ? block : 2;
        uint32_t level;
        if (differences) level = (uint32_t)(levels[kind] += next_difference(&s, kind == 2)) * 4;
        else level = take(&s, LEVEL_BITS);
        *codes++ = (uint16_t)(scale | (level & 0x3FF));
        while (codes < end_of_memory && !s.exhausted && next_code(&s, codes++)) {}
    }
    /* Early versions finish the last word and emit a full 32-word
     * block regardless of how many words the transfer requested. */
    uint32_t used = (uint32_t)(codes - start);
    uint32_t total = ending == AS_TOLD ? 2 * words : (ending == BLOCK_OF_WORDS ? (used + 1u) & ~1u : used) + 64u;
    while (used++ < total && codes < end_of_memory) *codes++ = END_OF_BLOCK;
}

void psyq_dec_dct_vlc(const uint16_t *frame, uint16_t *codes) {
    unpack(frame, codes, AS_TOLD, 0, 0);
}

void psyq_dec_dct_vlc_block(const uint16_t *frame, uint16_t *codes) {
    unpack(frame, codes, BLOCK_OF_WORDS, 0, 0);
}

void psyq_dec_dct_vlc_scrambled(const uint16_t *frame, uint16_t *codes, int version, uint16_t key) {
    unpack(frame, codes, version >= 3 ? BLOCK_AT_ONCE : BLOCK_OF_WORDS, version, key);
}
