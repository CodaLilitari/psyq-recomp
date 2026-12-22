/* What translated game code needs of <string.h>: psx.h moves 2 or 4 bytes with memcpy, which the compiler turns into
 * one load or store. A player's computer need not have the C library's own headers. See tools/psxhost.py. */
#ifndef PSX_STRING_H
#define PSX_STRING_H
#define memcpy __builtin_memcpy
#endif
