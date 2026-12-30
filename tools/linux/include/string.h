/* What translated game code needs of <string.h>: psx.h moves 2 or 4 bytes with memcpy, which the compiler turns into
 * one load or store. A player's computer need not have the C library's own headers. See tools/psxhost.py. */
#ifndef PSX_STRING_H
#define PSX_STRING_H
#define memcpy __builtin_memcpy
/* A mixed build also compiles hand-written C. Use Clang's own declarations
 * and the same C library names the engine already imports. */
#define memset __builtin_memset
#define memmove __builtin_memmove
#define memcmp __builtin_memcmp
#define strchr __builtin_strchr
#define strlen __builtin_strlen
#define strcmp __builtin_strcmp
#define strncmp __builtin_strncmp
#define strcpy __builtin_strcpy
#define strncpy __builtin_strncpy
#define strcat __builtin_strcat
#define strncat __builtin_strncat
#endif
